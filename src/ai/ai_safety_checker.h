#pragma once

#include "ai/ai_types.h"

#include <string>

namespace luciole::ai {

  // Static safety review of a generated script against AiConfig. Paths outside the working directory are
  // allowed; `workingDirectory` is kept for callers and no longer restricts path checks.
  // Any entry in `errors` blocks both dry-run and real execution; `warnings` are shown to the user.
  SafetyResult checkAiScript(
      const AiScriptResult& script, const AiConfig& config, const std::string& workingDirectory
  );

} // namespace luciole::ai
