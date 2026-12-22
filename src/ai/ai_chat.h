#pragma once

#include "ai/ai_types.h"

#include <cstddef>
#include <expected>
#include <string>
#include <string_view>

namespace luciole::ai {

  // One step requested by the model in the chat conversation.
  enum class AiActionKind { Reply, ReadFile, WriteFile, ListDirectory, Script };

  struct AiAction {
    AiActionKind kind = AiActionKind::Reply;
    // Reply text for Reply actions, file content for WriteFile actions.
    std::string content;
    std::string path;
    AiScriptResult script;
    bool dryRun = false;
  };

  // Parses one model reply. A plain (non-JSON) reply becomes a Reply action with the whole text, so chat
  // models that ignore the JSON protocol still talk to the user.
  std::expected<AiAction, std::string> parseAiAction(std::string_view response);

  // File helpers for the assistant's read_file / write_file / list_directory actions.
  std::string resolveAiPath(const std::string& currentDirectory, std::string_view path);

  struct AiFileResult {
    bool ok = false;
    std::string text;
  };

  AiFileResult readAiFile(const std::string& path, std::size_t maxBytes = 256 * 1024);
  AiFileResult writeAiFile(const std::string& path, std::string_view content);
  AiFileResult listAiDirectory(const std::string& path, std::size_t maxEntries = 200);

} // namespace luciole::ai
