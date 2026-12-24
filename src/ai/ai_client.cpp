#include "ai/ai_client.h"

#include "i18n/i18n.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <curl/curl.h>
#include <glib.h>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <regex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>

namespace luciole::ai {
  namespace {
    using Json = nlohmann::json;
    constexpr std::size_t kMaxResponseBytes = 8 * 1024 * 1024;
    constexpr int kMaxRetries = 3;
    constexpr int kRetryBaseDelayMs = 300;

    std::string trim(std::string_view text) {
      while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
        text.remove_prefix(1);
      }
      while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) {
        text.remove_suffix(1);
      }
      return std::string(text);
    }

    std::string lowerAscii(std::string_view text) {
      std::string out(text);
      std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
      return out;
    }

    std::string baseEndpoint(const AiConfig& config) {
      std::string base = trim(config.baseUrl);
      while (!base.empty() && base.back() == '/') {
        base.pop_back();
      }
      constexpr std::string_view suffix = "/chat/completions";
      if (base.ends_with(suffix)) {
        base.erase(base.size() - suffix.size());
      }
      return base;
    }

    std::string endpoint(const AiConfig& config) { return baseEndpoint(config) + "/chat/completions"; }

    std::string modelsEndpoint(const AiConfig& config) { return baseEndpoint(config) + "/models"; }

    bool isLocalEndpoint(const std::string& url) {
      try {
        return std::regex_search(
            url,
            std::regex(
                R"(^https?://(localhost|127\.0\.0\.1|\[::1\])(:|\/|$))", std::regex::ECMAScript | std::regex::icase
            )
        );
      } catch (const std::regex_error&) {
        return false;
      }
    }

    void ensureCurl() {
      static std::once_flag curlOnce;
      std::call_once(curlOnce, [] {
        const CURLcode init = curl_global_init(CURL_GLOBAL_DEFAULT);
        (void)init;
      });
    }

    gboolean runPosted(gpointer data) {
      auto* task = static_cast<std::function<void()>*>(data);
      (*task)();
      return G_SOURCE_REMOVE;
    }

    void postToMain(std::function<void()> task) {
      auto* heap = new std::function<void()>(std::move(task));
      g_main_context_invoke_full(g_main_context_default(), G_PRIORITY_DEFAULT, &runPosted, heap, [](gpointer data) {
        delete static_cast<std::function<void()>*>(data);
      });
    }

    struct HeaderList {
      curl_slist* list = nullptr;
      ~HeaderList() {
        if (list != nullptr) {
          curl_slist_free_all(list);
        }
      }
      void add(const std::string& value) { list = curl_slist_append(list, value.c_str()); }
    };

    void addAuthHeaders(HeaderList& headers, const AiConfig& config) {
      headers.add("Content-Type: application/json"); // check-i18n:ignore-line
      headers.add("Expect:");                        // check-i18n:ignore-line
      const std::string apiKey = trim(config.apiKey);
      if (!apiKey.empty()) {
        headers.add("Authorization: Bearer " + apiKey);
      }
      // Extra headers from the active profile; reserved transport/auth headers stay under Luciole's control.
      std::size_t count = 0;
      std::istringstream lines(config.headers);
      std::string line;
      while (std::getline(lines, line) && count < 20) {
        const std::size_t colon = line.find(':');
        if (colon == std::string::npos || colon == 0) {
          continue;
        }
        const std::string name = trim(line.substr(0, colon));
        const std::string value = trim(line.substr(colon + 1));
        if (name.empty() || value.empty()) {
          continue;
        }
        bool valid = true;
        for (const unsigned char c : name) {
          if (std::isspace(c) || c < 0x21 || c > 0x7e) {
            valid = false;
            break;
          }
        }
        if (!valid) {
          continue;
        }
        const std::string lowerName = lowerAscii(name);
        if (lowerName == "authorization"
            || lowerName == "content-type"
            || lowerName == "content-length"
            || lowerName == "host"
            || lowerName == "connection"
            || lowerName == "expect") {
          continue;
        }
        std::string headerLine = name;
        headerLine += ": ";
        headerLine += value;
        headers.add(headerLine);
        ++count;
      }
    }

    bool sleepCancellable(const std::shared_ptr<AiRequestHandle>& cancel, int totalMs) {
      constexpr int kSliceMs = 50;
      for (int slept = 0; slept < totalMs; slept += kSliceMs) {
        if (cancel && cancel->cancelled.load(std::memory_order_relaxed)) {
          return false;
        }
        g_usleep(kSliceMs * 1000);
      }
      return !(cancel && cancel->cancelled.load(std::memory_order_relaxed));
    }

    int retryDelayMs(int attempt) { return kRetryBaseDelayMs * (1 << attempt); }

    bool retryableCurlCode(CURLcode code) {
      return code == CURLE_COULDNT_CONNECT
          || code == CURLE_COULDNT_RESOLVE_HOST
          || code == CURLE_OPERATION_TIMEDOUT
          || code == CURLE_RECV_ERROR
          || code == CURLE_SEND_ERROR
          || code == CURLE_GOT_NOTHING
          || code == CURLE_PARTIAL_FILE;
    }

    bool retryableHttpStatus(long status) {
      return status == 429 || status == 500 || status == 502 || status == 503 || status == 504;
    }

    struct HttpResponse {
      std::string body;
      bool overflow = false;
      const std::shared_ptr<AiRequestHandle>& cancel;
    };

    std::size_t writeBody(char* bytes, std::size_t size, std::size_t count, void* data) noexcept {
      auto& response = *static_cast<HttpResponse*>(data);
      if (response.cancel && response.cancel->cancelled.load(std::memory_order_relaxed)) {
        return 0;
      }
      if (size != 0 && count > kMaxResponseBytes / size) {
        response.overflow = true;
        return 0;
      }
      const std::size_t length = size * count;
      if (length > kMaxResponseBytes - response.body.size()) {
        response.overflow = true;
        return 0;
      }
      try {
        response.body.append(bytes, length);
      } catch (...) {
        return 0;
      }
      return length;
    }

    int progressCancel(void* data, curl_off_t, curl_off_t, curl_off_t, curl_off_t) noexcept {
      const auto* cancel = static_cast<const std::shared_ptr<AiRequestHandle>*>(data);
      return cancel != nullptr && *cancel && (*cancel)->cancelled.load(std::memory_order_relaxed) ? 1 : 0;
    }

    std::string responseErrorDetail(const std::string& body) {
      const Json parsed = Json::parse(body, nullptr, false);
      if (!parsed.is_discarded() && parsed.is_object()) {
        if (const auto error = parsed.find("error"); error != parsed.end()) {
          if (error->is_string()) {
            return error->get<std::string>();
          }
          if (error->is_object()) {
            if (const auto message = error->find("message"); message != error->end() && message->is_string()) {
              return message->get<std::string>();
            }
          }
        }
      }
      std::string snippet = trim(body);
      if (snippet.size() > 300) {
        snippet.resize(300);
        snippet += "...";
      }
      return snippet;
    }

    std::string buildWireText(const AiMessage& message) {
      std::string text = message.content;
      for (const auto& attachment : message.attachments) {
        if (attachment.kind != AiAttachmentKind::Text) {
          continue;
        }
        if (!text.empty()) {
          text += "\n\n";
        }
        text += "[附件: ";
        text += attachment.name;
        text += "]\n";
        text += attachment.data;
      }
      return text;
    }

    Json messageToWire(const AiMessage& message) {
      if (message.role == "tool") {
        return Json{{"role", "tool"}, {"content", message.content}, {"tool_call_id", message.toolCallId}};
      }
      const std::string text = buildWireText(message);
      if (!message.toolCalls.empty()) {
        Json calls = Json::array();
        for (const auto& call : message.toolCalls) {
          calls.push_back(
              Json{
                  {"id", call.id},
                  {"type", "function"},
                  {"function", {{"name", call.name}, {"arguments", call.arguments}}},
              }
          );
        }
        return Json{{"role", message.role}, {"content", text}, {"tool_calls", std::move(calls)}};
      }
      const bool hasImages = std::ranges::any_of(message.attachments, [](const AiAttachment& attachment) {
        return attachment.kind == AiAttachmentKind::Image;
      });
      if (!hasImages) {
        return Json{{"role", message.role}, {"content", text}};
      }
      Json parts = Json::array();
      if (!text.empty()) {
        parts.push_back({{"type", "text"}, {"text", text}});
      }
      for (const auto& attachment : message.attachments) {
        if (attachment.kind != AiAttachmentKind::Image) {
          continue;
        }
        parts.push_back(
            {{"type", "image_url"},
             {"image_url", {{"url", "data:" + attachment.mimeType + ";base64," + attachment.data}}}}
        );
      }
      return Json{{"role", message.role}, {"content", std::move(parts)}};
    }

    Json toolFunction(
        const std::string& name, const std::string& description, Json properties, std::vector<std::string> required
    ) {
      Json parameters{
          {"type", "object"},
          {"properties", std::move(properties)},
          {"required", std::move(required)},
      };
      return Json{
          {"type", "function"},
          {"function", {{"name", name}, {"description", description}, {"parameters", std::move(parameters)}}},
      };
    }

    Json aiToolsSchema() {
      const auto stringProperty = [](const std::string& description) {
        return Json{{"type", "string"}, {"description", description}};
      };
      Json tools = Json::array();
      tools.push_back(toolFunction(
          "read_file", "Read a UTF-8 text file inside the working directory.",
          Json{
              {"path", stringProperty("File path relative to the working directory")},
              {"offset", Json{{"type", "integer"}, {"description", "First line, 1-based (optional)"}}},
              {"limit", Json{{"type", "integer"}, {"description", "Number of lines (optional)"}}}
          },
          {"path"}
      ));
      tools.push_back(toolFunction(
          "read_image", "Read a PNG/JPEG/WebP/GIF image as a vision attachment.",
          Json{{"path", stringProperty("Image path")}}, {"path"}
      ));
      tools.push_back(toolFunction(
          "write_file", "Create a new text file (never overwrites).",
          Json{{"path", stringProperty("New file path")}, {"content", stringProperty("Complete file content")}},
          {"path", "content"}
      ));
      tools.push_back(toolFunction(
          "edit_file", "Replace the content of an existing text file (undoable with Ctrl+Z).",
          Json{{"path", stringProperty("Existing file path")}, {"content", stringProperty("Complete new content")}},
          {"path", "content"}
      ));
      tools.push_back(toolFunction(
          "list_directory", "List entries of a directory inside the working directory, with offset/limit pagination.",
          Json{
              {"path", stringProperty("Directory path")},
              {"offset", Json{{"type", "integer"}, {"description", "0-based entry index to start from (optional)"}}},
              {"limit", Json{{"type", "integer"}, {"description", "Maximum entries, 1-200 (default 200)"}}}
          },
          {"path"}
      ));
      tools.push_back(toolFunction(
          "delete_file", "Move a file or folder to the trash (requires user confirmation).",
          Json{{"path", stringProperty("Path to delete")}}, {"path"}
      ));
      tools.push_back(toolFunction(
          "move", "Move a file or folder into a destination directory.",
          Json{
              {"path", stringProperty("Source path")}, {"destination", stringProperty("Existing destination directory")}
          },
          {"path", "destination"}
      ));
      tools.push_back(toolFunction(
          "copy", "Copy a file or folder into a destination directory.",
          Json{
              {"path", stringProperty("Source path")}, {"destination", stringProperty("Existing destination directory")}
          },
          {"path", "destination"}
      ));
      tools.push_back(toolFunction(
          "rename", "Rename a file or folder in place.",
          Json{{"path", stringProperty("Source path")}, {"name", stringProperty("New name (no slash)")}},
          {"path", "name"}
      ));
      tools.push_back(toolFunction(
          "mkdir", "Create a new directory.", Json{{"path", stringProperty("Directory path to create")}}, {"path"}
      ));
      tools.push_back(toolFunction(
          "search_files", "Search files by name glob (find) and/or content regex/substring (grep).",
          Json{
              {"path", stringProperty("Directory to search (default .)")},
              {"pattern", stringProperty("Filename glob such as *.cpp")},
              {"query", stringProperty("Case-insensitive content substring, or ECMAScript regex when regex=true")},
              {"regex", Json{{"type", "boolean"}, {"description", "Interpret query as a regular expression"}}},
              {"limit", Json{{"type", "integer"}, {"description", "Maximum results (default 50)"}}}
          },
          {}
      ));
      tools.push_back(toolFunction(
          "web_search", "Search the web (no API key) and return titled links with snippets.",
          Json{{"query", stringProperty("Search query")}}, {"query"}
      ));
      tools.push_back(toolFunction(
          "run_script", "Run a bash or python script in the working directory after local risk assessment.",
          Json{
              {"language", Json{{"type", "string"}, {"enum", Json::array({"bash", "python"})}}},
              {"script", stringProperty("Script source")},
              {"explanation", stringProperty("What the script does")},
              {"risk", stringProperty("low, medium or high")}
          },
          {"language", "script"}
      ));
      return tools;
    }

    AiUsage parseUsage(const Json& object) {
      AiUsage usage;
      const auto readLong = [](const Json& node, const char* key, long& target) {
        const auto found = node.find(key);
        if (found != node.end() && found->is_number_integer()) {
          target = found->get<long>();
          return true;
        }
        return false;
      };
      // OpenAI-compatible backends report prefix-cache hits under different keys.
      const auto readCached = [&](const Json& node) {
        for (const char* key : {"cached_tokens", "prompt_cache_hit_tokens", "cache_read_input_tokens"}) {
          if (readLong(node, key, usage.cachedTokens)) {
            return true;
          }
        }
        for (const char* parent : {"prompt_tokens_details", "input_tokens_details"}) {
          const auto details = node.find(parent);
          if (details != node.end()
              && details->is_object()
              && readLong(*details, "cached_tokens", usage.cachedTokens)) {
            return true;
          }
        }
        return false;
      };
      if (const auto found = object.find("usage"); found != object.end() && found->is_object()) {
        const bool hasPrompt = readLong(*found, "prompt_tokens", usage.promptTokens);
        const bool hasCompletion = readLong(*found, "completion_tokens", usage.completionTokens);
        const bool hasTotal = readLong(*found, "total_tokens", usage.totalTokens);
        const bool hasCached = readCached(*found);
        usage.valid = hasPrompt || hasCompletion || hasTotal || hasCached;
        if (usage.totalTokens == 0 && (usage.promptTokens != 0 || usage.completionTokens != 0)) {
          usage.totalTokens = usage.promptTokens + usage.completionTokens;
        }
      } else {
        const bool hasPrompt = readLong(object, "prompt_eval_count", usage.promptTokens);
        const bool hasCompletion = readLong(object, "eval_count", usage.completionTokens);
        const bool hasCached = readCached(object);
        if (hasPrompt || hasCompletion || hasCached) {
          usage.totalTokens = usage.promptTokens + usage.completionTokens;
          usage.valid = true;
        }
      }
      return usage;
    }

    std::string extractTextContent(const Json& content) {
      if (content.is_string()) {
        return content.get<std::string>();
      }
      if (content.is_array()) {
        std::string text;
        for (const auto& part : content) {
          if (part.is_object()) {
            if (const auto value = part.find("text"); value != part.end() && value->is_string()) {
              text += value->get<std::string>();
            }
          } else if (part.is_string()) {
            text += part.get<std::string>();
          }
        }
        return text;
      }
      return {};
    }

    std::vector<AiToolCall> parseToolCalls(const Json& calls, std::size_t offset) {
      std::vector<AiToolCall> result;
      if (!calls.is_array()) {
        return result;
      }
      for (const auto& item : calls) {
        if (!item.is_object()) {
          continue;
        }
        AiToolCall call;
        if (const auto id = item.find("id"); id != item.end() && id->is_string()) {
          call.id = id->get<std::string>();
        }
        if (call.id.empty()) {
          call.id = "call_" + std::to_string(offset + result.size());
        }
        const auto function = item.find("function");
        if (function != item.end() && function->is_object()) {
          if (const auto name = function->find("name"); name != function->end() && name->is_string()) {
            call.name = name->get<std::string>();
          }
          if (const auto arguments = function->find("arguments"); arguments != function->end()) {
            if (arguments->is_string()) {
              call.arguments = arguments->get<std::string>();
            } else if (arguments->is_object()) {
              call.arguments = arguments->dump(-1, ' ', false, Json::error_handler_t::replace);
            }
          }
        }
        result.push_back(std::move(call));
      }
      return result;
    }

    struct RawResponse {
      std::expected<std::string, std::string> body;
      bool retryable = false;
    };

    RawResponse postOnce(
        const AiConfig& config, const std::string& url, const std::string& body,
        const std::shared_ptr<AiRequestHandle>& cancel
    ) {
      if (cancel && cancel->cancelled.load(std::memory_order_relaxed)) {
        return {.body = std::unexpected(i18n::tr("ai.error.cancelled")), .retryable = false};
      }
      ensureCurl();
      HeaderList headers;
      addAuthHeaders(headers, config);
      const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> easy(curl_easy_init(), curl_easy_cleanup);
      if (!easy || headers.list == nullptr) {
        return {
            .body = std::unexpected(i18n::tr("ai.error.network", "detail", "libcurl initialization failed")),
            .retryable = false
        };
      }
      HttpResponse response{.body = {}, .overflow = false, .cancel = cancel};
      const auto setOption = [&]<typename T>(CURLoption option, T value) {
        return curl_easy_setopt(easy.get(), option, value) == CURLE_OK;
      };
      if (!setOption(CURLOPT_URL, url.c_str())
          || !setOption(CURLOPT_POST, 1L)
          || !setOption(CURLOPT_POSTFIELDS, body.data())
          || !setOption(CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()))
          || !setOption(CURLOPT_HTTPHEADER, headers.list)
          || !setOption(CURLOPT_NOSIGNAL, 1L)
          || !setOption(CURLOPT_FOLLOWLOCATION, 0L)
          || !setOption(CURLOPT_PROTOCOLS_STR, "http,https")
          || !setOption(CURLOPT_ACCEPT_ENCODING, "")
          || !setOption(CURLOPT_WRITEFUNCTION, &writeBody)
          || !setOption(CURLOPT_WRITEDATA, &response)
          || !setOption(CURLOPT_XFERINFOFUNCTION, &progressCancel)
          || !setOption(CURLOPT_XFERINFODATA, &cancel)
          || !setOption(CURLOPT_NOPROGRESS, 0L)) {
        return {
            .body = std::unexpected(i18n::tr("ai.error.network", "detail", "could not configure request")),
            .retryable = false
        };
      }
      const CURLcode code = curl_easy_perform(easy.get());
      if (cancel && cancel->cancelled.load(std::memory_order_relaxed)) {
        return {.body = std::unexpected(i18n::tr("ai.error.cancelled")), .retryable = false};
      }
      if (code != CURLE_OK) {
        if (code == CURLE_WRITE_ERROR && response.overflow) {
          return {.body = std::unexpected(i18n::tr("ai.error.response-too-large")), .retryable = false};
        }
        return {
            .body = std::unexpected(i18n::tr("ai.error.network", "detail", curl_easy_strerror(code))),
            .retryable = retryableCurlCode(code)
        };
      }
      long status = 0;
      (void)curl_easy_getinfo(easy.get(), CURLINFO_RESPONSE_CODE, &status);
      if (status < 200 || status >= 300) {
        return {
            .body = std::unexpected(
                i18n::tr("ai.error.http-status", "status", status, "detail", responseErrorDetail(response.body))
            ),
            .retryable = retryableHttpStatus(status)
        };
      }
      return {.body = std::move(response.body), .retryable = false};
    }

    RawResponse
    getOnce(const AiConfig& config, const std::string& url, const std::shared_ptr<AiRequestHandle>& cancel) {
      if (cancel && cancel->cancelled.load(std::memory_order_relaxed)) {
        return {.body = std::unexpected(i18n::tr("ai.error.cancelled")), .retryable = false};
      }
      ensureCurl();
      HeaderList headers;
      addAuthHeaders(headers, config);
      const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> easy(curl_easy_init(), curl_easy_cleanup);
      if (!easy || headers.list == nullptr) {
        return {
            .body = std::unexpected(i18n::tr("ai.error.network", "detail", "libcurl initialization failed")),
            .retryable = false
        };
      }
      HttpResponse response{.body = {}, .overflow = false, .cancel = cancel};
      const auto setOption = [&]<typename T>(CURLoption option, T value) {
        return curl_easy_setopt(easy.get(), option, value) == CURLE_OK;
      };
      if (!setOption(CURLOPT_URL, url.c_str())
          || !setOption(CURLOPT_HTTPGET, 1L)
          || !setOption(CURLOPT_HTTPHEADER, headers.list)
          || !setOption(CURLOPT_NOSIGNAL, 1L)
          || !setOption(CURLOPT_FOLLOWLOCATION, 0L)
          || !setOption(CURLOPT_PROTOCOLS_STR, "http,https")
          || !setOption(CURLOPT_ACCEPT_ENCODING, "")
          || !setOption(CURLOPT_WRITEFUNCTION, &writeBody)
          || !setOption(CURLOPT_WRITEDATA, &response)
          || !setOption(CURLOPT_XFERINFOFUNCTION, &progressCancel)
          || !setOption(CURLOPT_XFERINFODATA, &cancel)
          || !setOption(CURLOPT_NOPROGRESS, 0L)) {
        return {
            .body = std::unexpected(i18n::tr("ai.error.network", "detail", "could not configure request")),
            .retryable = false
        };
      }
      const CURLcode code = curl_easy_perform(easy.get());
      if (cancel && cancel->cancelled.load(std::memory_order_relaxed)) {
        return {.body = std::unexpected(i18n::tr("ai.error.cancelled")), .retryable = false};
      }
      if (code != CURLE_OK) {
        if (code == CURLE_WRITE_ERROR && response.overflow) {
          return {.body = std::unexpected(i18n::tr("ai.error.response-too-large")), .retryable = false};
        }
        return {
            .body = std::unexpected(i18n::tr("ai.error.network", "detail", curl_easy_strerror(code))),
            .retryable = retryableCurlCode(code)
        };
      }
      long status = 0;
      (void)curl_easy_getinfo(easy.get(), CURLINFO_RESPONSE_CODE, &status);
      if (status < 200 || status >= 300) {
        return {
            .body = std::unexpected(
                i18n::tr("ai.error.http-status", "status", status, "detail", responseErrorDetail(response.body))
            ),
            .retryable = retryableHttpStatus(status)
        };
      }
      return {.body = std::move(response.body), .retryable = false};
    }

    template <typename Fn>
    std::expected<std::string, std::string> withRetry(const std::shared_ptr<AiRequestHandle>& cancel, Fn&& attempt) {
      for (int attemptIndex = 0; attemptIndex <= kMaxRetries; ++attemptIndex) {
        auto result = attempt();
        if (result.body) {
          return result.body;
        }
        if (cancel && cancel->cancelled.load(std::memory_order_relaxed)) {
          return result.body;
        }
        if (!result.retryable || attemptIndex == kMaxRetries) {
          return result.body;
        }
        if (!sleepCancellable(cancel, retryDelayMs(attemptIndex))) {
          return std::unexpected(i18n::tr("ai.error.cancelled"));
        }
      }
      return std::unexpected(i18n::tr("ai.error.invalid-response"));
    }

    std::expected<std::string, std::string> postWithRetry(
        const AiConfig& config, const std::string& url, const std::string& body,
        const std::shared_ptr<AiRequestHandle>& cancel
    ) {
      return withRetry(cancel, [&] { return postOnce(config, url, body, cancel); });
    }

    std::expected<std::string, std::string>
    getWithRetry(const AiConfig& config, const std::string& url, const std::shared_ptr<AiRequestHandle>& cancel) {
      return withRetry(cancel, [&] { return getOnce(config, url, cancel); });
    }

    // Batches incremental deltas and delivers them, together with the final result, on the main loop in order.
    class StreamForwarder : public std::enable_shared_from_this<StreamForwarder> {
    public:
      StreamForwarder(DeltaCallback onDelta, ResultCallback onDone)
          : m_onDelta(std::move(onDelta)), m_onDone(std::move(onDone)) {}

      void emit(std::string_view delta) {
        if (delta.empty()) {
          return;
        }
        m_emitted.store(true, std::memory_order_relaxed);
        bool schedule = false;
        {
          const std::scoped_lock lock(m_mutex);
          m_pending.append(delta);
          if (!m_scheduled) {
            m_scheduled = true;
            schedule = true;
          }
        }
        if (schedule) {
          auto self = shared_from_this();
          postToMain([self] { self->drain(); });
        }
      }

      bool emitted() const { return m_emitted.load(std::memory_order_relaxed); }

      void finish(std::expected<AiChatResult, std::string> result) {
        bool schedule = false;
        {
          const std::scoped_lock lock(m_mutex);
          m_finished = true;
          m_result = std::move(result);
          if (!m_scheduled) {
            m_scheduled = true;
            schedule = true;
          }
        }
        if (schedule) {
          auto self = shared_from_this();
          postToMain([self] { self->drain(); });
        }
      }

    private:
      void drain() {
        while (true) {
          std::string text;
          {
            const std::scoped_lock lock(m_mutex);
            text.swap(m_pending);
          }
          if (!text.empty() && m_onDelta) {
            m_onDelta(text);
            continue;
          }
          ResultCallback callback;
          std::expected<AiChatResult, std::string> result = std::unexpected(i18n::tr("ai.error.cancelled"));
          bool finished = false;
          {
            const std::scoped_lock lock(m_mutex);
            if (m_finished) {
              finished = true;
              m_finished = false;
              callback = std::move(m_onDone);
              result = std::move(m_result);
              m_result = std::unexpected(i18n::tr("ai.error.cancelled"));
            } else if (m_pending.empty()) {
              m_scheduled = false;
              return;
            }
          }
          if (finished) {
            if (callback) {
              callback(std::move(result));
            }
            return;
          }
        }
      }

      DeltaCallback m_onDelta;
      ResultCallback m_onDone;
      std::mutex m_mutex;
      std::string m_pending;
      std::expected<AiChatResult, std::string> m_result = std::unexpected(i18n::tr("ai.error.cancelled"));
      std::atomic<bool> m_emitted{false};
      bool m_scheduled = false;
      bool m_finished = false;
    };

    struct StreamSink {
      const std::shared_ptr<AiRequestHandle>& cancel;
      const std::shared_ptr<StreamForwarder>& forwarder;
      std::string raw;
      AiSseParser parser;
      bool modeDecided = false;
      bool sse = false;
      bool overflow = false;
    };

    std::size_t streamWrite(char* bytes, std::size_t size, std::size_t count, void* data) noexcept {
      auto& sink = *static_cast<StreamSink*>(data);
      if (sink.cancel && sink.cancel->cancelled.load(std::memory_order_relaxed)) {
        return 0;
      }
      if (size != 0 && count > kMaxResponseBytes / size) {
        sink.overflow = true;
        return 0;
      }
      const std::size_t length = size * count;
      try {
        std::string_view chunk(bytes, length);
        if (!sink.modeDecided) {
          sink.raw.append(chunk);
          const auto first =
              std::ranges::find_if(sink.raw, [](char c) { return std::isspace(static_cast<unsigned char>(c)) == 0; });
          if (first == sink.raw.end()) {
            return length;
          }
          sink.modeDecided = true;
          sink.sse = *first != '{' && *first != '[';
          if (sink.sse) {
            for (const auto& delta : sink.parser.feed(sink.raw)) {
              sink.forwarder->emit(delta);
            }
            sink.raw.clear();
          }
          return length;
        }
        if (!sink.sse) {
          if (length > kMaxResponseBytes - sink.raw.size()) {
            sink.overflow = true;
            return 0;
          }
          sink.raw.append(chunk);
          return length;
        }
        for (const auto& delta : sink.parser.feed(chunk)) {
          sink.forwarder->emit(delta);
        }
      } catch (...) {
        return 0;
      }
      return length;
    }

    struct StreamAttempt {
      std::expected<AiChatResult, std::string> result;
      bool retryable = false;
    };

    StreamAttempt streamOnce(
        const AiConfig& config, const std::string& url, const std::string& body,
        const std::shared_ptr<AiRequestHandle>& cancel, const std::shared_ptr<StreamForwarder>& forwarder
    ) {
      if (cancel && cancel->cancelled.load(std::memory_order_relaxed)) {
        return {.result = std::unexpected(i18n::tr("ai.error.cancelled")), .retryable = false};
      }
      ensureCurl();
      HeaderList headers;
      addAuthHeaders(headers, config);
      headers.add("Accept: text/event-stream"); // check-i18n:ignore-line
      const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> easy(curl_easy_init(), curl_easy_cleanup);
      if (!easy || headers.list == nullptr) {
        return {
            .result = std::unexpected(i18n::tr("ai.error.network", "detail", "libcurl initialization failed")),
            .retryable = false
        };
      }
      StreamSink sink{
          .cancel = cancel,
          .forwarder = forwarder,
          .raw = {},
          .parser = {},
          .modeDecided = false,
          .sse = false,
          .overflow = false,
      };
      const auto setOption = [&]<typename T>(CURLoption option, T value) {
        return curl_easy_setopt(easy.get(), option, value) == CURLE_OK;
      };
      if (!setOption(CURLOPT_URL, url.c_str())
          || !setOption(CURLOPT_POST, 1L)
          || !setOption(CURLOPT_POSTFIELDS, body.data())
          || !setOption(CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()))
          || !setOption(CURLOPT_HTTPHEADER, headers.list)
          || !setOption(CURLOPT_NOSIGNAL, 1L)
          || !setOption(CURLOPT_FOLLOWLOCATION, 0L)
          || !setOption(CURLOPT_PROTOCOLS_STR, "http,https")
          || !setOption(CURLOPT_ACCEPT_ENCODING, "")
          || !setOption(CURLOPT_WRITEFUNCTION, &streamWrite)
          || !setOption(CURLOPT_WRITEDATA, &sink)
          || !setOption(CURLOPT_XFERINFOFUNCTION, &progressCancel)
          || !setOption(CURLOPT_XFERINFODATA, &cancel)
          || !setOption(CURLOPT_NOPROGRESS, 0L)) {
        return {
            .result = std::unexpected(i18n::tr("ai.error.network", "detail", "could not configure request")),
            .retryable = false
        };
      }
      const CURLcode code = curl_easy_perform(easy.get());
      if (cancel && cancel->cancelled.load(std::memory_order_relaxed)) {
        return {.result = std::unexpected(i18n::tr("ai.error.cancelled")), .retryable = false};
      }
      long status = 0;
      (void)curl_easy_getinfo(easy.get(), CURLINFO_RESPONSE_CODE, &status);
      if (code != CURLE_OK) {
        if (code == CURLE_WRITE_ERROR && sink.overflow) {
          return {.result = std::unexpected(i18n::tr("ai.error.response-too-large")), .retryable = false};
        }
        return {
            .result = std::unexpected(i18n::tr("ai.error.network", "detail", curl_easy_strerror(code))),
            .retryable = !forwarder->emitted() && retryableCurlCode(code)
        };
      }
      if (status < 200 || status >= 300) {
        return {
            .result = std::unexpected(
                i18n::tr("ai.error.http-status", "status", status, "detail", responseErrorDetail(sink.raw))
            ),
            .retryable = !forwarder->emitted() && retryableHttpStatus(status)
        };
      }
      if (!sink.sse) {
        auto parsed = parseAiChatResponse(sink.raw);
        if (parsed && !parsed->content.empty()) {
          forwarder->emit(parsed->content);
        }
        return {.result = std::move(parsed), .retryable = false};
      }
      for (const auto& delta : sink.parser.finish()) {
        forwarder->emit(delta);
      }
      if (!sink.parser.error().empty()) {
        return {.result = std::unexpected(sink.parser.error()), .retryable = false};
      }
      AiChatResult result;
      result.content = sink.parser.fullContent();
      result.toolCalls = sink.parser.toolCalls();
      result.usage = sink.parser.usage();
      if (result.content.empty() && result.toolCalls.empty() && !sink.parser.done()) {
        return {.result = std::unexpected(i18n::tr("ai.error.invalid-response")), .retryable = false};
      }
      return {.result = std::move(result), .retryable = false};
    }

    std::expected<AiChatResult, std::string> streamWithRetry(
        const AiConfig& config, const std::string& url, const std::string& body,
        const std::shared_ptr<AiRequestHandle>& cancel, const std::shared_ptr<StreamForwarder>& forwarder
    ) {
      for (int attempt = 0; attempt <= kMaxRetries; ++attempt) {
        auto result = streamOnce(config, url, body, cancel, forwarder);
        if (result.result) {
          return result.result;
        }
        if (cancel && cancel->cancelled.load(std::memory_order_relaxed)) {
          return result.result;
        }
        if (!result.retryable || attempt == kMaxRetries) {
          return result.result;
        }
        if (!sleepCancellable(cancel, retryDelayMs(attempt))) {
          return std::unexpected(i18n::tr("ai.error.cancelled"));
        }
      }
      return std::unexpected(i18n::tr("ai.error.invalid-response"));
    }

    std::expected<std::string, std::string> requestSync(
        const AiConfig& config, const std::string& systemPrompt, const std::vector<AiMessage>& messages,
        const std::shared_ptr<AiRequestHandle>& cancel
    ) {
      if (const auto error = AiClient::validateConfig(config); !error.empty()) {
        return std::unexpected(error);
      }
      const std::string body = buildAiChatRequestBody(config, systemPrompt, messages, false, false);
      const auto raw = postWithRetry(config, endpoint(config), body, cancel);
      if (!raw) {
        return std::unexpected(raw.error());
      }
      auto parsed = parseAiChatResponse(*raw);
      if (!parsed) {
        return std::unexpected(parsed.error());
      }
      return parsed->content;
    }

    std::expected<AiChatResult, std::string> toolsRequestSync(
        const AiConfig& config, const std::string& systemPrompt, const std::vector<AiMessage>& messages,
        const std::shared_ptr<AiRequestHandle>& cancel
    ) {
      if (const auto error = AiClient::validateConfig(config); !error.empty()) {
        return std::unexpected(error);
      }
      const std::string body = buildAiChatRequestBody(config, systemPrompt, messages, false, true);
      const auto raw = postWithRetry(config, endpoint(config), body, cancel);
      if (!raw) {
        return std::unexpected(raw.error());
      }
      return parseAiChatResponse(*raw);
    }

    std::expected<std::vector<std::string>, std::string>
    modelsSync(const AiConfig& config, const std::shared_ptr<AiRequestHandle>& cancel) {
      if (trim(config.baseUrl).empty()) {
        return std::unexpected(i18n::tr("ai.error.base-url-empty"));
      }
      const auto raw = getWithRetry(config, modelsEndpoint(config), cancel);
      if (!raw) {
        return std::unexpected(raw.error());
      }
      return parseAiModelsResponse(*raw);
    }

    std::string urlEncode(std::string_view text) {
      std::string out;
      constexpr char hex[] = "0123456789ABCDEF";
      for (const unsigned char c : text) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
          out.push_back(static_cast<char>(c));
        } else if (c == ' ') {
          out.push_back('+');
        } else {
          out.push_back('%');
          out.push_back(hex[c >> 4]);
          out.push_back(hex[c & 0x0F]);
        }
      }
      return out;
    }

    int hexDigit(char c) {
      if (c >= '0' && c <= '9') {
        return c - '0';
      }
      if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
      }
      if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
      }
      return -1;
    }

    std::string urlDecode(std::string_view text) {
      std::string out;
      for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '+'
            || (text[i] == '%' && i + 2 < text.size() && hexDigit(text[i + 1]) >= 0 && hexDigit(text[i + 2]) >= 0)) {
          if (text[i] == '+') {
            out.push_back(' ');
          } else {
            out.push_back(static_cast<char>((hexDigit(text[i + 1]) << 4) | hexDigit(text[i + 2])));
            i += 2;
          }
          continue;
        }
        out.push_back(text[i]);
      }
      return out;
    }

    void appendUtf8(std::string& out, unsigned long code) {
      if (code == 0 || code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF)) {
        return;
      }
      if (code < 0x80) {
        out.push_back(static_cast<char>(code));
      } else if (code < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (code >> 6)));
        out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
      } else if (code < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (code >> 12)));
        out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
      } else {
        out.push_back(static_cast<char>(0xF0 | (code >> 18)));
        out.push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
      }
    }

    std::string cleanHtmlText(std::string_view input) {
      std::string out;
      bool insideTag = false;
      for (std::size_t i = 0; i < input.size(); ++i) {
        if (input[i] == '<') {
          insideTag = true;
          continue;
        }
        if (input[i] == '>') {
          insideTag = false;
          out.push_back(' ');
          continue;
        }
        if (insideTag) {
          continue;
        }
        if (input[i] == '&') {
          const std::size_t semicolon = input.find(';', i + 1);
          if (semicolon != std::string_view::npos && semicolon - i <= 12) {
            const std::string entity(input.substr(i + 1, semicolon - i - 1));
            if (entity == "amp") {
              out.push_back('&');
            } else if (entity == "lt") {
              out.push_back('<');
            } else if (entity == "gt") {
              out.push_back('>');
            } else if (entity == "quot") {
              out.push_back('"');
            } else if (entity == "#39" || entity == "apos") {
              out.push_back('\'');
            } else if (entity == "nbsp" || entity == "ensp" || entity == "emsp" || entity == "thinsp") {
              out.push_back(' ');
            } else if (entity == "middot" || entity == "centerdot") {
              appendUtf8(out, 0x00B7);
            } else if (entity == "hellip") {
              appendUtf8(out, 0x2026);
            } else if (entity == "mdash") {
              appendUtf8(out, 0x2014);
            } else if (entity == "ndash") {
              appendUtf8(out, 0x2013);
            } else if (entity == "lsquo" || entity == "rsquo") {
              out.push_back('\'');
            } else if (entity == "ldquo" || entity == "rdquo") {
              out.push_back('"');
            } else if (entity == "copy") {
              appendUtf8(out, 0x00A9);
            } else if (entity == "reg") {
              appendUtf8(out, 0x00AE);
            } else if (entity == "times") {
              appendUtf8(out, 0x00D7);
            } else if (entity.starts_with('#')) {
              const std::string_view digits(entity);
              const bool hex = digits.size() > 1 && (digits[1] == 'x' || digits[1] == 'X');
              const long code = std::strtol(std::string(digits.substr(hex ? 2 : 1)).c_str(), nullptr, hex ? 16 : 10);
              if (code > 0) {
                appendUtf8(out, static_cast<unsigned long>(code));
              }
            } else {
              out.push_back('&');
            }
            i = semicolon;
            continue;
          }
        }
        out.push_back(input[i]);
      }
      std::string normalized;
      bool lastSpace = true;
      for (const char c : out) {
        if (c == ' ' || c == '\n' || c == '\r' || c == '\t') {
          if (!lastSpace && !normalized.empty()) {
            normalized.push_back(' ');
            lastSpace = true;
          }
          continue;
        }
        normalized.push_back(c);
        lastSpace = false;
      }
      while (!normalized.empty() && normalized.back() == ' ') {
        normalized.pop_back();
      }
      return normalized;
    }

    std::optional<std::string> attributeValue(std::string_view tag, std::string_view name) {
      const std::size_t pos = tag.find(name);
      if (pos == std::string_view::npos) {
        return std::nullopt;
      }
      std::size_t valueStart = pos + name.size();
      while (valueStart < tag.size() && (tag[valueStart] == ' ' || tag[valueStart] == '\t')) {
        ++valueStart;
      }
      if (valueStart >= tag.size() || tag[valueStart] != '=') {
        return std::nullopt;
      }
      ++valueStart;
      while (valueStart < tag.size() && (tag[valueStart] == ' ' || tag[valueStart] == '\t')) {
        ++valueStart;
      }
      if (valueStart >= tag.size() || (tag[valueStart] != '"' && tag[valueStart] != '\'')) {
        return std::nullopt;
      }
      const char quote = tag[valueStart++];
      const std::size_t end = tag.find(quote, valueStart);
      if (end == std::string_view::npos) {
        return std::nullopt;
      }
      return std::string(tag.substr(valueStart, end - valueStart));
    }

    std::string resolveResultUrl(std::string_view href) {
      std::string url(trim(href));
      if (const std::size_t pos = url.find("uddg="); pos != std::string::npos) {
        std::size_t end = pos + 5;
        while (end < url.size() && url[end] != '&' && url[end] != '#' && url[end] != '"') {
          ++end;
        }
        url = urlDecode(std::string_view(url).substr(pos + 5, end - (pos + 5)));
      } else if (url.starts_with("//")) {
        url.insert(0, "https:");
      }
      return url.starts_with("http://") || url.starts_with("https://") ? url : std::string();
    }

    struct WebSearchSource {
      std::string url;
      std::vector<AiWebResult> (*parse)(std::string_view);
    };

    std::expected<std::string, std::string>
    fetchSearchHtml(const std::string& url, const std::shared_ptr<AiRequestHandle>& cancel) {
      ensureCurl();
      HeaderList headers;
      headers.add("User-Agent: Luciole/1.0"); // check-i18n:ignore-line
      headers.add("Accept: text/html");       // check-i18n:ignore-line
      const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> easy(curl_easy_init(), curl_easy_cleanup);
      if (!easy || headers.list == nullptr) {
        return std::unexpected(i18n::tr("ai.error.network", "detail", "libcurl initialization failed"));
      }
      HttpResponse response{.body = {}, .overflow = false, .cancel = cancel};
      const auto setOption = [&]<typename T>(CURLoption option, T value) {
        return curl_easy_setopt(easy.get(), option, value) == CURLE_OK;
      };
      if (!setOption(CURLOPT_URL, url.c_str())
          || !setOption(CURLOPT_HTTPGET, 1L)
          || !setOption(CURLOPT_HTTPHEADER, headers.list)
          || !setOption(CURLOPT_NOSIGNAL, 1L)
          || !setOption(CURLOPT_FOLLOWLOCATION, 1L)
          || !setOption(CURLOPT_PROTOCOLS_STR, "https")
          || !setOption(CURLOPT_ACCEPT_ENCODING, "")
          || !setOption(CURLOPT_TIMEOUT_MS, 8000L)
          || !setOption(CURLOPT_WRITEFUNCTION, &writeBody)
          || !setOption(CURLOPT_WRITEDATA, &response)
          || !setOption(CURLOPT_XFERINFOFUNCTION, &progressCancel)
          || !setOption(CURLOPT_XFERINFODATA, &cancel)
          || !setOption(CURLOPT_NOPROGRESS, 0L)) {
        return std::unexpected(i18n::tr("ai.error.network", "detail", "could not configure request"));
      }
      const CURLcode code = curl_easy_perform(easy.get());
      if (cancel && cancel->cancelled.load(std::memory_order_relaxed)) {
        return std::unexpected(i18n::tr("ai.error.cancelled"));
      }
      if (code != CURLE_OK) {
        return std::unexpected(i18n::tr("ai.error.network", "detail", curl_easy_strerror(code)));
      }
      long status = 0;
      curl_easy_getinfo(easy.get(), CURLINFO_RESPONSE_CODE, &status);
      if (status >= 400) {
        return std::unexpected(i18n::tr("ai.error.network", "detail", "HTTP " + std::to_string(status)));
      }
      return response.body;
    }

    std::vector<WebSearchSource> webSearchSources(const std::string& provider, const std::string& encodedQuery) {
      const WebSearchSource bing{
          .url = "https://cn.bing.com/search?q=" + encodedQuery,
          .parse = &parseBingHtml,
      };
      const WebSearchSource duckduckgo{
          .url = "https://lite.duckduckgo.com/lite/?q=" + encodedQuery,
          .parse = &parseDuckDuckGoLiteHtml,
      };
      if (provider == "bing") {
        return {bing};
      }
      if (provider == "duckduckgo") {
        return {duckduckgo};
      }
      return {bing, duckduckgo};
    }

    std::expected<std::vector<AiWebResult>, std::string> webSearchSync(
        const std::string& query, const std::string& provider, const std::shared_ptr<AiRequestHandle>& cancel
    ) {
      const std::string trimmedQuery = trim(query);
      if (trimmedQuery.empty()) {
        return std::unexpected(i18n::tr("ai.chat.web-search-empty"));
      }
      if (provider == "off") {
        return std::unexpected(i18n::tr("ai.chat.web-search-off"));
      }
      if (cancel && cancel->cancelled.load(std::memory_order_relaxed)) {
        return std::unexpected(i18n::tr("ai.error.cancelled"));
      }
      std::string lastError;
      for (const auto& source : webSearchSources(provider, urlEncode(trimmedQuery))) {
        if (cancel && cancel->cancelled.load(std::memory_order_relaxed)) {
          return std::unexpected(i18n::tr("ai.error.cancelled"));
        }
        auto html = fetchSearchHtml(source.url, cancel);
        if (!html) {
          lastError = std::move(html.error());
          continue;
        }
        auto results = source.parse(*html);
        if (!results.empty()) {
          return results;
        }
      }
      if (!lastError.empty()) {
        return std::unexpected(lastError);
      }
      return std::vector<AiWebResult>{};
    }

    struct WebSearchCallbackData {
      WebSearchCallback callback;
      std::expected<std::vector<AiWebResult>, std::string> result;
    };
  } // namespace

  std::vector<AiWebResult> parseDuckDuckGoLiteHtml(std::string_view html) {
    std::vector<AiWebResult> results;
    constexpr std::size_t kMaxResults = 8;
    std::size_t cursor = 0;
    while (results.size() < kMaxResults) {
      const std::size_t open = html.find("<a ", cursor);
      if (open == std::string_view::npos) {
        break;
      }
      const std::size_t tagEnd = html.find('>', open);
      if (tagEnd == std::string_view::npos) {
        break;
      }
      cursor = tagEnd + 1;
      const std::string_view tag = html.substr(open, tagEnd - open);
      if (!tag.contains("result-link")) {
        continue;
      }
      const auto href = attributeValue(tag, "href");
      const std::size_t close = html.find("</a>", cursor);
      if (!href || close == std::string_view::npos) {
        continue;
      }
      const std::string url = resolveResultUrl(*href);
      const std::string title = cleanHtmlText(html.substr(cursor, close - cursor));
      cursor = close + 4;
      if (url.empty() || title.empty()) {
        continue;
      }
      std::string snippet;
      const std::size_t snippetAt = html.find("result-snippet", cursor);
      if (snippetAt != std::string_view::npos && snippetAt - cursor < 1200) {
        const std::size_t tdOpen = html.rfind('<', snippetAt);
        const std::size_t tdClose = html.find("</td>", snippetAt);
        if (tdOpen != std::string_view::npos && tdClose != std::string_view::npos) {
          const std::size_t contentStart = html.find('>', snippetAt);
          if (contentStart != std::string_view::npos && contentStart < tdClose) {
            snippet = cleanHtmlText(html.substr(contentStart + 1, tdClose - contentStart - 1));
          }
        }
      }
      results.push_back({.title = title, .url = url, .snippet = std::move(snippet)});
    }
    return results;
  }

  std::vector<AiWebResult> parseBingHtml(std::string_view html) {
    std::vector<AiWebResult> results;
    constexpr std::size_t kMaxResults = 8;
    std::size_t cursor = 0;
    while (results.size() < kMaxResults) {
      const std::size_t blockStart = html.find("class=\"b_algo\"", cursor);
      if (blockStart == std::string_view::npos) {
        break;
      }
      const std::size_t liStart = html.rfind("<li", blockStart);
      const std::size_t blockEnd = html.find("</li>", blockStart);
      if (liStart == std::string_view::npos || blockEnd == std::string_view::npos) {
        break;
      }
      cursor = blockEnd + 5;
      const std::string_view block = html.substr(liStart, blockEnd - liStart);
      const std::size_t h2Start = block.find("<h2");
      if (h2Start == std::string_view::npos) {
        continue;
      }
      const std::size_t h2End = block.find("</h2>", h2Start);
      const std::size_t aStart = block.find("<a ", h2Start);
      const std::size_t aEnd = aStart == std::string_view::npos ? std::string_view::npos : block.find('>', aStart);
      if (h2End == std::string_view::npos || aEnd == std::string_view::npos || aEnd > h2End) {
        continue;
      }
      const auto href = attributeValue(block.substr(aStart, aEnd - aStart), "href");
      const std::size_t aClose = block.find("</a>", aEnd);
      if (!href || aClose == std::string_view::npos || aClose > h2End) {
        continue;
      }
      const std::string url = resolveResultUrl(*href);
      const std::string title = cleanHtmlText(block.substr(aEnd + 1, aClose - aEnd - 1));
      if (url.empty() || title.empty()) {
        continue;
      }
      std::string snippet;
      const std::size_t pStart = block.find("<p", aClose);
      if (pStart != std::string_view::npos) {
        const std::size_t pTagEnd = block.find('>', pStart);
        const std::size_t pEnd = block.find("</p>", pStart);
        if (pTagEnd != std::string_view::npos && pEnd != std::string_view::npos && pTagEnd < pEnd) {
          snippet = cleanHtmlText(block.substr(pTagEnd + 1, pEnd - pTagEnd - 1));
        }
      }
      results.push_back({.title = title, .url = url, .snippet = std::move(snippet)});
    }
    return results;
  }

  std::expected<std::vector<AiWebResult>, std::string> AiClient::webSearchSync(
      const std::string& query, const std::string& provider, const std::shared_ptr<AiRequestHandle>& cancel
  ) {
    return luciole::ai::webSearchSync(query, provider, cancel);
  }

  std::shared_ptr<AiRequestHandle>
  AiClient::webSearchAsync(const std::string& query, WebSearchCallback callback, std::string provider) {
    auto cancel = std::make_shared<AiRequestHandle>();
    auto* params = new std::pair<std::string, std::string>(query, std::move(provider));
    std::thread([cancel, params, callback = std::move(callback)] mutable {
      auto result = luciole::ai::webSearchSync(params->first, params->second, cancel);
      delete params;
      auto* data = new WebSearchCallbackData{.callback = std::move(callback), .result = std::move(result)};
      g_main_context_invoke(
          nullptr,
          [](gpointer userData) -> gboolean {
            std::unique_ptr<WebSearchCallbackData> owned(static_cast<WebSearchCallbackData*>(userData));
            if (owned->callback) {
              owned->callback(std::move(owned->result));
            }
            return G_SOURCE_REMOVE;
          },
          data
      );
    }).detach();
    return cancel;
  }

  std::vector<std::string> AiSseParser::feed(std::string_view chunk) {
    std::vector<std::string> deltas;
    m_buffer.append(chunk);
    std::size_t newline = 0;
    while ((newline = m_buffer.find('\n')) != std::string::npos) {
      std::string line = m_buffer.substr(0, newline);
      m_buffer.erase(0, newline + 1);
      if (!line.empty() && line.back() == '\r') {
        line.pop_back();
      }
      processLine(line, deltas);
    }
    return deltas;
  }

  std::vector<std::string> AiSseParser::finish() {
    std::vector<std::string> deltas;
    if (!m_buffer.empty()) {
      std::string line = std::move(m_buffer);
      m_buffer.clear();
      if (!line.empty() && line.back() == '\r') {
        line.pop_back();
      }
      processLine(line, deltas);
    }
    return deltas;
  }

  void AiSseParser::processLine(std::string_view line, std::vector<std::string>& deltas) {
    if (!line.starts_with("data:")) {
      return;
    }
    std::string payload = trim(line.substr(5));
    if (payload.empty()) {
      return;
    }
    if (payload == "[DONE]") {
      m_done = true;
      return;
    }
    processEvent(payload, deltas);
  }

  void AiSseParser::processEvent(std::string_view payload, std::vector<std::string>& deltas) {
    const Json parsed = Json::parse(payload, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
      return;
    }
    if (const auto error = parsed.find("error"); error != parsed.end()) {
      m_error = responseErrorDetail(std::string(payload));
      return;
    }
    if (const auto usage = parseUsage(parsed); usage.valid) {
      m_usage = usage;
    }
    const auto choices = parsed.find("choices");
    if (choices == parsed.end() || !choices->is_array() || choices->empty()) {
      return;
    }
    const auto& first = (*choices)[0];
    if (!first.is_object()) {
      return;
    }
    const auto delta = first.find("delta");
    if (delta != first.end() && delta->is_object()) {
      if (const auto content = delta->find("content"); content != delta->end()) {
        std::string text = extractTextContent(*content);
        if (!text.empty()) {
          m_content += text;
          deltas.push_back(std::move(text));
        }
      }
      if (const auto calls = delta->find("tool_calls"); calls != delta->end() && calls->is_array()) {
        for (const auto& item : *calls) {
          if (!item.is_object()) {
            continue;
          }
          const auto index = item.find("index");
          const std::size_t position = index != item.end() && index->is_number_integer()
              ? static_cast<std::size_t>(std::max(0, index->get<int>()))
              : m_toolCalls.size();
          if (position >= m_toolCalls.size()) {
            m_toolCalls.resize(position + 1);
          }
          auto& call = m_toolCalls[position];
          if (const auto id = item.find("id"); id != item.end() && id->is_string()) {
            call.id = id->get<std::string>();
          }
          if (const auto function = item.find("function"); function != item.end() && function->is_object()) {
            if (const auto name = function->find("name"); name != function->end() && name->is_string()) {
              call.name += name->get<std::string>();
            }
            if (const auto arguments = function->find("arguments");
                arguments != function->end() && arguments->is_string()) {
              call.arguments += arguments->get<std::string>();
            }
          }
        }
      }
    }
    if (const auto message = first.find("message"); message != first.end() && message->is_object()) {
      if (const auto content = message->find("content"); content != message->end()) {
        std::string text = extractTextContent(*content);
        if (!text.empty()) {
          m_content += text;
          deltas.push_back(std::move(text));
        }
      }
      if (const auto calls = message->find("tool_calls"); calls != message->end()) {
        auto parsedCalls = parseToolCalls(*calls, m_toolCalls.size());
        for (auto& call : parsedCalls) {
          m_toolCalls.push_back(std::move(call));
        }
      }
    }
  }

  std::string buildAiChatRequestBody(
      const AiConfig& config, const std::string& systemPrompt, const std::vector<AiMessage>& messages, bool stream,
      bool nativeTools
  ) {
    Json payload;
    payload["model"] = trim(config.model);
    payload["stream"] = stream;
    if (config.temperature > 0.0) {
      payload["temperature"] = std::clamp(config.temperature, 0.0, 2.0);
    }
    if (config.maxTokens > 0) {
      payload["max_tokens"] = std::clamp(config.maxTokens, 1, 200000);
    }
    Json wire = Json::array();
    if (!systemPrompt.empty()) {
      wire.push_back({{"role", "system"}, {"content", systemPrompt}});
    }
    for (const auto& message : messages) {
      wire.push_back(messageToWire(message));
    }
    payload["messages"] = std::move(wire);
    if (nativeTools) {
      payload["tools"] = aiToolsSchema();
      payload["tool_choice"] = "auto";
    }
    // Tool results can carry bytes that are not valid UTF-8 (script output, legacy encodings);
    // replace instead of throwing so a bad byte never aborts the request thread.
    return payload.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
  }

  std::expected<AiChatResult, std::string> parseAiChatResponse(const std::string& body) {
    const Json parsed = Json::parse(body, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
      return std::unexpected(i18n::tr("ai.error.invalid-response"));
    }
    AiChatResult result;
    result.usage = parseUsage(parsed);
    if (const auto choices = parsed.find("choices");
        choices != parsed.end() && choices->is_array() && !choices->empty()) {
      const auto& first = (*choices)[0];
      if (first.is_object()) {
        if (const auto message = first.find("message"); message != first.end() && message->is_object()) {
          if (const auto content = message->find("content"); content != message->end()) {
            result.content = extractTextContent(*content);
          }
          if (const auto calls = message->find("tool_calls"); calls != message->end()) {
            result.toolCalls = parseToolCalls(*calls, 0);
          }
        }
        if (const auto text = first.find("text"); text != first.end() && text->is_string()) {
          result.content = text->get<std::string>();
        }
      }
      return result;
    }
    // Tolerate native Ollama responses for users pointing base_url at them.
    if (const auto message = parsed.find("message"); message != parsed.end() && message->is_object()) {
      if (const auto content = message->find("content"); content != message->end()) {
        result.content = extractTextContent(*content);
      }
      if (const auto calls = message->find("tool_calls"); calls != message->end()) {
        result.toolCalls = parseToolCalls(*calls, 0);
      }
      return result;
    }
    if (const auto response = parsed.find("response"); response != parsed.end() && response->is_string()) {
      result.content = response->get<std::string>();
      return result;
    }
    if (const auto error = parsed.find("error"); error != parsed.end()) {
      return std::unexpected(responseErrorDetail(body));
    }
    return std::unexpected(i18n::tr("ai.error.invalid-response"));
  }

  std::expected<std::vector<std::string>, std::string> parseAiModelsResponse(const std::string& body) {
    const Json parsed = Json::parse(body, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
      return std::unexpected(i18n::tr("ai.error.invalid-response"));
    }
    std::vector<std::string> models;
    const auto data = parsed.find("data");
    if (data == parsed.end() || !data->is_array()) {
      if (const auto modelsNode = parsed.find("models"); modelsNode != parsed.end() && modelsNode->is_array()) {
        for (const auto& item : *modelsNode) {
          if (item.is_object()) {
            if (const auto name = item.find("name"); name != item.end() && name->is_string()) {
              models.push_back(name->get<std::string>());
            } else if (const auto id = item.find("id"); id != item.end() && id->is_string()) {
              models.push_back(id->get<std::string>());
            }
          }
        }
        return models;
      }
      return std::unexpected(i18n::tr("ai.error.invalid-response"));
    }
    for (const auto& item : *data) {
      if (item.is_object()) {
        if (const auto id = item.find("id"); id != item.end() && id->is_string()) {
          models.push_back(id->get<std::string>());
        }
      } else if (item.is_string()) {
        models.push_back(item.get<std::string>());
      }
    }
    return models;
  }

  std::string AiClient::validateConfig(const AiConfig& config) {
    if (config.provider != "openai-compatible") {
      return i18n::tr("ai.error.unsupported-provider", "provider", config.provider);
    }
    if (trim(config.baseUrl).empty()) {
      return i18n::tr("ai.error.base-url-empty");
    }
    if (trim(config.model).empty()) {
      return i18n::tr("ai.error.model-empty");
    }
    if (trim(config.apiKey).empty() && !isLocalEndpoint(trim(config.baseUrl))) {
      return i18n::tr("ai.error.api-key-missing");
    }
    return {};
  }

  std::expected<std::string, std::string> AiClient::chatSync(
      const AiConfig& config, const std::string& systemPrompt, const std::vector<AiMessage>& messages,
      const std::shared_ptr<AiRequestHandle>& cancel
  ) {
    return requestSync(config, systemPrompt, messages, cancel);
  }

  std::shared_ptr<AiRequestHandle> AiClient::chatAsync(
      const AiConfig& config, std::string systemPrompt, std::vector<AiMessage> messages, Callback callback
  ) {
    auto handle = std::make_shared<AiRequestHandle>();
    std::thread([handle, config, systemPrompt = std::move(systemPrompt), messages = std::move(messages),
                 callback = std::move(callback)] mutable {
      std::expected<std::string, std::string> result;
      try {
        result = requestSync(config, systemPrompt, messages, handle);
      } catch (const std::exception& error) {
        result = std::unexpected(i18n::tr("ai.error.internal", "detail", error.what()));
      }
      if (callback) {
        postToMain([callback = std::move(callback), result = std::move(result)] mutable {
          callback(std::move(result));
        });
      }
    }).detach();
    return handle;
  }

  std::shared_ptr<AiRequestHandle> AiClient::chatStreamAsync(
      const AiConfig& config, std::string systemPrompt, std::vector<AiMessage> messages, DeltaCallback onDelta,
      ResultCallback onDone
  ) {
    auto handle = std::make_shared<AiRequestHandle>();
    std::thread([handle, config, systemPrompt = std::move(systemPrompt), messages = std::move(messages),
                 onDelta = std::move(onDelta), onDone = std::move(onDone)] mutable {
      auto forwarder = std::make_shared<StreamForwarder>(std::move(onDelta), std::move(onDone));
      std::expected<AiChatResult, std::string> result;
      try {
        if (const auto error = AiClient::validateConfig(config); !error.empty()) {
          result = std::unexpected(error);
        } else {
          const std::string body = buildAiChatRequestBody(config, systemPrompt, messages, true, false);
          result = streamWithRetry(config, endpoint(config), body, handle, forwarder);
        }
      } catch (const std::exception& error) {
        result = std::unexpected(i18n::tr("ai.error.internal", "detail", error.what()));
      }
      forwarder->finish(std::move(result));
    }).detach();
    return handle;
  }

  std::shared_ptr<AiRequestHandle> AiClient::chatToolsAsync(
      const AiConfig& config, std::string systemPrompt, std::vector<AiMessage> messages, ResultCallback onDone
  ) {
    auto handle = std::make_shared<AiRequestHandle>();
    std::thread([handle, config, systemPrompt = std::move(systemPrompt), messages = std::move(messages),
                 onDone = std::move(onDone)] mutable {
      std::expected<AiChatResult, std::string> result;
      try {
        result = toolsRequestSync(config, systemPrompt, messages, handle);
      } catch (const std::exception& error) {
        result = std::unexpected(i18n::tr("ai.error.internal", "detail", error.what()));
      }
      if (onDone) {
        postToMain([onDone = std::move(onDone), result = std::move(result)] mutable { onDone(std::move(result)); });
      }
    }).detach();
    return handle;
  }

  std::expected<std::vector<std::string>, std::string>
  AiClient::listModelsSync(const AiConfig& config, const std::shared_ptr<AiRequestHandle>& cancel) {
    if (trim(config.baseUrl).empty()) {
      return std::unexpected(i18n::tr("ai.error.base-url-empty"));
    }
    return modelsSync(config, cancel);
  }

  std::shared_ptr<AiRequestHandle> AiClient::listModelsAsync(const AiConfig& config, ModelsCallback callback) {
    auto handle = std::make_shared<AiRequestHandle>();
    std::thread([handle, config, callback = std::move(callback)] mutable {
      std::expected<std::vector<std::string>, std::string> result;
      try {
        result = AiClient::listModelsSync(config, handle);
      } catch (const std::exception& error) {
        result = std::unexpected(i18n::tr("ai.error.internal", "detail", error.what()));
      }
      if (callback) {
        postToMain([callback = std::move(callback), result = std::move(result)] mutable {
          callback(std::move(result));
        });
      }
    }).detach();
    return handle;
  }

} // namespace luciole::ai
