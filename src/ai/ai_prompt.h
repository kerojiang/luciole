#pragma once

#include "ai/ai_chat.h"
#include "ai/ai_types.h"

#include <string>

namespace luciole::ai {

  // System prompt for the chat assistant: role, current folder context, available file/script actions,
  // safety rules and the strict JSON response schema.
  std::string buildAiSystemPrompt(const AiConfig& config, const AiRequestContext& context);

} // namespace luciole::ai
