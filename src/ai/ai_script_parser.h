#pragma once

#include "ai/ai_types.h"

#include <expected>
#include <string>
#include <string_view>

namespace luciole::ai {

  // Parses the model reply into a script result. Accepts strict JSON, JSON inside a Markdown code fence, and
  // a Bash/Python code fence as a fallback. Error strings are localized and ready for the panel.
  std::expected<AiScriptResult, std::string> parseAiScriptResponse(std::string_view content);

} // namespace luciole::ai
