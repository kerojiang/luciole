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
  enum class AiActionKind {
    Reply,
    ReadFile,
    ReadImage,
    WriteFile,
    EditFile,
    ListDirectory,
    DeleteFile,
    MovePath,
    CopyPath,
    RenamePath,
    MakeDirectory,
    SearchFiles,
    WebSearch,
    RunScript
  };

  // Upper bound on instructions in a single model reply (a JSON array); larger batches are rejected.
  inline constexpr std::size_t kMaxActionsPerBatch = 16;

  struct AiAction {
    AiActionKind kind = AiActionKind::Reply;
    // Reply text for Reply actions, file content for WriteFile/EditFile actions.
    std::string content;
    std::string path;
    // Move/copy destination directory, or the new name for RenamePath.
    std::string destination;
    // SearchFiles: optional filename glob and optional content substring.
    std::string pattern;
    std::string query;
    // ReadFile/ListDirectory: first line (1-based for ReadFile, 0-based entry index for ListDirectory)
    // and count (0 = all / default).
    int offset = 0;
    int limit = 0;
    // SearchFiles: treat `query` as a regular expression instead of a case-insensitive substring.
    bool regex = false;
    // Payload for RunScript actions.
    AiScriptResult script;
  };

  // Parses one model reply: a single action object, or a JSON array (or {"actions": [...]}) of actions
  // executed in order within one session. Common model formatting mistakes are repaired first
  // (missing outer array brackets, over-escaped or unescaped quotes, raw control characters, invalid
  // backslash escapes, trailing commas, single-quoted/unquoted-key JSON); unrecoverable action JSON
  // returns an error so the reply is never shown verbatim as chat text. A plain (non-JSON) reply becomes
  // a single Reply action with the whole text. Reply may not be mixed into a batch. Error strings are
  // localized and ready for the panel.
  std::expected<std::vector<AiAction>, std::string> parseAiActions(std::string_view response);

  // Resolves `path` relative to `currentDirectory` and returns the canonical absolute path only when it
  // stays inside `currentDirectory` (symlinks resolved). Returns nullopt for any escape attempt.
  std::optional<std::string> confineAiPath(const std::string& currentDirectory, std::string_view path);

  struct AiFileResult {
    bool ok = false;
    std::string text;
  };

  // Reads a text file. `offsetLine` (1-based, 0 = start) and `limitLines` (0 = all) select a line range;
  // `maxBytes` bounds the returned text.
  AiFileResult
  readAiFile(const std::string& path, std::size_t maxBytes = 256 * 1024, int offsetLine = 0, int limitLines = 0);
  AiFileResult listAiDirectory(const std::string& path, std::size_t maxEntries = 200, std::size_t offset = 0);
  // Recursively searches `directory` without following symlinks. `pattern` is an optional filename glob
  // (fnmatch, case-sensitive); `query` is an optional case-insensitive content substring or, when `regex`
  // is true, an ECMAScript regular expression. Returns `relative:line: text` lines for content matches
  // and `relative` lines for name-only matches.
  AiFileResult searchAiFiles(
      const std::string& directory, std::string_view pattern, std::string_view query, std::size_t maxResults = 50,
      bool regex = false
  );

} // namespace luciole::ai
