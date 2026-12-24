#pragma once

#include "ai/ai_chat.h"
#include "ai/ai_types.h"

#include <cstddef>
#include <string>
#include <string_view>

namespace luciole::ai {

  // Static system prompt for the chat assistant: role, available file/script actions, safety rules and the
  // strict JSON response schema. No per-request state is embedded here so OpenAI-compatible prefix caches
  // can reuse this long, stable prefix across turns and folders. When `nativeTools` is true the tools are
  // declared through the request's `tools` array instead of the JSON action protocol.
  std::string buildAiSystemPrompt(const AiConfig& config, bool nativeTools = false);

  // Per-request dynamic context (current folder, selected files, local knowledge excerpts and trim notice).
  // Appended to the tail of the request messages so it never invalidates the cached static prefix.
  std::string buildAiRequestContextSuffix(
      const AiRequestContext& context, std::string_view knowledgeExcerpts = {}, std::size_t trimmedCount = 0
  );

  // Dedicated system prompt for the panel's translate button. It deliberately excludes the agent conduct
  // rules and tool protocols so the input is always treated as text to translate, never as a task to run.
  std::string_view buildAiTranslateSystemPrompt();

  // User prompt for the panel's translate button: the raw text to translate only, with no instruction prefix.
  // Language rules and output format live in buildAiTranslateSystemPrompt(); text may be empty when the request
  // carries only image or file attachments.
  std::string buildAiTranslatePrompt(const std::string& text);

} // namespace luciole::ai
