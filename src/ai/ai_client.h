#pragma once

#include "ai/ai_types.h"

#include <atomic>
#include <expected>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace luciole::ai {

  // Cancellation token shared between the UI and the HTTP worker thread.
  struct AiRequestHandle {
    std::atomic<bool> cancelled{false};
    void cancel() noexcept { cancelled.store(true, std::memory_order_relaxed); }
  };

  struct AiUsage {
    long promptTokens = 0;
    long completionTokens = 0;
    long totalTokens = 0;
    // Prompt tokens served from the backend's prefix KV cache (billed at a reduced rate).
    long cachedTokens = 0;
    bool valid = false;
  };

  struct AiChatResult {
    std::string content;
    std::vector<AiToolCall> toolCalls;
    AiUsage usage;
  };

  // One web search hit returned by the built-in web_search tool.
  struct AiWebResult {
    std::string title;
    std::string url;
    std::string snippet;
  };

  // Incremental SSE parser for OpenAI-compatible streamed chat completions. Exposed for tests.
  class AiSseParser {
  public:
    // Feeds a chunk of response bytes; returns the content deltas found in complete events.
    std::vector<std::string> feed(std::string_view chunk);
    // Flushes any buffered trailing line at end of stream.
    std::vector<std::string> finish();
    bool done() const { return m_done; }
    const AiUsage& usage() const { return m_usage; }
    const std::vector<AiToolCall>& toolCalls() const { return m_toolCalls; }
    const std::string& error() const { return m_error; }
    std::string fullContent() const { return m_content; }

  private:
    void processLine(std::string_view line, std::vector<std::string>& deltas);
    void processEvent(std::string_view payload, std::vector<std::string>& deltas);

    std::string m_buffer;
    std::string m_content;
    std::string m_error;
    std::vector<AiToolCall> m_toolCalls;
    AiUsage m_usage;
    bool m_done = false;
  };

  // Callback types shared by the async API and the streaming worker.
  // The callbacks run on the main loop context.
  using Callback = std::function<void(std::expected<std::string, std::string>)>;
  using ResultCallback = std::function<void(std::expected<AiChatResult, std::string>)>;
  using DeltaCallback = std::function<void(std::string_view)>;
  using ModelsCallback = std::function<void(std::expected<std::vector<std::string>, std::string>)>;
  using WebSearchCallback = std::function<void(std::expected<std::vector<AiWebResult>, std::string>)>;

  // OpenAI-compatible /chat/completions client (Ollama, vLLM, LM Studio and hosted APIs).
  // Network I/O never touches the UI thread. Transient network and HTTP 429/5xx failures are retried
  // with exponential backoff; requests have no automatic timeout and only stop when cancelled.
  class AiClient {
  public:
    // Sends the system prompt and the full conversation to the model.
    static std::expected<std::string, std::string> chatSync(
        const AiConfig& config, const std::string& systemPrompt, const std::vector<AiMessage>& messages,
        const std::shared_ptr<AiRequestHandle>& cancel = nullptr
    );

    static std::shared_ptr<AiRequestHandle>
    chatAsync(const AiConfig& config, std::string systemPrompt, std::vector<AiMessage> messages, Callback callback);

    // Streams the reply (SSE, stream=true). `onDelta` receives incremental text on the main loop;
    // `onDone` receives the assembled result. Falls back to a plain JSON body when the backend ignores
    // streaming. A partial reply is never retried after deltas were already delivered.
    static std::shared_ptr<AiRequestHandle> chatStreamAsync(
        const AiConfig& config, std::string systemPrompt, std::vector<AiMessage> messages, DeltaCallback onDelta,
        ResultCallback onDone
    );

    // Non-streaming request with native OpenAI tools/function calling enabled in the request body.
    static std::shared_ptr<AiRequestHandle> chatToolsAsync(
        const AiConfig& config, std::string systemPrompt, std::vector<AiMessage> messages, ResultCallback onDone
    );

    // GET {base}/models: lists the model ids offered by the backend (for the settings connection test).
    static std::expected<std::vector<std::string>, std::string>
    listModelsSync(const AiConfig& config, const std::shared_ptr<AiRequestHandle>& cancel = nullptr);
    static std::shared_ptr<AiRequestHandle> listModelsAsync(const AiConfig& config, ModelsCallback callback);

    // Built-in web search (no API key). `provider` is "auto" (Bing then DuckDuckGo Lite),
    // "bing", "duckduckgo" or "off". Network I/O runs on a worker thread.
    static std::expected<std::vector<AiWebResult>, std::string> webSearchSync(
        const std::string& query, const std::string& provider = "auto",
        const std::shared_ptr<AiRequestHandle>& cancel = nullptr
    );
    static std::shared_ptr<AiRequestHandle>
    webSearchAsync(const std::string& query, WebSearchCallback callback, std::string provider = "auto");

    // Validates config fields required before any request; returns a localized error or an empty string.
    static std::string validateConfig(const AiConfig& config);
  };

  // Builds the OpenAI-compatible /chat/completions request body for `messages` (exposed for tests).
  // Text-only messages keep a plain string "content"; messages with image attachments use the
  // content-parts array (text + image_url data URLs). Native tool mode adds the tools schema and
  // serializes assistant tool_calls / tool result messages.
  std::string buildAiChatRequestBody(
      const AiConfig& config, const std::string& systemPrompt, const std::vector<AiMessage>& messages,
      bool stream = false, bool nativeTools = false
  );

  // Extracts the assistant message (content, tool calls, usage) from a non-streaming response body.
  std::expected<AiChatResult, std::string> parseAiChatResponse(const std::string& body);

  // Parses a GET /models response body into model ids (exposed for tests).
  std::expected<std::vector<std::string>, std::string> parseAiModelsResponse(const std::string& body);

  // Extracts title, URL and snippet from DuckDuckGo Lite HTML (exposed for tests).
  std::vector<AiWebResult> parseDuckDuckGoLiteHtml(std::string_view html);
  // Extracts title, URL and snippet from Bing HTML results (exposed for tests).
  std::vector<AiWebResult> parseBingHtml(std::string_view html);

} // namespace luciole::ai
