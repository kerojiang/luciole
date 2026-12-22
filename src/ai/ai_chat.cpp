#include "ai/ai_chat.h"

#include "ai/ai_script_parser.h"
#include "i18n/i18n.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <nlohmann/json.hpp>

namespace luciole::ai {
  namespace {
    using Json = nlohmann::json;

    std::string_view trimView(std::string_view text) {
      while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
        text.remove_prefix(1);
      }
      while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) {
        text.remove_suffix(1);
      }
      return text;
    }

    std::string lower(std::string value) {
      std::ranges::transform(value, value.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
      return value;
    }

    std::optional<std::string> jsonString(const Json& object, std::initializer_list<const char*> keys) {
      for (const char* key : keys) {
        const auto found = object.find(key);
        if (found != object.end() && found->is_string()) {
          return found->get<std::string>();
        }
      }
      return std::nullopt;
    }

    std::optional<bool> jsonBool(const Json& object, std::initializer_list<const char*> keys) {
      for (const char* key : keys) {
        const auto found = object.find(key);
        if (found != object.end() && found->is_boolean()) {
          return found->get<bool>();
        }
      }
      return std::nullopt;
    }

    // Returns the body of the first fenced block, preferring a block tagged json.
    std::optional<std::string> fencedJsonBody(std::string_view text) {
      std::optional<std::string> fallback;
      std::size_t offset = 0;
      while (offset < text.size()) {
        const auto open = text.find("```", offset);
        if (open == std::string_view::npos) {
          break;
        }
        const auto lineEnd = text.find('\n', open + 3);
        if (lineEnd == std::string_view::npos) {
          break;
        }
        const std::string tag = lower(std::string(trimView(text.substr(open + 3, lineEnd - (open + 3)))));
        const auto close = text.find("```", lineEnd + 1);
        if (close == std::string_view::npos) {
          break;
        }
        const std::string body(text.substr(lineEnd + 1, close - (lineEnd + 1)));
        if (tag == "json" || tag == "jsonc") {
          return body;
        }
        if (!fallback && tag.empty()) {
          fallback = body;
        }
        offset = close + 3;
      }
      return fallback;
    }

    std::optional<std::string> firstJsonObject(std::string_view text) {
      const auto start = text.find('{');
      if (start == std::string_view::npos) {
        return std::nullopt;
      }
      int depth = 0;
      bool inString = false;
      bool escaped = false;
      for (std::size_t index = start; index < text.size(); ++index) {
        const char c = text[index];
        if (inString) {
          if (escaped) {
            escaped = false;
          } else if (c == '\\') {
            escaped = true;
          } else if (c == '"') {
            inString = false;
          }
          continue;
        }
        if (c == '"') {
          inString = true;
        } else if (c == '{') {
          ++depth;
        } else if (c == '}') {
          --depth;
          if (depth == 0) {
            return std::string(text.substr(start, index - start + 1));
          }
        }
      }
      return std::nullopt;
    }

    // Recovers a string field from JSON that models wrote with unescaped quotes inside the value.
    std::optional<std::string> looseJsonField(std::string_view text, std::initializer_list<const char*> keys) {
      const auto looksLikeNextKey = [&](std::size_t comma) {
        auto pos = comma + 1;
        while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos]))) {
          ++pos;
        }
        if (pos >= text.size() || text[pos] != '"') {
          return false;
        }
        ++pos;
        while (pos < text.size() && text[pos] != '"') {
          ++pos;
        }
        if (pos >= text.size()) {
          return false;
        }
        ++pos;
        while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos]))) {
          ++pos;
        }
        return pos < text.size() && text[pos] == ':';
      };
      for (const char* key : keys) {
        const std::string needle = std::string("\"") + key + "\"";
        for (std::size_t from = 0; (from = text.find(needle, from)) != std::string_view::npos; from += needle.size()) {
          auto pos = from + needle.size();
          while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos]))) {
            ++pos;
          }
          if (pos >= text.size() || text[pos] != ':') {
            continue;
          }
          ++pos;
          while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos]))) {
            ++pos;
          }
          if (pos >= text.size() || text[pos] != '"') {
            continue;
          }
          ++pos;
          std::size_t end = std::string_view::npos;
          for (std::size_t i = pos; i < text.size(); ++i) {
            if (text[i] != '"') {
              continue;
            }
            std::size_t backslashes = 0;
            for (std::size_t j = i; j > pos && text[j - 1] == '\\'; --j) {
              ++backslashes;
            }
            if (backslashes % 2 == 1) {
              continue;
            }
            auto next = i + 1;
            while (next < text.size() && std::isspace(static_cast<unsigned char>(text[next]))) {
              ++next;
            }
            if (next >= text.size()) {
              break;
            }
            if (text[next] == '}' || (text[next] == ',' && looksLikeNextKey(next))) {
              end = i;
              break;
            }
          }
          if (end == std::string_view::npos) {
            continue;
          }
          std::string out;
          const auto raw = text.substr(pos, end - pos);
          for (std::size_t i = 0; i < raw.size(); ++i) {
            if (raw[i] == '\\' && i + 1 < raw.size()) {
              const char escaped = raw[i + 1];
              if (escaped == '"' || escaped == '\\' || escaped == '/') {
                out += escaped;
                ++i;
                continue;
              }
              if (escaped == 'n') {
                out += '\n';
                ++i;
                continue;
              }
              if (escaped == 't') {
                out += '\t';
                ++i;
                continue;
              }
              if (escaped == 'r') {
                out += '\r';
                ++i;
                continue;
              }
            }
            out += raw[i];
          }
          return out;
        }
      }
      return std::nullopt;
    }

    std::expected<AiAction, std::string> fromObject(const Json& object) {
      AiAction action;
      auto type = jsonString(object, {"type", "action"});
      const bool hasScript = object.contains("script") && object["script"].is_string();
      if (!type) {
        if (hasScript) {
          type = "script";
        } else if (object.contains("path")) {
          return std::unexpected(i18n::tr("ai.error.unknown-action", "type", std::string("?")));
        } else if (const auto content = jsonString(object, {"content", "message", "text"})) {
          action.kind = AiActionKind::Reply;
          action.content = *content;
          return action;
        } else {
          return std::unexpected(i18n::tr("ai.error.missing-content"));
        }
      }
      const std::string kind = lower(std::string(trimView(*type)));
      if (kind == "reply" || kind == "message" || kind == "chat") {
        const auto content = jsonString(object, {"content", "message", "text"});
        if (!content) {
          return std::unexpected(i18n::tr("ai.error.missing-content"));
        }
        action.kind = AiActionKind::Reply;
        action.content = *content;
        return action;
      }
      if (kind == "read_file" || kind == "read") {
        const auto path = jsonString(object, {"path", "file", "filename"});
        if (!path || trimView(*path).empty()) {
          return std::unexpected(i18n::tr("ai.error.missing-path"));
        }
        action.kind = AiActionKind::ReadFile;
        action.path = std::string(trimView(*path));
        return action;
      }
      if (kind == "write_file" || kind == "write" || kind == "create_file") {
        const auto path = jsonString(object, {"path", "file", "filename"});
        if (!path || trimView(*path).empty()) {
          return std::unexpected(i18n::tr("ai.error.missing-path"));
        }
        const auto content = jsonString(object, {"content", "text", "file_content"});
        if (!content) {
          return std::unexpected(i18n::tr("ai.error.missing-content"));
        }
        action.kind = AiActionKind::WriteFile;
        action.path = std::string(trimView(*path));
        action.content = *content;
        return action;
      }
      if (kind == "list_directory" || kind == "list_dir" || kind == "ls") {
        auto path = jsonString(object, {"path", "directory", "folder"});
        if (!path || trimView(*path).empty()) {
          path = ".";
        }
        action.kind = AiActionKind::ListDirectory;
        action.path = std::string(trimView(*path));
        return action;
      }
      if (kind == "script" || kind == "run_script" || kind == "execute") {
        auto parsed = parseAiScriptResponse(object.dump());
        if (!parsed) {
          return std::unexpected(parsed.error());
        }
        action.kind = AiActionKind::Script;
        action.script = std::move(*parsed);
        action.dryRun = jsonBool(object, {"dry_run", "dryRun", "dry-run"}).value_or(false);
        return action;
      }
      return std::unexpected(i18n::tr("ai.error.unknown-action", "type", *type));
    }
  } // namespace

  std::expected<AiAction, std::string> parseAiAction(std::string_view response) {
    const std::string_view trimmed = trimView(response);
    if (trimmed.empty()) {
      return std::unexpected(i18n::tr("ai.error.empty-response"));
    }
    const auto parseObject = [&](const std::string& text) -> std::optional<Json> {
      Json parsed = Json::parse(text, nullptr, false);
      if (parsed.is_discarded() || !parsed.is_object()) {
        return std::nullopt;
      }
      return parsed;
    };
    if (auto parsed = parseObject(std::string(trimmed))) {
      return fromObject(*parsed);
    }
    if (const auto body = fencedJsonBody(trimmed)) {
      if (auto parsed = parseObject(std::string(trimView(*body)))) {
        return fromObject(*parsed);
      }
    }
    if (const auto embedded = firstJsonObject(trimmed)) {
      if (auto parsed = parseObject(*embedded)) {
        const bool looksAction = parsed->contains("type") || parsed->contains("action") || parsed->contains("script");
        if (looksAction) {
          return fromObject(*parsed);
        }
      }
    }
    // A reply object whose content quotes were not escaped still has a recognizable shape; only its
    // content text is shown, never the raw JSON wrapper.
    if (const auto type = looseJsonField(trimmed, {"type", "action"})) {
      const std::string kind = lower(std::string(trimView(*type)));
      if (kind == "reply" || kind == "message" || kind == "chat") {
        if (const auto content = looseJsonField(trimmed, {"content", "message", "text"})) {
          AiAction reply;
          reply.kind = AiActionKind::Reply;
          reply.content = *content;
          return reply;
        }
      }
    }
    // Not JSON: treat the reply as plain chat text.
    AiAction reply;
    reply.kind = AiActionKind::Reply;
    reply.content = std::string(trimmed);
    return reply;
  }

  std::string resolveAiPath(const std::string& currentDirectory, std::string_view path) {
    std::string cleaned(trimView(path));
    if (cleaned == "~" || cleaned.rfind("~/", 0) == 0) {
      const char* home = std::getenv("HOME");
      if (home != nullptr && *home != '\0') {
        cleaned = std::string(home) + cleaned.substr(1);
      }
    }
    std::filesystem::path resolved(cleaned);
    if (resolved.is_relative()) {
      resolved = std::filesystem::path(currentDirectory) / resolved;
    }
    return resolved.lexically_normal().generic_string();
  }

  AiFileResult readAiFile(const std::string& path, std::size_t maxBytes) {
    std::error_code ec;
    const std::filesystem::path target(path);
    if (!std::filesystem::exists(target, ec)) {
      return {.ok = false, .text = i18n::tr("ai.tool.error-missing")};
    }
    if (!std::filesystem::is_regular_file(target, ec)) {
      return {.ok = false, .text = i18n::tr("ai.tool.error-not-file")};
    }
    const auto size = std::filesystem::file_size(target, ec);
    if (ec) {
      return {.ok = false, .text = i18n::tr("ai.tool.error-io")};
    }
    std::ifstream in(target, std::ios::binary);
    if (!in) {
      return {.ok = false, .text = i18n::tr("ai.tool.error-io")};
    }
    const std::size_t toRead = static_cast<std::size_t>(std::min<std::uintmax_t>(size, maxBytes));
    std::string content(toRead, '\0');
    in.read(content.data(), static_cast<std::streamsize>(toRead));
    content.resize(static_cast<std::size_t>(in.gcount()));
    if (content.find('\0') != std::string::npos) {
      return {.ok = false, .text = i18n::tr("ai.tool.error-binary")};
    }
    if (size > maxBytes) {
      content += "\n";
      content += i18n::tr("ai.tool.truncated", "bytes", static_cast<long>(maxBytes));
    }
    return {.ok = true, .text = std::move(content)};
  }

  AiFileResult writeAiFile(const std::string& path, std::string_view content) {
    std::error_code ec;
    const std::filesystem::path target(path);
    if (std::filesystem::is_directory(target, ec)) {
      return {.ok = false, .text = i18n::tr("ai.tool.error-not-file")};
    }
    const auto parent = target.parent_path();
    if (!parent.empty()) {
      std::filesystem::create_directories(parent, ec);
      if (ec) {
        return {.ok = false, .text = i18n::tr("ai.tool.error-io")};
      }
    }
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    if (!out) {
      return {.ok = false, .text = i18n::tr("ai.tool.error-io")};
    }
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
    if (!out) {
      return {.ok = false, .text = i18n::tr("ai.tool.error-io")};
    }
    return {.ok = true, .text = {}};
  }

  AiFileResult listAiDirectory(const std::string& path, std::size_t maxEntries) {
    std::error_code ec;
    const std::filesystem::path target(path);
    if (!std::filesystem::exists(target, ec)) {
      return {.ok = false, .text = i18n::tr("ai.tool.error-missing")};
    }
    if (!std::filesystem::is_directory(target, ec)) {
      return {.ok = false, .text = i18n::tr("ai.tool.error-not-directory")};
    }
    std::vector<std::string> names;
    for (std::filesystem::directory_iterator it(target, ec), end; !ec && it != end; it.increment(ec)) {
      std::error_code entryEc;
      const bool directory = it->is_directory(entryEc);
      std::string name = it->path().filename().string();
      if (directory) {
        name += "/";
      }
      names.push_back(std::move(name));
    }
    if (ec) {
      return {.ok = false, .text = i18n::tr("ai.tool.error-io")};
    }
    std::ranges::sort(names);
    std::string text;
    for (std::size_t i = 0; i < names.size() && i < maxEntries; ++i) {
      if (!text.empty()) {
        text += "\n";
      }
      text += names[i];
    }
    if (names.size() > maxEntries) {
      if (!text.empty()) {
        text += "\n";
      }
      text += "…";
    }
    return {.ok = true, .text = std::move(text)};
  }

} // namespace luciole::ai
