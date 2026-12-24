#pragma once

#include "ai/ai_types.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace luciole::ai {

  // Rough token estimate: ~4 ASCII characters per token, one token per non-ASCII code point and a
  // fixed allowance per image attachment. Good enough to keep requests inside a model's context window.
  std::size_t estimateAiTokens(std::string_view text);
  std::size_t estimateAiMessageTokens(const AiMessage& message);

  // Returns the most recent messages that fit `budgetTokens` (the system prompt is counted too). Older
  // messages are dropped and their count is written to `droppedCount` when provided; callers place the
  // trim notice in the per-request suffix so the retained history prefix stays unchanged. Tool results
  // stay grouped with the assistant tool call that produced them. The last message is always kept.
  std::vector<AiMessage> buildBudgetedHistory(
      const std::vector<AiMessage>& history, std::size_t budgetTokens, std::string_view systemPrompt,
      std::size_t* droppedCount = nullptr
  );

} // namespace luciole::ai
