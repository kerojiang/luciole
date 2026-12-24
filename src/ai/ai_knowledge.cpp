#include "ai/ai_knowledge.h"

#include "i18n/i18n.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <glib.h>
#include <optional>
#include <ranges>
#include <system_error>
#include <unordered_set>

namespace luciole::ai {
  namespace {
    constexpr std::size_t kMaxDirectories = 20;
    constexpr std::size_t kMaxChunks = 5000;
    constexpr std::size_t kMaxFileBytes = 1024 * 1024;
    constexpr std::size_t kMaxChunkBytes = 4000;
    constexpr std::size_t kMaxChunkLines = 40;

    bool hiddenName(std::string_view name) { return !name.empty() && name.front() == '.'; }

    std::optional<std::string> readUtf8File(const std::filesystem::path& path) {
      std::error_code ec;
      const auto size = std::filesystem::file_size(path, ec);
      if (ec || size == 0 || size > kMaxFileBytes) {
        return std::nullopt;
      }
      std::ifstream in(path, std::ios::binary);
      if (!in) {
        return std::nullopt;
      }
      std::string content(static_cast<std::size_t>(size), '\0');
      in.read(content.data(), static_cast<std::streamsize>(content.size()));
      if (!in && in.gcount() != static_cast<std::streamsize>(content.size())) {
        return std::nullopt;
      }
      if (!g_utf8_validate(content.data(), static_cast<gssize>(content.size()), nullptr)) {
        return std::nullopt;
      }
      return content;
    }

    std::vector<std::string> splitChunks(std::string_view text) {
      std::vector<std::string> chunks;
      std::string current;
      std::size_t lines = 0;
      std::size_t start = 0;
      while (start < text.size()) {
        const std::size_t next = text.find('\n', start);
        const std::size_t end = next == std::string_view::npos ? text.size() : next;
        const std::string_view line = text.substr(start, end - start);
        if (!current.empty() && (current.size() + line.size() > kMaxChunkBytes || lines >= kMaxChunkLines)) {
          chunks.push_back(current);
          current.clear();
          lines = 0;
        }
        current.append(line);
        current.push_back('\n');
        ++lines;
        if (next == std::string_view::npos) {
          break;
        }
        start = next + 1;
      }
      if (!current.empty()) {
        chunks.push_back(current);
      }
      return chunks;
    }
  } // namespace

  std::vector<std::string> aiKnowledgeTerms(std::string_view text) {
    std::unordered_set<std::string> unique;
    std::string ascii;
    std::vector<unsigned char> han;
    const auto flushAscii = [&] {
      if (ascii.size() >= 2) {
        unique.insert(ascii);
      }
      ascii.clear();
    };
    const auto flushHan = [&] {
      for (std::size_t i = 1; i < han.size(); ++i) {
        std::string gram;
        gram.reserve(6);
        for (int part = 0; part < 2; ++part) {
          const std::size_t base = (i - 1 + static_cast<std::size_t>(part)) * 3;
          gram.append(reinterpret_cast<const char*>(han.data() + base), 3);
        }
        unique.insert(std::move(gram));
      }
      han.clear();
    };
    for (std::size_t i = 0; i < text.size();) {
      const auto c = static_cast<unsigned char>(text[i]);
      if (std::isalnum(c)) {
        flushHan();
        ascii.push_back(static_cast<char>(std::tolower(c)));
        ++i;
        continue;
      }
      flushAscii();
      if (c >= 0xE4 && c <= 0xE9 && i + 2 < text.size()) {
        const auto c1 = static_cast<unsigned char>(text[i + 1]);
        const auto c2 = static_cast<unsigned char>(text[i + 2]);
        if ((c1 & 0xC0) == 0x80 && (c2 & 0xC0) == 0x80) {
          ascii.clear();
          han.push_back(c);
          han.push_back(c1);
          han.push_back(c2);
          i += 3;
          continue;
        }
      }
      flushHan();
      ++i;
    }
    flushAscii();
    flushHan();
    return {unique.begin(), unique.end()};
  }

  void AiKnowledgeIndex::rebuild(const std::vector<std::string>& directories) {
    m_chunks.clear();
    for (const auto& root : directories | std::views::take(kMaxDirectories)) {
      std::error_code ec;
      if (!std::filesystem::is_directory(root, ec)) {
        continue;
      }
      std::filesystem::recursive_directory_iterator it(
          root, std::filesystem::directory_options::skip_permission_denied, ec
      );
      const std::filesystem::recursive_directory_iterator end;
      for (; !ec && it != end && m_chunks.size() < kMaxChunks; it.increment(ec)) {
        std::error_code entryEc;
        if (it->is_directory(entryEc)) {
          if (hiddenName(it->path().filename().string())) {
            it.disable_recursion_pending();
          }
          continue;
        }
        if (!it->is_regular_file(entryEc) || hiddenName(it->path().filename().string())) {
          continue;
        }
        auto content = readUtf8File(it->path());
        if (!content) {
          continue;
        }
        const std::string displayPath = std::filesystem::absolute(it->path(), entryEc).generic_string();
        for (const auto& chunkText : splitChunks(*content)) {
          if (m_chunks.size() >= kMaxChunks) {
            break;
          }
          m_chunks.push_back({.path = displayPath, .text = chunkText, .terms = aiKnowledgeTerms(chunkText)});
        }
      }
    }
  }

  std::string AiKnowledgeIndex::contextFor(std::string_view query, std::size_t limit) const {
    const auto terms = aiKnowledgeTerms(query);
    if (terms.empty() || m_chunks.empty()) {
      return {};
    }
    std::vector<std::pair<std::size_t, std::size_t>> scored;
    for (std::size_t index = 0; index < m_chunks.size(); ++index) {
      std::size_t score = 0;
      for (const auto& term : terms) {
        if (std::ranges::find(m_chunks[index].terms, term) != m_chunks[index].terms.end()) {
          ++score;
        }
      }
      if (score > 0) {
        scored.emplace_back(score, index);
      }
    }
    std::ranges::sort(scored, [](const auto& a, const auto& b) { return a.first > b.first; });
    std::string out;
    for (std::size_t i = 0; i < scored.size() && i < limit; ++i) {
      const auto& chunk = m_chunks[scored[i].second];
      out += i18n::tr("ai.knowledge.context-header", "path", chunk.path);
      out += '\n';
      out += chunk.text;
      if (!chunk.text.ends_with('\n')) {
        out += '\n';
      }
    }
    return out;
  }

} // namespace luciole::ai
