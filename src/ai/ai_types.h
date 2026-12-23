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
    int timeoutSeconds = 60;

    bool operator==(const AiProfile&) const = default;
  };

  // User-facing AI configuration parsed from the [ai] table of config.toml.
  // The flat fields always mirror the selected profile; `profiles` is empty for legacy single-profile configs.
  struct AiConfig {
    bool enabled = false;
    std::string provider = "openai-compatible";

    std::string baseUrl = "http://127.0.0.1:11434/v1";
    std::string apiKey;
    std::string model;

    int timeoutSeconds = 60;

    std::vector<AiProfile> profiles;
    // Name of the selected profile in `profiles`; empty in legacy single-profile mode.
    std::string activeProfile;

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

  // One message of the multi-turn conversation sent to the model.
  struct AiMessage {
    std::string role; // "user" or "assistant"
    std::string content;
    std::vector<AiAttachment> attachments;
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
    bool timedOut = false;
    bool cancelled = false;
  };

} // namespace luciole::ai
