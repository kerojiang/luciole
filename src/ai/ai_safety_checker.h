#pragma once

#include "ai/ai_types.h"

#include <string>

namespace luciole::ai {

  // Local static risk assessment of a model-generated script. The verdict never trusts the model's own
  // riskLevel: Safe means only read-only whitelisted commands whose paths stay inside `workingDirectory`
  // (may run without confirmation); Risky lists every concrete risk point (the user sees them and must
  // confirm); Blocked (privilege escalation, system/disk destruction) is refused outright.
  ScriptAssessment
  assessAiScript(const AiScriptResult& script, const std::string& workingDirectory, const AiSafetyConfig& safety = {});

} // namespace luciole::ai
