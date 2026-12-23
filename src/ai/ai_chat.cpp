#include "ai/ai_chat.h"

#include "i18n/i18n.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <glib.h>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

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

    std::string sanitizedUtf8(std::string_view text) {
      if (g_utf8_validate(text.data(), static_cast<gssize>(text.size()), nullptr)) {
        return std::string(text);
      }
      gchar* valid = g_utf8_make_valid(text.data(), static_cast<gssize>(text.size()));
      std::string result = valid != nullptr ? std::string(valid) : std::string();
      g_free(valid);
      return result;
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
        std::string body(text.substr(lineEnd + 1, close - (lineEnd + 1)));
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

    // Extracts the balanced JSON object or array starting at `start` (which must be '{' or '[').
    std::optional<std::string> balancedContainer(std::string_view text, std::size_t start) {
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
        } else if (c == '{' || c == '[') {
          ++depth;
        } else if (c == '}' || c == ']') {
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

    std::optional<std::string> normalizeLanguage(const std::string& raw) {
      std::string value = lower(std::string(trimView(raw)));
      if (value.empty() || value == "bash" || value == "sh" || value == "shell" || value == "zsh") {
        return "bash";
      }
      if (value == "python" || value == "python3" || value == "py") {
        return "python";
      }
      return std::nullopt;
    }

    std::string normalizeRisk(const std::string& raw) {
      std::string value = lower(std::string(trimView(raw)));
      if (value == "low" || value == "medium" || value == "high") {
        return value;
      }
      return "medium";
    }

    std::expected<AiAction, std::string> fromObject(const Json& object, bool allowReply) {
      const auto rejectReply = [&] -> std::expected<AiAction, std::string> {
        return std::unexpected(i18n::tr("ai.error.reply-not-alone"));
      };
      AiAction action;
      auto type = jsonString(object, {"type", "action"});
      if (!type) {
        if (object.contains("path")) {
          return std::unexpected(i18n::tr("ai.error.unknown-action", "type", std::string("?")));
        }
        if (const auto content = jsonString(object, {"content", "message", "text"})) {
          if (!allowReply) {
            return rejectReply();
          }
          action.kind = AiActionKind::Reply;
          action.content = *content;
          return action;
        }
        return std::unexpected(i18n::tr("ai.error.missing-content"));
      }
      const std::string kind = lower(std::string(trimView(*type)));
      if (kind == "reply" || kind == "message" || kind == "chat") {
        if (!allowReply) {
          return rejectReply();
        }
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
      if (kind == "read_image" || kind == "view_image" || kind == "open_image" || kind == "image") {
        const auto path = jsonString(object, {"path", "file", "filename"});
        if (!path || trimView(*path).empty()) {
          return std::unexpected(i18n::tr("ai.error.missing-path"));
        }
        action.kind = AiActionKind::ReadImage;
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
      if (kind == "delete_file" || kind == "delete" || kind == "remove" || kind == "rm") {
        const auto path = jsonString(object, {"path", "file", "filename"});
        if (!path || trimView(*path).empty()) {
          return std::unexpected(i18n::tr("ai.error.missing-path"));
        }
        action.kind = AiActionKind::DeleteFile;
        action.path = std::string(trimView(*path));
        return action;
      }
      if (kind == "run_script" || kind == "script" || kind == "run" || kind == "execute") {
        const auto languageRaw = jsonString(object, {"language", "lang", "interpreter"});
        std::string language = "bash";
        if (languageRaw) {
          const auto normalized = normalizeLanguage(*languageRaw);
          if (!normalized) {
            return std::unexpected(i18n::tr("ai.error.unsupported-language", "language", *languageRaw));
          }
          language = *normalized;
        }
        const auto scriptText = jsonString(object, {"script", "code", "source"});
        if (!scriptText) {
          return std::unexpected(i18n::tr("ai.error.missing-script"));
        }
        if (trimView(*scriptText).empty()) {
          return std::unexpected(i18n::tr("ai.error.empty-script"));
        }
        action.kind = AiActionKind::RunScript;
        action.script.language = language;
        action.script.script = *scriptText;
        action.script.explanation = jsonString(object, {"explanation", "description"}).value_or("");
        action.script.riskLevel =
            normalizeRisk(jsonString(object, {"risk", "risk_level", "riskLevel"}).value_or("medium"));
        return action;
      }
      return std::unexpected(i18n::tr("ai.error.unknown-action", "type", *type));
    }

    std::expected<std::vector<AiAction>, std::string> parseArray(const Json& array) {
      if (array.empty()) {
        return std::unexpected(i18n::tr("ai.error.empty-response"));
      }
      if (array.size() > kMaxActionsPerBatch) {
        return std::unexpected(i18n::tr("ai.error.too-many-actions", "limit", static_cast<long>(kMaxActionsPerBatch)));
      }
      std::vector<AiAction> actions;
      actions.reserve(array.size());
      for (std::size_t index = 0; index < array.size(); ++index) {
        if (!array[index].is_object()) {
          return std::unexpected(
              i18n::tr(
                  "ai.error.batch-item", "index", static_cast<long>(index + 1), "detail",
                  i18n::tr("ai.error.invalid-action")
              )
          );
        }
        auto action = fromObject(array[index], false);
        if (!action) {
          return std::unexpected(
              i18n::tr("ai.error.batch-item", "index", static_cast<long>(index + 1), "detail", action.error())
          );
        }
        actions.push_back(std::move(*action));
      }
      return actions;
    }

    std::expected<std::vector<AiAction>, std::string> fromJson(Json parsed) {
      if (parsed.is_array()) {
        return parseArray(parsed);
      }
      if (!parsed.is_object()) {
        return std::unexpected(i18n::tr("ai.error.invalid-action"));
      }
      const auto type = jsonString(parsed, {"type", "action"});
      if (!type && parsed.contains("actions")) {
        const auto& actions = parsed.at("actions");
        if (!actions.is_array()) {
          return std::unexpected(i18n::tr("ai.error.invalid-action"));
        }
        return parseArray(actions);
      }
      auto action = fromObject(parsed, true);
      if (!action) {
        return std::unexpected(action.error());
      }
      std::vector<AiAction> actions;
      actions.push_back(std::move(*action));
      return actions;
    }

    std::optional<Json> parseContainer(std::string_view text) {
      Json parsed = Json::parse(text, nullptr, false);
      if (parsed.is_discarded() || (!parsed.is_object() && !parsed.is_array())) {
        return std::nullopt;
      }
      return parsed;
    }
  } // namespace

  std::expected<std::vector<AiAction>, std::string> parseAiActions(std::string_view response) {
    const std::string_view trimmed = trimView(response);
    if (trimmed.empty()) {
      return std::unexpected(i18n::tr("ai.error.empty-response"));
    }
    if (auto parsed = parseContainer(trimmed)) {
      return fromJson(std::move(*parsed));
    }
    if (const auto body = fencedJsonBody(trimmed)) {
      if (auto parsed = parseContainer(trimView(*body))) {
        return fromJson(std::move(*parsed));
      }
    }
    for (std::size_t index = 0; index < trimmed.size(); ++index) {
      if (trimmed[index] != '{' && trimmed[index] != '[') {
        continue;
      }
      const auto container = balancedContainer(trimmed, index);
      if (!container) {
        continue;
      }
      auto parsed = parseContainer(*container);
      if (!parsed) {
        continue;
      }
      const bool looksAction = parsed->is_array()
          || (parsed->is_object()
              && (parsed->contains("type") || parsed->contains("action") || parsed->contains("actions")));
      if (looksAction) {
        return fromJson(std::move(*parsed));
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
          return std::vector<AiAction>{std::move(reply)};
        }
      }
    }
    // Not JSON: treat the reply as plain chat text.
    AiAction reply;
    reply.kind = AiActionKind::Reply;
    reply.content = std::string(trimmed);
    return std::vector<AiAction>{std::move(reply)};
  }

  std::optional<std::string> confineAiPath(const std::string& currentDirectory, std::string_view path) {
    std::string cleaned(trimView(path));
    if (cleaned == "~" || cleaned.starts_with("~/")) {
      const char* home = std::getenv("HOME");
      if (home != nullptr && *home != '\0') {
        cleaned = std::string(home) + cleaned.substr(1);
      }
    }
    std::error_code ec;
    const auto base =
        std::filesystem::weakly_canonical(std::filesystem::absolute(std::filesystem::path(currentDirectory), ec), ec);
    if (ec) {
      return std::nullopt;
    }
    std::filesystem::path resolved(cleaned);
    if (resolved.is_relative()) {
      resolved = std::filesystem::path(currentDirectory) / resolved;
    }
    const auto canonical = std::filesystem::weakly_canonical(resolved.lexically_normal(), ec);
    if (ec) {
      return std::nullopt;
    }
    auto basePart = base.begin();
    auto targetPart = canonical.begin();
    for (; basePart != base.end(); ++basePart, ++targetPart) {
      if (targetPart == canonical.end() || *basePart != *targetPart) {
        return std::nullopt;
      }
    }
    return canonical.generic_string();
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
    const auto toRead = static_cast<std::size_t>(std::min<std::uintmax_t>(size, maxBytes));
    std::string content(toRead, '\0');
    in.read(content.data(), static_cast<std::streamsize>(toRead));
    content.resize(static_cast<std::size_t>(in.gcount()));
    if (content.contains('\0')) {
      return {.ok = false, .text = i18n::tr("ai.tool.error-binary")};
    }
    const bool truncated = size > maxBytes;
    if (truncated) {
      // The byte limit can split a multi-byte UTF-8 character; drop up to three trailing bytes.
      std::size_t dropped = 0;
      while (!content.empty()
             && dropped < 3
             && !g_utf8_validate(content.data(), static_cast<gssize>(content.size()), nullptr)) {
        content.pop_back();
        ++dropped;
      }
    }
    if (!g_utf8_validate(content.data(), static_cast<gssize>(content.size()), nullptr)) {
      return {.ok = false, .text = i18n::tr("ai.tool.error-encoding")};
    }
    if (truncated) {
      content += '\n';
      content += i18n::tr("ai.tool.truncated", "bytes", static_cast<long>(maxBytes));
    }
    return {.ok = true, .text = std::move(content)};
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
      std::string name = sanitizedUtf8(it->path().filename().string());
      if (directory) {
        name += '/';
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
        text += '\n';
      }
      text += names[i];
    }
    if (names.size() > maxEntries) {
      if (!text.empty()) {
        text += '\n';
      }
      text += "…";
    }
    return {.ok = true, .text = std::move(text)};
  }

} // namespace luciole::ai
