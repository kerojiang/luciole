#include "ai/ai_client.h"

#include "i18n/i18n.h"

#include <algorithm>
#include <cctype>
#include <curl/curl.h>
#include <glib.h>
#include <mutex>
#include <nlohmann/json.hpp>
#include <regex>
#include <string>
#include <thread>
#include <utility>

namespace luciole::ai {
  namespace {
    using Json = nlohmann::json;
    constexpr std::size_t kMaxResponseBytes = 8 * 1024 * 1024;

    std::string trim(std::string_view text) {
      while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
        text.remove_prefix(1);
      }
      while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) {
        text.remove_suffix(1);
      }
      return std::string(text);
    }

    std::string endpoint(const AiConfig& config) {
      std::string base = trim(config.baseUrl);
      while (!base.empty() && base.back() == '/') {
        base.pop_back();
      }
      if (base.ends_with("/chat/completions")) {
        return base;
      }
      return base + "/chat/completions";
    }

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

    std::expected<std::string, std::string> extractContent(const std::string& body) {
      const Json parsed = Json::parse(body, nullptr, false);
      if (parsed.is_discarded()) {
        return std::unexpected(i18n::tr("ai.error.invalid-response"));
      }
      if (!parsed.is_object()) {
        return std::unexpected(i18n::tr("ai.error.invalid-response"));
      }
      if (const auto choices = parsed.find("choices");
          choices != parsed.end() && choices->is_array() && !choices->empty()) {
        const auto& first = (*choices)[0];
        if (first.is_object()) {
          if (const auto message = first.find("message"); message != first.end() && message->is_object()) {
            if (const auto content = message->find("content"); content != message->end()) {
              if (content->is_string()) {
                return content->get<std::string>();
              }
              if (content->is_array()) {
                std::string text;
                for (const auto& part : *content) {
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
            }
          }
          if (const auto text = first.find("text"); text != first.end() && text->is_string()) {
            return text->get<std::string>();
          }
        }
      }
      // Tolerate native Ollama responses for users pointing base_url at them.
      if (const auto message = parsed.find("message"); message != parsed.end() && message->is_object()) {
        if (const auto content = message->find("content"); content != message->end() && content->is_string()) {
          return content->get<std::string>();
        }
      }
      if (const auto response = parsed.find("response"); response != parsed.end() && response->is_string()) {
        return response->get<std::string>();
      }
      if (const auto error = parsed.find("error"); error != parsed.end()) {
        return std::unexpected(responseErrorDetail(body));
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
      if (cancel && cancel->cancelled.load(std::memory_order_relaxed)) {
        return std::unexpected(i18n::tr("ai.error.cancelled"));
      }
      static std::once_flag curlOnce;
      static CURLcode curlInit = CURLE_OK;
      std::call_once(curlOnce, [] { curlInit = curl_global_init(CURL_GLOBAL_DEFAULT); });
      if (curlInit != CURLE_OK) {
        return std::unexpected(i18n::tr("ai.error.network", "detail", curl_easy_strerror(curlInit)));
      }

      const std::string body = buildAiChatRequestBody(config, systemPrompt, messages);

      const std::string url = endpoint(config);
      const std::string key = trim(config.apiKey);
      curl_slist* rawHeaders = nullptr;
      rawHeaders = curl_slist_append(rawHeaders, "Content-Type: application/json"); // check-i18n:ignore-line
      rawHeaders = curl_slist_append(rawHeaders, "Expect:");                        // check-i18n:ignore-line
      if (!key.empty()) {
        const std::string authorization = "Authorization: Bearer " + key; // check-i18n:ignore-line
        rawHeaders = curl_slist_append(rawHeaders, authorization.c_str());
      }
      const std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(rawHeaders, curl_slist_free_all);
      const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> easy(curl_easy_init(), curl_easy_cleanup);
      if (!easy || headers == nullptr) {
        return std::unexpected(i18n::tr("ai.error.network", "detail", "libcurl initialization failed"));
      }
      HttpResponse response{.body = {}, .cancel = cancel};
      const auto setOption = [&]<typename T>(CURLoption option, T value) {
        return curl_easy_setopt(easy.get(), option, value) == CURLE_OK;
      };
      const long timeout = std::clamp(config.timeoutSeconds, 1, 3600);
      const long connectTimeout = std::min<long>(10, timeout);
      if (!setOption(CURLOPT_URL, url.c_str())
          || !setOption(CURLOPT_POST, 1L)
          || !setOption(CURLOPT_POSTFIELDS, body.data())
          || !setOption(CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()))
          || !setOption(CURLOPT_HTTPHEADER, headers.get())
          || !setOption(CURLOPT_NOSIGNAL, 1L)
          || !setOption(CURLOPT_TIMEOUT, timeout)
          || !setOption(CURLOPT_CONNECTTIMEOUT, connectTimeout)
          || !setOption(CURLOPT_FOLLOWLOCATION, 0L)
          || !setOption(CURLOPT_PROTOCOLS_STR, "http,https")
          || !setOption(CURLOPT_ACCEPT_ENCODING, "")
          || !setOption(CURLOPT_WRITEFUNCTION, &writeBody)
          || !setOption(CURLOPT_WRITEDATA, &response)
          || !setOption(CURLOPT_XFERINFOFUNCTION, &progressCancel)
          || !setOption(CURLOPT_XFERINFODATA, &response.cancel)
          || !setOption(CURLOPT_NOPROGRESS, 0L)) {
        return std::unexpected(i18n::tr("ai.error.network", "detail", "could not configure request"));
      }
      const CURLcode code = curl_easy_perform(easy.get());
      if (cancel && cancel->cancelled.load(std::memory_order_relaxed)) {
        return std::unexpected(i18n::tr("ai.error.cancelled"));
      }
      if (code != CURLE_OK) {
        if (code == CURLE_OPERATION_TIMEDOUT) {
          return std::unexpected(i18n::tr("ai.error.timeout"));
        }
        if (code == CURLE_WRITE_ERROR && response.overflow) {
          return std::unexpected(i18n::tr("ai.error.response-too-large"));
        }
        return std::unexpected(i18n::tr("ai.error.network", "detail", curl_easy_strerror(code)));
      }
      long status = 0;
      (void)curl_easy_getinfo(easy.get(), CURLINFO_RESPONSE_CODE, &status);
      if (status < 200 || status >= 300) {
        return std::unexpected(
            i18n::tr("ai.error.http-status", "status", status, "detail", responseErrorDetail(response.body))
        );
      }
      return extractContent(response.body);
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
  } // namespace

  std::string buildAiChatRequestBody(
      const AiConfig& config, const std::string& systemPrompt, const std::vector<AiMessage>& messages
  ) {
    Json payload;
    payload["model"] = trim(config.model);
    payload["stream"] = false;
    Json wire = Json::array();
    if (!systemPrompt.empty()) {
      wire.push_back({{"role", "system"}, {"content", systemPrompt}});
    }
    for (const auto& message : messages) {
      const std::string text = buildWireText(message);
      const bool hasImages = std::ranges::any_of(message.attachments, [](const AiAttachment& attachment) {
        return attachment.kind == AiAttachmentKind::Image;
      });
      if (!hasImages) {
        wire.push_back({{"role", message.role}, {"content", text}});
        continue;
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
      wire.push_back({{"role", message.role}, {"content", std::move(parts)}});
    }
    payload["messages"] = std::move(wire);
    // Tool results can carry bytes that are not valid UTF-8 (script output, legacy encodings);
    // replace instead of throwing so a bad byte never aborts the request thread.
    return payload.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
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

} // namespace luciole::ai
