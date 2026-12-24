#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace luciole::ai {

  // One saved backend + model pair (a "profile" of the [ai] table) that can be selected in the panel.
  struct AiProfile {
    std::string name;
    std::string provider = "openai-compatible";
    std::string baseUrl = "http://127.0.0.1:11434/v1";
    std::string apiKey;
    std::string model;
    // 0 = leave the backend default; otherwise sent as `temperature` / `max_tokens` in the request.
    double temperature = 0.0;
    int maxTokens = 0;
    // Empty = use the built-in system prompt; otherwise prepended to it.
    std::string systemPrompt = {}; // NOLINT(readability-redundant-member-init): avoid -Wmissing-field-initializers
    // Extra HTTP headers, one "Name: Value" per line. Reserved headers cannot be overridden.
    std::string headers = {}; // NOLINT(readability-redundant-member-init): avoid -Wmissing-field-initializers

    bool operator==(const AiProfile&) const = default;
  };

  // [ai.safety] script execution policy. `blockedCommands` entries are command names; a trailing '*'
  // matches a prefix (for example "mkfs*").
  struct AiSafetyConfig {
    bool requireConfirmation = true;
    bool sandbox = true;
    std::vector<std::string> blockedCommands = {
        "sudo",  "su",     "doas",       "pkexec",   "fdisk",    "parted",   "wipefs", "sfdisk",  "cfdisk",
        "gdisk", "sgdisk", "blkdiscard", "shutdown", "reboot",   "poweroff", "halt",   "init",    "telinit",
        "mount", "umount", "chroot",     "insmod",   "modprobe", "sysctl",   "mkfs*",  "mkswap*",
    };

    bool operator==(const AiSafetyConfig&) const = default;
  };

  // User-facing AI configuration parsed from the [ai] table of config.toml.
  // The flat fields always mirror the selected profile; `profiles` is empty for legacy single-profile configs.
  struct AiConfig {
    bool enabled = false;
    std::string provider = "openai-compatible";

    std::string baseUrl = "http://127.0.0.1:11434/v1";
    std::string apiKey;
    std::string model;

    std::vector<AiProfile> profiles;
    // Name of the selected profile in `profiles`; empty in legacy single-profile mode.
    std::string activeProfile;

    // "prompt" (JSON actions inside reply text) or "native" (OpenAI tools/function calling).
    std::string toolMode = "prompt";
    // Soft token budget used to trim the conversation before each request.
    int contextBudgetTokens = 24000;
    // Mirrors the active profile's optional tuning fields.
    double temperature = 0.0;
    int maxTokens = 0;
    std::string systemPrompt = {}; // NOLINT(readability-redundant-member-init): avoid -Wmissing-field-initializers
    std::string headers = {};      // NOLINT(readability-redundant-member-init): avoid -Wmissing-field-initializers
    // Local knowledge directories for context injection (one absolute path per line).
    std::vector<std::string> knowledgeDirs = {}; // NOLINT(readability-redundant-member-init): see systemPrompt
    // Web search source: "auto" (Bing then DuckDuckGo Lite), "bing", "duckduckgo" or "off".
    std::string webSearchProvider = "auto";
    AiSafetyConfig safety{};

    bool operator==(const AiConfig&) const = default;

    // Profiles as shown to the user: `profiles`, or one synthesized profile when this is a legacy flat config.
    std::vector<AiProfile> profileList() const;
    // The selected profile (same values as the flat fields, including its name).
    AiProfile currentProfile() const;
    // Name of the selected profile ("profile" for legacy flat configs).
    std::string activeProfileName() const;
    // Makes the profile named `name` active and mirrors its fields into the flat fields. False when unknown.
    bool selectProfile(std::string_view name);
    // Copies the flat fields into the active profile entry; no-op for legacy configs.
    void syncActiveProfile();
    // Converts a legacy flat config into a one-entry profile list (keeping the flat fields in sync).
    void ensureProfiles();
    // Appends a copy of the active profile under a fresh name, selects it and returns the new name.
    std::string addProfile();
    // Saves the currently edited flat fields as a new profile and restores the profile named
    // `base.name` to `base`'s fields, so editing an existing profile and pressing "+" never
    // overwrites the previous configuration. Returns the new profile name.
    std::string addProfileKeepingBase(const AiProfile& base);
    // Removes the active profile; keeps at least one profile. Returns false when nothing was removed.
    bool removeActiveProfile();
  };

  // One file attached to a user message: images travel as OpenAI "image_url" data URLs, text files are
  // appended to the message text so every OpenAI-compatible backend can read them.
  enum class AiAttachmentKind : std::uint8_t { Image, Text };

  struct AiAttachment {
    AiAttachmentKind kind = AiAttachmentKind::Text;
    // File name shown in the panel and used as the text attachment heading.
    std::string name;
    // "image/png" for images, "text/plain" for text files.
    std::string mimeType;
    // Image: base64-encoded bytes. Text: UTF-8 file content.
    std::string data;

    bool operator==(const AiAttachment&) const = default;
  };

  // Upper bound on attachments waiting in the panel input for one message.
  inline constexpr std::size_t kMaxPendingAttachments = 8;

  // One native tool call requested by the model (OpenAI tools/function calling).
  struct AiToolCall {
    std::string id;
    std::string name;
    std::string arguments;
  };

  // One message of the multi-turn conversation sent to the model.
  struct AiMessage {
    std::string role; // "user", "assistant" or "tool"
    std::string content;
    // User-visible text when it differs from `content` (e.g. a translate button request shows only the input text).
    std::string displayContent{};            // NOLINT(readability-redundant-member-init)
    std::vector<AiAttachment> attachments{}; // NOLINT(readability-redundant-member-init): designated initializers
    // Assistant messages in native tool mode: the tool calls requested by the model.
    std::vector<AiToolCall> toolCalls{}; // NOLINT(readability-redundant-member-init)
    // Tool messages in native tool mode: the id of the call this result answers.
    std::string toolCallId{}; // NOLINT(readability-redundant-member-init)
  };

  // Everything the model needs to know about the user's current context.
  struct AiRequestContext {
    std::string currentDirectory;
    std::vector<std::string> selectedFiles;
    std::string userInstruction;
  };

  // Script proposed by the model through a run_script action. The model chooses bash or python.
  struct AiScriptResult {
    std::string language = "bash";
    std::string script;
    std::string explanation;
    // Model self-reported risk ("low"/"medium"/"high"). Only a hint for the static review, never trusted as
    // the verdict: the local assessment decides whether the user must confirm.
    std::string riskLevel = "medium";
  };

  // Result of the local static risk assessment run before a script is executed.
  enum class ScriptRiskLevel {
    // No risk point found: the script only runs read-only commands inside the working directory.
    Safe,
    // At least one concrete risk point found: the user sees every risk point and must confirm.
    Risky,
    // Refused outright (privilege escalation, disk or system destruction); the user cannot confirm it.
    Blocked
  };

  struct ScriptAssessment {
    ScriptRiskLevel level = ScriptRiskLevel::Risky;
    // Concrete risk points shown before confirmation (empty when Safe).
    std::vector<std::string> riskPoints;
    // Reasons the script is refused outright (empty unless Blocked).
    std::vector<std::string> blockers;
    bool allowed() const noexcept { return level != ScriptRiskLevel::Blocked; }
  };

  // Outcome of a confirmed (or safe) script execution.
  struct ExecutionResult {
    int exitCode = -1;
    std::string stdoutText;
    std::string stderrText;
    bool cancelled = false;
  };

} // namespace luciole::ai
