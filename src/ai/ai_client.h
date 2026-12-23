#pragma once

#include "ai/ai_types.h"

#include <atomic>
#include <expected>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace luciole::ai {

  // Cancellation token shared between the UI and the HTTP worker thread.
  struct AiRequestHandle {
    std::atomic<bool> cancelled{false};
    void cancel() noexcept { cancelled.store(true, std::memory_order_relaxed); }
  };

  // OpenAI-compatible /chat/completions client (Ollama, vLLM, LM Studio and hosted APIs).
  // Network I/O never touches the UI thread.
  class AiClient {
  public:
    // The callback runs on the main loop context.
    using Callback = std::function<void(std::expected<std::string, std::string>)>;

    // Sends the system prompt and the full conversation to the model.
    static std::expected<std::string, std::string> chatSync(
        const AiConfig& config, const std::string& systemPrompt, const std::vector<AiMessage>& messages,
        const std::shared_ptr<AiRequestHandle>& cancel = nullptr
    );

    static std::shared_ptr<AiRequestHandle>
    chatAsync(const AiConfig& config, std::string systemPrompt, std::vector<AiMessage> messages, Callback callback);

    // Validates config fields required before any request; returns a localized error or an empty string.
    static std::string validateConfig(const AiConfig& config);
  };

  // Builds the OpenAI-compatible /chat/completions request body for `messages` (exposed for tests).
  // Text-only messages keep a plain string "content"; messages with image attachments use the
  // content-parts array (text + image_url data URLs).
  std::string buildAiChatRequestBody(
      const AiConfig& config, const std::string& systemPrompt, const std::vector<AiMessage>& messages
  );

} // namespace luciole::ai
