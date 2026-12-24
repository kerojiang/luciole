#pragma once

#include "ai/ai_types.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace luciole::ai {

  // One persisted chat session (belongs to the working directory it was created in).
  struct AiSession {
    std::string id;
    std::string title;
    std::int64_t updatedAt = 0;
    std::vector<AiMessage> messages;
  };

  // Default storage folder for session files: $XDG_CONFIG_HOME/luciole/ai-sessions.
  std::filesystem::path aiSessionsDirectory();

  // JSON serialization of the session list. Images larger than the session file budget are dropped from
  // the oldest sessions first so the file stays bounded.
  std::string serializeAiSessions(const std::vector<AiSession>& sessions);
  std::vector<AiSession> parseAiSessions(std::string_view text);

  // One file per working directory, keyed by a hash of its path.
  std::vector<AiSession> loadAiSessionsForDirectory(
      const std::string& workingDirectory, const std::filesystem::path& directory = aiSessionsDirectory()
  );
  bool saveAiSessionsForDirectory(
      const std::string& workingDirectory, const std::vector<AiSession>& sessions,
      const std::filesystem::path& directory = aiSessionsDirectory()
  );
  std::filesystem::path aiSessionFilePath(const std::string& workingDirectory, const std::filesystem::path& directory);

  // Markdown export of one session.
  std::string aiSessionToMarkdown(const AiSession& session);
  // Picks the session that should become active after removing `id` from the displayed list order:
  // the following session, or the preceding one when `id` is the last. Empty when none remains.
  std::string aiSessionNeighbourId(const std::vector<AiSession>& sessions, const std::string& id);
  // A short title derived from the first user message.
  std::string aiSessionTitle(std::string_view text);
  // User-visible text of a message: prefers `displayContent`, and strips the injected translate prompt
  // prefix from older sessions that stored the raw prompt as content.
  std::string aiUserVisibleText(const AiMessage& message);
  std::string newAiSessionId();

} // namespace luciole::ai
