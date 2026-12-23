#pragma once

#include "ai/ai_types.h"

#include <cstddef>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace luciole::ai {

  // One instruction requested by the model in the chat conversation. File mutations run through
  // Luciole's native OperationHub services (undoable, deletions go to Trash); scripts are risk-assessed
  // before they may run.
  enum class AiActionKind { Reply, ReadFile, ReadImage, WriteFile, ListDirectory, DeleteFile, RunScript };

  // Upper bound on instructions in a single model reply (a JSON array); larger batches are rejected.
  inline constexpr std::size_t kMaxActionsPerBatch = 16;

  struct AiAction {
    AiActionKind kind = AiActionKind::Reply;
    // Reply text for Reply actions, file content for WriteFile actions.
    std::string content;
    std::string path;
    // Payload for RunScript actions.
    AiScriptResult script;
  };

  // Parses one model reply: a single action object, or a JSON array (or {"actions": [...]}) of actions
  // executed in order within one session. A plain (non-JSON) reply becomes a single Reply action with the
  // whole text. Reply may not be mixed into a batch. Error strings are localized and ready for the panel.
  std::expected<std::vector<AiAction>, std::string> parseAiActions(std::string_view response);

  // Resolves `path` relative to `currentDirectory` and returns the canonical absolute path only when it
  // stays inside `currentDirectory` (symlinks resolved). Returns nullopt for any escape attempt.
  std::optional<std::string> confineAiPath(const std::string& currentDirectory, std::string_view path);

  struct AiFileResult {
    bool ok = false;
    std::string text;
  };

  AiFileResult readAiFile(const std::string& path, std::size_t maxBytes = 256 * 1024);
  AiFileResult listAiDirectory(const std::string& path, std::size_t maxEntries = 200);

} // namespace luciole::ai
