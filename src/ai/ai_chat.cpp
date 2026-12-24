#include "ai/ai_chat.h"

#include "i18n/i18n.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fnmatch.h>
#include <fstream>
#include <glib.h>
#include <limits>
#include <nlohmann/json.hpp>
#include <optional>
#include <regex>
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

    std::optional<bool> jsonBool(const Json& object, std::initializer_list<const char*> keys) {
      for (const char* key : keys) {
        const auto found = object.find(key);
        if (found == object.end()) {
          continue;
        }
        if (found->is_boolean()) {
          return found->get<bool>();
        }
        if (found->is_string()) {
          const std::string value = lower(found->get<std::string>());
          if (value == "true" || value == "1" || value == "yes") {
            return true;
          }
          if (value == "false" || value == "0" || value == "no") {
            return false;
          }
        }
      }
      return std::nullopt;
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

    std::optional<long> jsonInt(const Json& object, std::initializer_list<const char*> keys) {
      for (const char* key : keys) {
        const auto found = object.find(key);
        if (found == object.end()) {
          continue;
        }
        if (found->is_number_integer()) {
          return found->get<long>();
        }
        if (found->is_string()) {
          try {
            return std::stol(found->get<std::string>());
          } catch (const std::exception&) {
            return std::nullopt;
          }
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

    std::size_t skipJsonWhitespace(std::string_view text, std::size_t pos) {
      while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos]))) {
        ++pos;
      }
      return pos;
    }

    bool isJsonHexDigit(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }

    // Number of consecutive backslashes immediately before `pos`.
    std::size_t backslashesBefore(std::string_view text, std::size_t pos) {
      std::size_t count = 0;
      while (pos > count && text[pos - count - 1] == '\\') {
        ++count;
      }
      return count;
    }

    // True when `comma` is followed by something shaped like a key (`"key":`, `'key':` or bare `key:`),
    // also tolerating stray backslashes before the quotes.
    bool looksLikeNextKey(std::string_view text, std::size_t comma) {
      std::size_t pos = skipJsonWhitespace(text, comma + 1);
      if (pos < text.size() && text[pos] == '\\') {
        ++pos;
      }
      if (pos >= text.size()) {
        return false;
      }
      if (text[pos] == '"' || text[pos] == '\'') {
        const char quote = text[pos];
        ++pos;
        const std::size_t keyStart = pos;
        while (pos < text.size()) {
          if (text[pos] == quote) {
            break;
          }
          if (text[pos] == '\\' && pos + 1 < text.size() && text[pos + 1] == quote) {
            ++pos;
            break;
          }
          if (text[pos] == '\n' || text[pos] == '\r' || pos - keyStart > 48) {
            return false;
          }
          ++pos;
        }
        if (pos >= text.size() || text[pos] != quote) {
          return false;
        }
        ++pos;
      } else if (std::isalpha(static_cast<unsigned char>(text[pos])) || text[pos] == '_') {
        const std::size_t keyStart = pos;
        while (pos < text.size()
               && (std::isalnum(static_cast<unsigned char>(text[pos])) || text[pos] == '_' || text[pos] == '-')) {
          ++pos;
        }
        if (pos - keyStart > 48) {
          return false;
        }
      } else {
        return false;
      }
      pos = skipJsonWhitespace(text, pos);
      return pos < text.size() && text[pos] == ':';
    }

    // Single quotes are only treated as string delimiters at positions where a JSON string can start, so
    // prose apostrophes such as "It's" are left untouched.
    bool canStartSingleQuotedString(std::string_view text, std::size_t pos, bool expectKey, bool insideContainer) {
      if (!insideContainer) {
        return false;
      }
      if (expectKey) {
        return true;
      }
      std::size_t before = pos;
      while (before > 0 && std::isspace(static_cast<unsigned char>(text[before - 1]))) {
        --before;
      }
      if (before == 0) {
        return false;
      }
      const char previous = text[before - 1];
      return previous == ':' || previous == ',' || previous == '[' || previous == '{';
    }

    // Decides whether the quote at `quotePos` structurally closes the current JSON string. A quote
    // followed by a comma closes an object value only when what follows looks like the next object key,
    // so shell text such as `echo "a","b"` inside a script string stays intact.
    bool quoteClosesString(
        std::string_view text, std::size_t quotePos, bool isKey, bool directArrayElement, bool escapedQuote
    ) {
      std::size_t pos = skipJsonWhitespace(text, quotePos + 1);
      if (pos >= text.size()) {
        return true;
      }
      const char next = text[pos];
      if (isKey) {
        return next == ':';
      }
      if (next == ',') {
        return directArrayElement || looksLikeNextKey(text, pos);
      }
      if (next == '}' || next == ']') {
        const std::size_t after = skipJsonWhitespace(text, pos + 1);
        if (after >= text.size()) {
          return true;
        }
        const char follower = text[after];
        if (escapedQuote) {
          return follower == ',' || follower == '}' || follower == ']' || follower == '[' || follower == '{';
        }
        const bool continuesText = std::isalnum(static_cast<unsigned char>(follower))
            || follower == '_'
            || follower == '\\'
            || follower == '"';
        return !continuesText;
      }
      return false;
    }

    // Repairs the JSON mistakes models commonly make when writing actions: stray or over-escaped quotes
    // at field boundaries, unescaped quotes inside string values, raw newlines/tabs inside strings,
    // unknown backslash escapes (for example \d in regexes) and trailing commas. The repaired text is
    // still validated by the JSON parser afterwards; truncation is never auto-closed.
    std::string repairJsonText(std::string_view text) {
      std::string out;
      out.reserve(text.size() + 64);
      std::vector<char> containers;
      bool expectKey = false;
      bool inString = false;
      bool stringIsKey = false;
      char stringDelimiter = '"';
      for (std::size_t i = 0; i < text.size();) {
        const char c = text[i];
        const bool directArrayElement = !containers.empty() && containers.back() == '[';
        if (inString) {
          if (c == '\\' && i + 1 < text.size()) {
            const char escaped = text[i + 1];
            if (stringDelimiter == '\'' && escaped == '\'') {
              out += '\'';
              i += 2;
              continue;
            }
            if (escaped == '"') {
              if (stringDelimiter == '\'') {
                out += "\\\"";
                i += 2;
                continue;
              }
              if (quoteClosesString(text, i + 1, stringIsKey, directArrayElement, true)) {
                out += '"';
                inString = false;
                expectKey = false;
                i += 2;
              } else {
                out += "\\\"";
                i += 2;
              }
              continue;
            }
            if (escaped == '\\'
                || escaped == '/'
                || escaped == 'b'
                || escaped == 'f'
                || escaped == 'n'
                || escaped == 'r'
                || escaped == 't') {
              out += c;
              out += escaped;
              i += 2;
              continue;
            }
            if (escaped == 'u'
                && i + 5 < text.size()
                && isJsonHexDigit(text[i + 2])
                && isJsonHexDigit(text[i + 3])
                && isJsonHexDigit(text[i + 4])
                && isJsonHexDigit(text[i + 5])) {
              out.append(text.substr(i, 6));
              i += 6;
              continue;
            }
            // Unknown escape (for example \d in a regex): escape the backslash and keep the character.
            out += "\\\\";
            ++i;
            continue;
          }
          if (c == stringDelimiter) {
            if (quoteClosesString(text, i, stringIsKey, directArrayElement, false)) {
              out += '"';
              inString = false;
              expectKey = false;
              ++i;
            } else if (stringDelimiter == '\'') {
              out += '\'';
              ++i;
            } else {
              out += "\\\"";
              ++i;
            }
            continue;
          }
          if (stringDelimiter == '\'' && c == '"') {
            out += "\\\"";
            ++i;
            continue;
          }
          if (c == '\n') {
            out += "\\n";
            ++i;
            continue;
          }
          if (c == '\r') {
            out += "\\r";
            ++i;
            continue;
          }
          if (c == '\t') {
            out += "\\t";
            ++i;
            continue;
          }
          if (static_cast<unsigned char>(c) < 0x20) {
            char buffer[8] = {};
            std::snprintf(buffer, sizeof(buffer), "\\u%04x", static_cast<unsigned int>(static_cast<unsigned char>(c)));
            out += buffer;
            ++i;
            continue;
          }
          out += c;
          ++i;
          continue;
        }
        if (c == '"') {
          stringIsKey = expectKey && !containers.empty() && containers.back() == '{';
          stringDelimiter = c;
          inString = true;
          out += c;
          ++i;
          continue;
        }
        if (c == '\\' && i + 1 < text.size() && text[i + 1] == '"') {
          // Stray backslash before an opening quote.
          stringIsKey = expectKey && !containers.empty() && containers.back() == '{';
          stringDelimiter = '"';
          inString = true;
          out += '"';
          i += 2;
          continue;
        }
        if (c == '\'' && canStartSingleQuotedString(text, i, expectKey, !containers.empty())) {
          stringIsKey = expectKey && !containers.empty() && containers.back() == '{';
          stringDelimiter = c;
          inString = true;
          out += '"';
          ++i;
          continue;
        }
        if (expectKey
            && !containers.empty()
            && containers.back() == '{'
            && (std::isalpha(static_cast<unsigned char>(c)) || c == '_')) {
          std::size_t end = i + 1;
          while (end < text.size()
                 && (std::isalnum(static_cast<unsigned char>(text[end])) || text[end] == '_' || text[end] == '-')) {
            ++end;
          }
          out += '"';
          out.append(text.substr(i, end - i));
          out += '"';
          expectKey = false;
          i = end;
          continue;
        }
        if (c == '{') {
          containers.push_back('{');
          expectKey = true;
          out += c;
          ++i;
          continue;
        }
        if (c == '[') {
          containers.push_back('[');
          expectKey = false;
          out += c;
          ++i;
          continue;
        }
        if (c == '}' || c == ']') {
          std::size_t end = out.size();
          while (end > 0 && std::isspace(static_cast<unsigned char>(out[end - 1]))) {
            --end;
          }
          if (end > 0 && out[end - 1] == ',') {
            out.erase(end - 1, 1);
          }
          if (!containers.empty()) {
            containers.pop_back();
          }
          expectKey = false;
          out += c;
          ++i;
          continue;
        }
        if (c == ',') {
          out += c;
          expectKey = !containers.empty() && containers.back() == '{';
          ++i;
          continue;
        }
        if (c == ':') {
          out += c;
          expectKey = false;
          ++i;
          continue;
        }
        out += c;
        ++i;
      }
      return out;
    }

    std::string decodeLooseString(std::string_view raw) {
      std::string out;
      out.reserve(raw.size());
      for (std::size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] != '\\' || i + 1 >= raw.size()) {
          out += raw[i];
          continue;
        }
        const char escaped = raw[i + 1];
        switch (escaped) {
        case '"':
          out += '"';
          ++i;
          break;
        case '\\':
          out += '\\';
          ++i;
          break;
        case '/':
          out += '/';
          ++i;
          break;
        case 'n':
          out += '\n';
          ++i;
          break;
        case 'r':
          out += '\r';
          ++i;
          break;
        case 't':
          out += '\t';
          ++i;
          break;
        case 'b':
          out += '\b';
          ++i;
          break;
        case 'f':
          out += '\f';
          ++i;
          break;
        default:
          // Keep unknown escapes verbatim (for example \d or \u sequences in scripts).
          out += '\\';
          break;
        }
      }
      return out;
    }

    // Recovers a field from damaged JSON that strict parsing could not handle. Field keys are only
    // accepted at object-key positions; string values may contain raw quotes/newlines and may end with an
    // escaped quote; bare numbers/booleans are returned as text.
    std::optional<std::string> looseJsonField(std::string_view text, std::initializer_list<const char*> keys) {
      for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '"') {
          continue;
        }
        std::size_t start = i;
        if (i > 0 && text[i - 1] == '\\') {
          start = i - 1;
        }
        std::size_t before = start;
        while (before > 0 && std::isspace(static_cast<unsigned char>(text[before - 1]))) {
          --before;
        }
        if (before > 0 && text[before - 1] != '{' && text[before - 1] != ',') {
          continue;
        }
        std::size_t pos = i + 1;
        const std::size_t keyStart = pos;
        while (pos < text.size() && text[pos] != '"' && text[pos] != '\\' && pos - keyStart <= 48) {
          ++pos;
        }
        if (pos >= text.size() || pos == keyStart) {
          continue;
        }
        const std::string_view keyName = text.substr(keyStart, pos - keyStart);
        bool matches = false;
        for (const char* key : keys) {
          if (keyName == key) {
            matches = true;
            break;
          }
        }
        if (!matches) {
          continue;
        }
        if (text[pos] == '\\') {
          if (pos + 1 >= text.size() || text[pos + 1] != '"') {
            continue;
          }
          pos += 2;
        } else {
          ++pos;
        }
        pos = skipJsonWhitespace(text, pos);
        if (pos >= text.size() || text[pos] != ':') {
          continue;
        }
        pos = skipJsonWhitespace(text, pos + 1);
        if (pos < text.size() && text[pos] == '\\' && pos + 1 < text.size() && text[pos + 1] == '"') {
          ++pos;
        }
        if (pos >= text.size()) {
          continue;
        }
        if (text[pos] != '"') {
          // Bare scalar (number, true, false, null).
          std::size_t end = pos;
          while (end < text.size()
                 && text[end] != ','
                 && text[end] != '}'
                 && text[end] != ']'
                 && !std::isspace(static_cast<unsigned char>(text[end]))) {
            ++end;
          }
          if (end > pos) {
            return std::string(text.substr(pos, end - pos));
          }
          continue;
        }
        const std::size_t valueStart = pos + 1;
        for (std::size_t q = valueStart; q < text.size(); ++q) {
          if (text[q] != '"') {
            continue;
          }
          const std::size_t after = skipJsonWhitespace(text, q + 1);
          bool closes = after >= text.size();
          if (!closes && (text[after] == '}' || text[after] == ']')) {
            closes = true;
          }
          if (!closes && text[after] == ',' && looksLikeNextKey(text, after)) {
            closes = true;
          }
          if (!closes) {
            continue;
          }
          std::size_t rawEnd = q;
          if (backslashesBefore(text, q) % 2 == 1) {
            --rawEnd;
          }
          return decodeLooseString(text.substr(valueStart, rawEnd - valueStart));
        }
      }
      return std::nullopt;
    }

    std::vector<std::string> containerSnippets(std::string_view text) {
      std::vector<std::string> snippets;
      std::size_t index = 0;
      while (index < text.size()) {
        const char c = text[index];
        if (c != '{' && c != '[') {
          ++index;
          continue;
        }
        auto container = balancedContainer(text, index);
        if (!container) {
          ++index;
          continue;
        }
        index += container->size();
        snippets.emplace_back(std::move(*container));
      }
      return snippets;
    }

    bool looksLikeActionJson(std::string_view text) {
      for (const char* key : {"type", "action", "actions"}) {
        const std::string plainNeedle = std::string("\"") + key + "\"";
        const std::string escapedNeedle = std::string("\\\"") + key + "\\\"";
        for (const auto& needle : {plainNeedle, escapedNeedle}) {
          std::size_t at = 0;
          while ((at = text.find(needle, at)) != std::string_view::npos) {
            std::size_t pos = skipJsonWhitespace(text, at + needle.size());
            if (pos < text.size() && text[pos] == ':') {
              pos = skipJsonWhitespace(text, pos + 1);
              if (pos < text.size()
                  && (text[pos] == '"' || (text[pos] == '\\' && pos + 1 < text.size() && text[pos + 1] == '"'))) {
                return true;
              }
            }
            at += needle.size();
          }
        }
      }
      return false;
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
        if (const auto offset = jsonInt(object, {"offset", "start_line", "from_line"})) {
          action.offset = static_cast<int>(std::max(0L, *offset));
        }
        if (const auto limit = jsonInt(object, {"limit", "lines", "line_count"})) {
          action.limit = static_cast<int>(std::max(0L, *limit));
        }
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
      if (kind == "edit_file" || kind == "edit" || kind == "update_file" || kind == "replace_file") {
        const auto path = jsonString(object, {"path", "file", "filename"});
        if (!path || trimView(*path).empty()) {
          return std::unexpected(i18n::tr("ai.error.missing-path"));
        }
        const auto content = jsonString(object, {"content", "text", "file_content"});
        if (!content) {
          return std::unexpected(i18n::tr("ai.error.missing-content"));
        }
        action.kind = AiActionKind::EditFile;
        action.path = std::string(trimView(*path));
        action.content = *content;
        return action;
      }
      if (kind == "move"
          || kind == "move_file"
          || kind == "move_path"
          || kind == "mv"
          || kind == "copy"
          || kind == "copy_file"
          || kind == "copy_path"
          || kind == "cp") {
        const auto path = jsonString(object, {"path", "file", "source", "from", "filename"});
        if (!path || trimView(*path).empty()) {
          return std::unexpected(i18n::tr("ai.error.missing-path"));
        }
        const auto destination = jsonString(object, {"destination", "to", "target", "dest", "directory"});
        if (!destination || trimView(*destination).empty()) {
          return std::unexpected(i18n::tr("ai.error.missing-destination"));
        }
        action.kind = (kind == "move" || kind == "move_file" || kind == "move_path" || kind == "mv")
            ? AiActionKind::MovePath
            : AiActionKind::CopyPath;
        action.path = std::string(trimView(*path));
        action.destination = std::string(trimView(*destination));
        return action;
      }
      if (kind == "rename" || kind == "rename_file" || kind == "rename_path") {
        const auto path = jsonString(object, {"path", "file", "filename"});
        if (!path || trimView(*path).empty()) {
          return std::unexpected(i18n::tr("ai.error.missing-path"));
        }
        const auto destination = jsonString(object, {"name", "new_name", "destination", "to"});
        if (!destination || trimView(*destination).empty()) {
          return std::unexpected(i18n::tr("ai.error.missing-destination"));
        }
        action.kind = AiActionKind::RenamePath;
        action.path = std::string(trimView(*path));
        action.destination = std::string(trimView(*destination));
        return action;
      }
      if (kind == "mkdir" || kind == "make_directory" || kind == "create_directory") {
        const auto path = jsonString(object, {"path", "directory", "folder"});
        if (!path || trimView(*path).empty()) {
          return std::unexpected(i18n::tr("ai.error.missing-path"));
        }
        action.kind = AiActionKind::MakeDirectory;
        action.path = std::string(trimView(*path));
        return action;
      }
      if (kind == "search_files" || kind == "search" || kind == "find_files" || kind == "grep") {
        auto path = jsonString(object, {"path", "directory", "folder"});
        if (!path || trimView(*path).empty()) {
          path = ".";
        }
        const auto pattern = jsonString(object, {"pattern", "glob", "name", "filename"});
        const auto query = jsonString(object, {"query", "content", "text", "contains"});
        const std::string patternText = pattern ? std::string(trimView(*pattern)) : std::string();
        const std::string queryText = query ? std::string(trimView(*query)) : std::string();
        if (patternText.empty() && queryText.empty()) {
          return std::unexpected(i18n::tr("ai.error.missing-search"));
        }
        action.kind = AiActionKind::SearchFiles;
        action.path = std::string(trimView(*path));
        action.pattern = patternText;
        action.query = queryText;
        action.regex = kind == "grep" || jsonBool(object, {"regex", "regular_expression"}).value_or(false);
        if (const auto limit = jsonInt(object, {"limit", "max_results", "maxResults"})) {
          action.limit = static_cast<int>(std::clamp(*limit, 1L, 200L));
        } else {
          action.limit = 50;
        }
        return action;
      }
      if (kind == "web_search" || kind == "search_web") {
        const auto query = jsonString(object, {"query", "q", "keywords"});
        if (!query || trimView(*query).empty()) {
          return std::unexpected(i18n::tr("ai.error.missing-search"));
        }
        action.kind = AiActionKind::WebSearch;
        action.query = std::string(trimView(*query));
        return action;
      }
      if (kind == "list_directory" || kind == "list_dir" || kind == "ls") {
        auto path = jsonString(object, {"path", "directory", "folder"});
        if (!path || trimView(*path).empty()) {
          path = ".";
        }
        action.kind = AiActionKind::ListDirectory;
        action.path = std::string(trimView(*path));
        if (const auto offset = jsonInt(object, {"offset", "start", "from"})) {
          action.offset = static_cast<int>(std::clamp(*offset, 0L, 100000L));
        }
        if (const auto limit = jsonInt(object, {"limit", "count", "max_entries"})) {
          action.limit = static_cast<int>(std::clamp(*limit, 1L, 200L));
        } else {
          action.limit = 200;
        }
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

    // Builds a JSON-like object from damaged text with loose field extraction; fromJson then performs the
    // same validation as for strict JSON.
    std::optional<Json> looseActionObject(std::string_view text) {
      Json object = Json::object();
      const auto take = [&](const char* field, std::initializer_list<const char*> keys) {
        if (object.contains(field)) {
          return;
        }
        if (auto value = looseJsonField(text, keys)) {
          object[field] = std::move(*value);
        }
      };
      take("type", {"type", "action"});
      take("path", {"path", "file", "filename", "source", "from", "directory", "folder"});
      take("destination", {"destination", "to", "target", "dest", "directory", "name", "new_name"});
      take("name", {"name", "new_name"});
      take("content", {"content", "text", "file_content"});
      take("pattern", {"pattern", "glob", "name", "filename"});
      take("query", {"query", "content", "text", "contains", "q", "keywords"});
      take("language", {"language", "lang", "interpreter"});
      take("script", {"script", "code", "source"});
      take("explanation", {"explanation", "description"});
      take("risk", {"risk", "risk_level", "riskLevel"});
      take("offset", {"offset", "start_line", "from_line", "start"});
      take("limit", {"limit", "lines", "line_count", "count", "max_entries", "max_results", "maxResults"});
      take("regex", {"regex", "regular_expression"});
      if (object.empty()) {
        return std::nullopt;
      }
      return object;
    }

    std::expected<std::vector<AiAction>, std::string> parseAiActionsDepth(std::string_view response, int depth) {
      const std::string_view trimmed = trimView(response);
      if (trimmed.empty()) {
        return std::unexpected(i18n::tr("ai.error.empty-response"));
      }
      // A model sometimes wraps the action JSON in a JSON string literal.
      if (depth < 2 && trimmed.size() >= 2 && trimmed.front() == '"' && trimmed.back() == '"') {
        const Json parsed = Json::parse(trimmed, nullptr, false);
        if (parsed.is_string()) {
          return parseAiActionsDepth(trimView(parsed.get<std::string>()), depth + 1);
        }
      }
      if (auto parsed = parseContainer(trimmed)) {
        return fromJson(std::move(*parsed));
      }
      if (const auto body = fencedJsonBody(trimmed); body && depth < 2) {
        auto inner = parseAiActionsDepth(trimView(*body), depth + 1);
        if (inner || looksLikeActionJson(*body)) {
          return inner;
        }
      }
      const std::string original(trimmed);
      const std::string repaired = repairJsonText(trimmed);
      if (repaired != original) {
        if (auto parsed = parseContainer(repaired)) {
          return fromJson(std::move(*parsed));
        }
      }
      // One or more action objects/arrays, including comma-separated objects without an outer array.
      const std::vector<std::string> sources =
          repaired == original ? std::vector<std::string>{original} : std::vector<std::string>{repaired, original};
      for (const auto& source : sources) {
        std::vector<std::vector<AiAction>> groups;
        std::optional<std::string> error;
        for (const auto& snippet : containerSnippets(source)) {
          Json parsed = Json::parse(snippet, nullptr, false);
          if (parsed.is_discarded()) {
            parsed = Json::parse(repairJsonText(snippet), nullptr, false);
          }
          const bool parsedContainer = !parsed.is_discarded() && (parsed.is_array() || parsed.is_object());
          const bool actionShaped = parsedContainer
              && (parsed.is_array()
                  || parsed.contains("type")
                  || parsed.contains("action")
                  || parsed.contains("actions"));
          if (actionShaped) {
            auto result = fromJson(std::move(parsed));
            if (!result) {
              error = result.error();
              break;
            }
            groups.push_back(std::move(*result));
            continue;
          }
          if (!looksLikeActionJson(snippet)) {
            continue;
          }
          auto loose = looseActionObject(snippet);
          if (!loose) {
            error = i18n::tr("ai.error.invalid-action");
            break;
          }
          auto result = fromJson(std::move(*loose));
          if (!result) {
            error = result.error();
            break;
          }
          groups.push_back(std::move(*result));
        }
        if (error) {
          return std::unexpected(*error);
        }
        if (groups.empty()) {
          continue;
        }
        if (groups.size() == 1) {
          return std::move(groups.front());
        }
        std::vector<AiAction> merged;
        for (auto& group : groups) {
          for (auto& action : group) {
            merged.push_back(std::move(action));
          }
        }
        if (merged.size() > kMaxActionsPerBatch) {
          return std::unexpected(
              i18n::tr("ai.error.too-many-actions", "limit", static_cast<long>(kMaxActionsPerBatch))
          );
        }
        for (const auto& action : merged) {
          if (action.kind == AiActionKind::Reply) {
            return std::unexpected(i18n::tr("ai.error.reply-not-alone"));
          }
        }
        return merged;
      }
      // Damaged single object: recover fields loosely (only for object-like text or action markers, so
      // prose that merely contains a braced pair of quoted words stays a plain reply).
      if (looksLikeActionJson(trimmed) || trimmed.starts_with('{')) {
        if (auto loose = looseActionObject(trimmed)) {
          return fromJson(std::move(*loose));
        }
      }
      // Looks like an action payload but could not be recovered: report an error so the model retries
      // instead of showing broken JSON to the user as chat text.
      if (looksLikeActionJson(trimmed)) {
        return std::unexpected(i18n::tr("ai.error.invalid-action"));
      }
      // Not JSON: treat the reply as plain chat text.
      AiAction reply;
      reply.kind = AiActionKind::Reply;
      reply.content = original;
      return std::vector<AiAction>{std::move(reply)};
    }
  } // namespace

  std::expected<std::vector<AiAction>, std::string> parseAiActions(std::string_view response) {
    return parseAiActionsDepth(response, 0);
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

  AiFileResult readAiFile(const std::string& path, std::size_t maxBytes, int offsetLine, int limitLines) {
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
    if (offsetLine > 0 || limitLines > 0) {
      std::ifstream in(target, std::ios::binary);
      if (!in) {
        return {.ok = false, .text = i18n::tr("ai.tool.error-io")};
      }
      const int first = std::max(1, offsetLine);
      const int last = limitLines > 0 ? first + limitLines - 1 : std::numeric_limits<int>::max();
      std::string line;
      std::string content;
      int lineNumber = 0;
      bool truncated = false;
      while (std::getline(in, line)) {
        ++lineNumber;
        if (lineNumber < first) {
          continue;
        }
        if (lineNumber > last) {
          break;
        }
        if (line.contains('\0')) {
          return {.ok = false, .text = i18n::tr("ai.tool.error-binary")};
        }
        const std::string entry = std::to_string(lineNumber) + "\t" + line + "\n";
        if (content.size() + entry.size() > maxBytes) {
          truncated = true;
          break;
        }
        content += entry;
      }
      if (content.empty() && lineNumber < first) {
        return {.ok = false, .text = i18n::tr("ai.tool.error-range", "offset", static_cast<long>(first))};
      }
      if (!g_utf8_validate(content.data(), static_cast<gssize>(content.size()), nullptr)) {
        return {.ok = false, .text = i18n::tr("ai.tool.error-encoding")};
      }
      if (truncated) {
        content += i18n::tr("ai.tool.range-truncated", "bytes", static_cast<long>(maxBytes));
        content += '\n';
      }
      return {.ok = true, .text = std::move(content)};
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

  AiFileResult listAiDirectory(const std::string& path, std::size_t maxEntries, std::size_t offset) {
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
    const std::size_t end = std::min(names.size(), offset + maxEntries);
    std::string text;
    for (std::size_t i = offset; i < end; ++i) {
      if (!text.empty()) {
        text += '\n';
      }
      text += names[i];
    }
    if (end < names.size()) {
      if (!text.empty()) {
        text += '\n';
      }
      text += i18n::tr(
          "ai.tool.list-truncated", "shown", static_cast<long>(end - offset), "total", static_cast<long>(names.size()),
          "offset", static_cast<long>(end)
      );
    } else if (offset > 0 && text.empty()) {
      text = i18n::tr("ai.tool.list-empty-range", "total", static_cast<long>(names.size()));
    }
    return {.ok = true, .text = std::move(text)};
  }

  AiFileResult searchAiFiles(
      const std::string& directory, std::string_view pattern, std::string_view query, std::size_t maxResults, bool regex
  ) {
    std::error_code ec;
    const std::filesystem::path root(directory);
    if (!std::filesystem::exists(root, ec)) {
      return {.ok = false, .text = i18n::tr("ai.tool.error-missing")};
    }
    if (!std::filesystem::is_directory(root, ec)) {
      return {.ok = false, .text = i18n::tr("ai.tool.error-not-directory")};
    }
    const std::string patternText(trimView(pattern));
    const std::string queryText(trimView(query));
    const std::string queryLower = lower(queryText);
    std::optional<std::regex> regexPattern;
    if (regex && !queryText.empty()) {
      try {
        regexPattern.emplace(queryText, std::regex::ECMAScript | std::regex::icase);
      } catch (const std::regex_error&) {
        return {.ok = false, .text = i18n::tr("ai.tool.error-regex", "query", queryText)};
      }
    }
    std::vector<std::string> results;
    bool truncated = false;
    std::size_t visited = 0;
    constexpr std::size_t kMaxVisited = 50000;
    std::filesystem::recursive_directory_iterator it(
        root, std::filesystem::directory_options::skip_permission_denied, ec
    );
    const std::filesystem::recursive_directory_iterator end;
    for (; !ec && it != end; it.increment(ec)) {
      if (++visited > kMaxVisited) {
        truncated = true;
        break;
      }
      const auto& entryPath = it->path();
      std::error_code entryEc;
      if (it->is_directory(entryEc)) {
        if (entryPath.filename() == ".git") {
          it.disable_recursion_pending();
        }
        continue;
      }
      if (!it->is_regular_file(entryEc)) {
        continue;
      }
      if (!patternText.empty() && ::fnmatch(patternText.c_str(), entryPath.filename().c_str(), 0) != 0) {
        continue;
      }
      const auto relative = std::filesystem::relative(entryPath, root, entryEc);
      if (entryEc) {
        continue;
      }
      const std::string relativeText = sanitizedUtf8(relative.generic_string());
      if (queryLower.empty()) {
        results.push_back(relativeText);
        if (results.size() >= maxResults) {
          truncated = true;
          break;
        }
        continue;
      }
      const auto size = it->file_size(entryEc);
      if (entryEc || size > 1024 * 1024) {
        continue;
      }
      std::ifstream in(entryPath, std::ios::binary);
      if (!in) {
        continue;
      }
      std::string line;
      int lineNumber = 0;
      while (std::getline(in, line)) {
        ++lineNumber;
        if (line.contains('\0')) {
          break;
        }
        if (!g_utf8_validate(line.data(), static_cast<gssize>(line.size()), nullptr)) {
          break;
        }
        const bool matched = regexPattern ? std::regex_search(line, *regexPattern) : lower(line).contains(queryLower);
        if (!matched) {
          continue;
        }
        std::string snippet = sanitizedUtf8(line);
        if (snippet.size() > 200) {
          snippet.resize(200);
          snippet = sanitizedUtf8(snippet);
          snippet += "…";
        }
        std::string entry = relativeText;
        entry += ':';
        entry += std::to_string(lineNumber);
        entry += ": ";
        entry += snippet;
        results.push_back(std::move(entry));
        if (results.size() >= maxResults) {
          truncated = true;
          break;
        }
      }
      if (truncated) {
        break;
      }
    }
    if (ec) {
      return {.ok = false, .text = i18n::tr("ai.tool.error-io")};
    }
    std::ranges::sort(results);
    std::string text;
    for (const auto& result : results) {
      if (!text.empty()) {
        text += '\n';
      }
      text += result;
    }
    if (truncated) {
      if (!text.empty()) {
        text += '\n';
      }
      text += i18n::tr("ai.tool.search-truncated", "limit", static_cast<long>(maxResults));
    }
    return {.ok = true, .text = std::move(text)};
  }

} // namespace luciole::ai
