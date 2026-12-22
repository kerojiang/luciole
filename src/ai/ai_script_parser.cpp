#include "ai/ai_script_parser.h"

#include "i18n/i18n.h"

#include <algorithm>
#include <cctype>
#include <optional>
#include <string>
#include <string_view>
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

    std::optional<std::string> normalizeLanguage(const std::string& raw) {
      const std::string value = lower(std::string(trimView(raw)));
      if (value.empty() || value == "bash" || value == "sh" || value == "shell" || value == "zsh") {
        return "bash";
      }
      if (value == "python" || value == "python3" || value == "py") {
        return "python";
      }
      return std::nullopt;
    }

    std::string normalizeRisk(std::string raw) {
      raw = lower(std::string(trimView(raw)));
      if (raw == "low" || raw == "medium" || raw == "high") {
        return raw;
      }
      return "medium";
    }

    std::expected<AiScriptResult, std::string> fromJsonObject(const Json& object) {
      AiScriptResult result;
      if (const auto language = object.find("language"); language != object.end() && language->is_string()) {
        const std::string raw = language->get<std::string>();
        const auto normalized = normalizeLanguage(raw);
        if (!normalized) {
          return std::unexpected(i18n::tr("ai.error.unsupported-language", "language", raw));
        }
        result.language = *normalized;
      } else {
        result.language = "bash";
      }
      const auto script = object.find("script");
      if (script == object.end() || !script->is_string()) {
        return std::unexpected(i18n::tr("ai.error.empty-script"));
      }
      result.script = script->get<std::string>();
      if (trimView(result.script).empty()) {
        return std::unexpected(i18n::tr("ai.error.empty-script"));
      }
      if (const auto explanation = object.find("explanation"); explanation != object.end() && explanation->is_string()) {
        result.explanation = explanation->get<std::string>();
      }
      if (const auto risk = object.find("risk_level"); risk != object.end() && risk->is_string()) {
        result.riskLevel = normalizeRisk(risk->get<std::string>());
      } else if (const auto camel = object.find("riskLevel"); camel != object.end() && camel->is_string()) {
        result.riskLevel = normalizeRisk(camel->get<std::string>());
      } else {
        result.riskLevel = "medium";
      }
      return result;
    }

    // Returns the first complete JSON object embedded in `text`, respecting quoted strings and escapes.
    std::optional<std::string> findFirstJsonObject(std::string_view text) {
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

    struct CodeFence {
      std::string tag;
      std::string body;
    };

    std::vector<CodeFence> extractCodeFences(std::string_view content) {
      std::vector<CodeFence> fences;
      std::size_t offset = 0;
      while (offset < content.size()) {
        const auto open = content.find("```", offset);
        if (open == std::string_view::npos) {
          break;
        }
        const auto lineEnd = content.find('\n', open + 3);
        if (lineEnd == std::string_view::npos) {
          break;
        }
        const std::string tag(trimView(content.substr(open + 3, lineEnd - (open + 3))));
        const auto close = content.find("```", lineEnd + 1);
        if (close == std::string_view::npos) {
          break;
        }
        fences.push_back({.tag = tag, .body = std::string(content.substr(lineEnd + 1, close - (lineEnd + 1)))});
        offset = close + 3;
      }
      return fences;
    }

    std::expected<AiScriptResult, std::string> parseJsonCandidate(const std::string& text) {
      const Json parsed = Json::parse(text, nullptr, false);
      if (parsed.is_discarded()) {
        return std::unexpected(i18n::tr("ai.error.parse-failed"));
      }
      if (!parsed.is_object()) {
        return std::unexpected(i18n::tr("ai.error.parse-failed"));
      }
      return fromJsonObject(parsed);
    }

    std::expected<AiScriptResult, std::string> scriptFromFence(const CodeFence& fence) {
      const std::string tag = lower(fence.tag);
      const bool looksJson = tag == "json" || tag == "jsonc" || tag.empty();
      if (looksJson) {
        const auto parsed = parseJsonCandidate(fence.body);
        if (parsed) {
          return parsed;
        }
        if (tag == "json" || tag == "jsonc") {
          return parsed;
        }
      }
      const std::string body = std::string(trimView(fence.body));
      if (body.empty()) {
        return std::unexpected(i18n::tr("ai.error.empty-script"));
      }
      AiScriptResult result;
      if (tag == "python" || tag == "python3" || tag == "py") {
        result.language = "python";
      } else if (tag == "bash" || tag == "sh" || tag == "shell" || tag == "zsh") {
        result.language = "bash";
      } else if (looksJson) {
        // A fenced block without a usable tag: only accept it when it actually looks like a shell script.
        result.language = body.starts_with("#!") && body.find("python") != std::string::npos ? "python" : "bash";
      } else {
        return std::unexpected(i18n::tr("ai.error.parse-failed"));
      }
      result.script = body;
      result.riskLevel = "medium";
      return result;
    }
  } // namespace

  std::expected<AiScriptResult, std::string> parseAiScriptResponse(std::string_view content) {
    const std::string_view trimmed = trimView(content);
    if (trimmed.empty()) {
      return std::unexpected(i18n::tr("ai.error.empty-response"));
    }

    // 1. Strict JSON (or JSON with surrounding whitespace).
    {
      const Json parsed = Json::parse(trimmed.begin(), trimmed.end(), nullptr, false);
      if (!parsed.is_discarded()) {
        if (parsed.is_object()) {
          return fromJsonObject(parsed);
        }
        return std::unexpected(i18n::tr("ai.error.parse-failed"));
      }
    }

    std::expected<AiScriptResult, std::string> fenceResult = std::unexpected(i18n::tr("ai.error.parse-failed"));
    bool sawFence = false;
    for (const auto& fence : extractCodeFences(trimmed)) {
      sawFence = true;
      const auto parsed = scriptFromFence(fence);
      if (parsed) {
        return parsed;
      }
      // Keep the most specific error (for example "unsupported language" or "empty script").
      if (parsed.error() != i18n::tr("ai.error.parse-failed")) {
        fenceResult = parsed;
      }
    }

    // 2. A JSON object buried inside prose.
    if (const auto embedded = findFirstJsonObject(trimmed)) {
      const auto parsed = parseJsonCandidate(*embedded);
      if (parsed) {
        return parsed;
      }
      if (parsed.error() != i18n::tr("ai.error.parse-failed")) {
        return parsed;
      }
    }

    if (sawFence && fenceResult.error() != i18n::tr("ai.error.parse-failed")) {
      return fenceResult;
    }
    return std::unexpected(i18n::tr("ai.error.parse-failed"));
  }

} // namespace luciole::ai
