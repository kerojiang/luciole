#pragma once

#include <string>
#include <vector>

namespace luciole::ai {

  // User-facing AI configuration parsed from the [ai] / [ai.safety] tables of config.toml.
  struct AiConfig {
    bool enabled = false;
    std::string provider = "openai-compatible";

    std::string baseUrl = "http://127.0.0.1:11434/v1";
    std::string apiKey;
    std::string model;

    int timeoutSeconds = 60;

    bool requireConfirmation = true;

    std::vector<std::string> forbiddenCommands{defaultForbiddenCommands()};

    bool operator==(const AiConfig&) const = default;

    static std::vector<std::string> defaultForbiddenCommands() {
      return {"sudo", "su", "rm", "mkfs", "dd", "shutdown", "reboot"};
    }
  };

  // One message of the multi-turn conversation sent to the model.
  struct AiMessage {
    std::string role; // "user" or "assistant"
    std::string content;
  };

  // Everything the model needs to know about the user's current context.
  struct AiRequestContext {
    std::string currentDirectory;
    std::vector<std::string> selectedFiles;
    std::string userInstruction;
  };

  // Parsed model response.
  struct AiScriptResult {
    std::string language = "bash";
    std::string script;
    std::string explanation;
    std::string riskLevel = "medium";
  };

  // Result of the static safety review run before every execution, dry-run included.
  struct SafetyResult {
    bool allowed = false;
    std::vector<std::string> warnings;
    std::vector<std::string> errors;
  };

  // Outcome of a dry-run or a confirmed script execution.
  struct ExecutionResult {
    int exitCode = -1;
    std::string stdoutText;
    std::string stderrText;
    bool timedOut = false;
    bool cancelled = false;
  };

} // namespace luciole::ai
