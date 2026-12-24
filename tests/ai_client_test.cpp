#include "ai/ai_client.h"
#include "test_check.h"

#include <algorithm>
#include <nlohmann/json.hpp>
#include <print>
#include <string>
#include <vector>

namespace {
  using luciole::ai::AiClient;
  using luciole::ai::AiConfig;

  bool contains(const std::string& text, std::string_view needle) { return text.contains(needle); }

  AiConfig localConfig() {
    AiConfig config;
    config.enabled = true;
    config.model = "local-model";
    return config;
  }

  void testValidateConfig() {
    AiConfig config = localConfig();
    TEST_CHECK(AiClient::validateConfig(config).empty());

    config.provider = "anthropic";
    TEST_CHECK(contains(AiClient::validateConfig(config), "anthropic"));
    config = localConfig();

    config.baseUrl = "   ";
    TEST_CHECK(contains(AiClient::validateConfig(config), "base_url"));
    config = localConfig();

    config.model = "  ";
    TEST_CHECK(contains(AiClient::validateConfig(config), "model"));
    config = localConfig();

    // Non-local endpoints need an API key.
    config.baseUrl = "https://openrouter.ai/api/v1/chat/completions";
    const std::string missing = AiClient::validateConfig(config);
    TEST_CHECK(contains(missing, "API key"));

    config.apiKey = "inline-key";
    TEST_CHECK(AiClient::validateConfig(config).empty());

    // API keys come only from config.toml; environment variables are never consulted.
    config.apiKey.clear();
    TEST_CHECK(!AiClient::validateConfig(config).empty());

    // Local endpoints work without a key.
    for (const char* url : {"http://127.0.0.1:11434/v1", "http://localhost:8080/v1", "http://[::1]:11434/v1"}) {
      AiConfig local = localConfig();
      local.baseUrl = url;
      TEST_CHECK(AiClient::validateConfig(local).empty());
    }
  }
  void testBuildChatRequestBody() {
    AiConfig config = localConfig();
    config.model = "vision-model";

    const luciole::ai::AiMessage plain{.role = "user", .content = "hello", .attachments = {}};
    const auto textOnly = nlohmann::json::parse(luciole::ai::buildAiChatRequestBody(config, "system prompt", {plain}));
    TEST_CHECK(textOnly["model"] == "vision-model");
    TEST_CHECK(textOnly["stream"] == false);
    TEST_CHECK(textOnly["messages"].size() == 2);
    TEST_CHECK(textOnly["messages"][0]["role"] == "system");
    TEST_CHECK(textOnly["messages"][1]["role"] == "user");
    TEST_CHECK(textOnly["messages"][1]["content"].is_string());
    TEST_CHECK(textOnly["messages"][1]["content"] == "hello");

    const luciole::ai::AiMessage withFiles{
        .role = "user",
        .content = "describe these",
        .attachments = {
            {.kind = luciole::ai::AiAttachmentKind::Image, .name = "clip.png", .mimeType = "image/png", .data = "QUJD"},
            {.kind = luciole::ai::AiAttachmentKind::Text,
             .name = "notes.txt",
             .mimeType = "text/plain",
             .data = "line1\nline2"},
        },
    };
    const auto attached = nlohmann::json::parse(luciole::ai::buildAiChatRequestBody(config, {}, {withFiles}));
    TEST_CHECK(attached["messages"].size() == 1);
    const auto& content = attached["messages"][0]["content"];
    TEST_CHECK(content.is_array());
    TEST_CHECK(content.size() == 2);
    TEST_CHECK(content[0]["type"] == "text");
    const std::string combined = content[0]["text"].get<std::string>();
    TEST_CHECK(combined.contains("describe these"));
    TEST_CHECK(combined.contains("[附件: notes.txt]"));
    TEST_CHECK(combined.contains("line1\nline2"));
    TEST_CHECK(content[1]["type"] == "image_url");
    TEST_CHECK(content[1]["image_url"]["url"] == "data:image/png;base64,QUJD");

    // Text-only attachments keep a plain string content so every backend accepts the message.
    const luciole::ai::AiMessage textAttachment{
        .role = "user",
        .content = "summarize",
        .attachments = {
            {.kind = luciole::ai::AiAttachmentKind::Text, .name = "a.txt", .mimeType = "text/plain", .data = "body"}
        },
    };
    const auto textFileOnly = nlohmann::json::parse(luciole::ai::buildAiChatRequestBody(config, {}, {textAttachment}));
    TEST_CHECK(textFileOnly["messages"][0]["content"].is_string());
    const std::string merged = textFileOnly["messages"][0]["content"].get<std::string>();
    TEST_CHECK(merged.contains("summarize"));
    TEST_CHECK(merged.contains("[附件: a.txt]"));
    TEST_CHECK(merged.contains("body"));

    // An image without any text still sends an array with just the image part.
    const luciole::ai::AiMessage imageOnly{
        .role = "user",
        .content = "",
        .attachments = {
            {.kind = luciole::ai::AiAttachmentKind::Image, .name = "only.png", .mimeType = "image/png", .data = "QUJD"}
        },
    };
    const auto imageOnlyRequest = nlohmann::json::parse(luciole::ai::buildAiChatRequestBody(config, {}, {imageOnly}));
    const auto& imageParts = imageOnlyRequest["messages"][0]["content"];
    TEST_CHECK(imageParts.is_array());
    TEST_CHECK(imageParts.size() == 1);
    TEST_CHECK(imageParts[0]["type"] == "image_url");
  }

  void testSseParser() {
    luciole::ai::AiSseParser parser;
    const auto first = parser.feed(
        "data: {\"choices\":[{\"delta\":{\"content\":\"Hel\"}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"content\":\"lo\"}}]}\n\n"
    );
    TEST_CHECK(first.size() == 2);
    TEST_CHECK(first[0] == "Hel");
    TEST_CHECK(first[1] == "lo");
    TEST_CHECK(parser.fullContent() == "Hello");
    TEST_CHECK(!parser.done());

    // Lines split across chunks are buffered until a newline arrives.
    const auto splitHead = parser.feed(R"J(data: {"choices":[{"delta":{"content":" wor)J");
    TEST_CHECK(splitHead.empty());
    const auto splitTail = parser.feed("ld\"}}]}\r\n\r\ndata: [DONE]\n\n");
    TEST_CHECK(splitTail.size() == 1);
    TEST_CHECK(splitTail[0] == " world");
    TEST_CHECK(parser.done());
    TEST_CHECK(parser.fullContent() == "Hello world");

    // Comment lines, event names and blank lines are ignored; a trailing unterminated line flushes on finish().
    luciole::ai::AiSseParser tail;
    TEST_CHECK(
        tail.feed(": keep-alive\nevent: message\ndata: {\"choices\":[{\"delta\":{\"content\":\"end\"}}]}").empty()
    );
    const auto flushed = tail.finish();
    TEST_CHECK(flushed.size() == 1);
    TEST_CHECK(flushed[0] == "end");
    TEST_CHECK(tail.fullContent() == "end");

    luciole::ai::AiSseParser usageParser;
    usageParser.feed(R"J(data: {"choices":[],"usage":{"prompt_tokens":3,"completion_tokens":4,"total_tokens":7}}

)J");
    TEST_CHECK(usageParser.usage().valid);
    TEST_CHECK(usageParser.usage().promptTokens == 3);
    TEST_CHECK(usageParser.usage().completionTokens == 4);
    TEST_CHECK(usageParser.usage().totalTokens == 7);

    luciole::ai::AiSseParser toolParser;
    toolParser.feed(
        R"J(data: {"choices":[{"delta":{"tool_calls":[{"index":0,"id":"call_1","function":{"name":"read_file","arguments":"{\"path\":\""}}]}}]}

)J"
    );
    toolParser.feed(
        R"J(data: {"choices":[{"delta":{"tool_calls":[{"index":0,"function":{"arguments":"a.txt\"}"}}]}}]}

)J"
    );
    TEST_CHECK(toolParser.toolCalls().size() == 1);
    TEST_CHECK(toolParser.toolCalls()[0].id == "call_1");
    TEST_CHECK(toolParser.toolCalls()[0].name == "read_file");
    TEST_CHECK(toolParser.toolCalls()[0].arguments == R"J({"path":"a.txt"})J");

    luciole::ai::AiSseParser errorParser;
    errorParser.feed(R"J(data: {"error":{"message":"boom"}}

)J");
    TEST_CHECK(!errorParser.error().empty());
    TEST_CHECK(errorParser.error().contains("boom"));
  }

  void testParseResponses() {
    const auto chat = luciole::ai::parseAiChatResponse(R"J({
      "choices": [{"message": {"role": "assistant", "content": "hi",
        "tool_calls": [{"id": "call_1", "type": "function", "function": {"name": "list_directory", "arguments": "{\"path\":\".\"}"}}]}}],
      "usage": {"prompt_tokens": 10, "completion_tokens": 5, "total_tokens": 15}
    })J");
    TEST_CHECK(chat.has_value());
    TEST_CHECK(chat->content == "hi");
    TEST_CHECK(chat->toolCalls.size() == 1);
    TEST_CHECK(chat->toolCalls[0].id == "call_1");
    TEST_CHECK(chat->toolCalls[0].name == "list_directory");
    TEST_CHECK(chat->toolCalls[0].arguments == R"J({"path":"."})J");
    TEST_CHECK(chat->usage.valid);
    TEST_CHECK(chat->usage.promptTokens == 10);
    TEST_CHECK(chat->usage.completionTokens == 5);
    TEST_CHECK(chat->usage.totalTokens == 15);

    const auto totalFallback = luciole::ai::parseAiChatResponse(
        R"J({"choices":[{"message":{"content":"x"}}],"usage":{"prompt_tokens":2,"completion_tokens":3}})J"
    );
    TEST_CHECK(totalFallback.has_value());
    TEST_CHECK(totalFallback->usage.valid);
    TEST_CHECK(totalFallback->usage.totalTokens == 5);

    const auto ollamaUsage =
        luciole::ai::parseAiChatResponse(R"J({"message":{"content":"native"},"prompt_eval_count":4,"eval_count":6})J");
    TEST_CHECK(ollamaUsage.has_value());
    TEST_CHECK(ollamaUsage->content == "native");
    TEST_CHECK(ollamaUsage->usage.valid);
    TEST_CHECK(ollamaUsage->usage.totalTokens == 10);

    const auto legacy = luciole::ai::parseAiChatResponse(R"J({"response":"plain"})J");
    TEST_CHECK(legacy.has_value() && legacy->content == "plain");

    const auto errorBody = luciole::ai::parseAiChatResponse(R"J({"error":{"message":"bad things"}})J");
    TEST_CHECK(!errorBody.has_value());
    TEST_CHECK(errorBody.error().contains("bad things"));
    TEST_CHECK(!luciole::ai::parseAiChatResponse("not json").has_value());
    TEST_CHECK(!luciole::ai::parseAiChatResponse(R"J({"choices":[]})J").has_value());

    const auto openaiModels =
        luciole::ai::parseAiModelsResponse(R"J({"data":[{"id":"model-a"},{"id":"model-b"},{"nope":1},"model-c"]})J");
    TEST_CHECK(openaiModels.has_value());
    TEST_CHECK((*openaiModels == std::vector<std::string>{"model-a", "model-b", "model-c"}));

    const auto ollamaModels =
        luciole::ai::parseAiModelsResponse(R"J({"models":[{"name":"llama3"},{"id":"qwen"},{"other":1}]})J");
    TEST_CHECK(ollamaModels.has_value());
    TEST_CHECK((*ollamaModels == std::vector<std::string>{"llama3", "qwen"}));

    TEST_CHECK(!luciole::ai::parseAiModelsResponse("nope").has_value());
    TEST_CHECK(!luciole::ai::parseAiModelsResponse(R"J({"data":"x"})J").has_value());
    TEST_CHECK(!luciole::ai::parseAiModelsResponse(R"J({"models":"x"})J").has_value());
  }

  void testNativeToolsRequest() {
    AiConfig config = localConfig();
    const luciole::ai::AiMessage user{.role = "user", .content = "list files"};
    const luciole::ai::AiMessage assistant{
        .role = "assistant",
        .content = "",
        .attachments = {},
        .toolCalls = {{.id = "call_1", .name = "read_file", .arguments = R"J({"path":"a.txt"})J"}},
    };
    const luciole::ai::AiMessage tool{
        .role = "tool",
        .content = "file body",
        .attachments = {},
        .toolCalls = {},
        .toolCallId = "call_1",
    };

    const std::string raw = luciole::ai::buildAiChatRequestBody(config, "system", {user, assistant, tool}, false, true);
    const auto body = nlohmann::json::parse(raw);
    TEST_CHECK(body["stream"] == false);
    TEST_CHECK(body["tool_choice"] == "auto");
    TEST_CHECK(body["tools"].is_array());
    TEST_CHECK(body["tools"].size() == 13);
    std::vector<std::string> names;
    for (const auto& entry : body["tools"]) {
      TEST_CHECK(entry["type"] == "function");
      TEST_CHECK(entry["function"]["parameters"]["type"] == "object");
      names.push_back(entry["function"]["name"].get<std::string>());
    }
    for (const char* expected :
         {"read_file", "read_image", "write_file", "edit_file", "list_directory", "delete_file", "move", "copy",
          "rename", "mkdir", "search_files", "web_search", "run_script"}) {
      TEST_CHECK(std::ranges::find(names, expected) != names.end());
    }
    const auto readFile =
        std::ranges::find_if(body["tools"], [](const auto& entry) { return entry["function"]["name"] == "read_file"; });
    TEST_CHECK(readFile != body["tools"].end());
    TEST_CHECK((*readFile)["function"]["parameters"]["required"] == nlohmann::json::array({"path"}));

    TEST_CHECK(body["messages"].size() == 4);
    TEST_CHECK(body["messages"][0]["role"] == "system");
    TEST_CHECK(body["messages"][1]["role"] == "user");
    const auto& call = body["messages"][2]["tool_calls"][0];
    TEST_CHECK(call["id"] == "call_1");
    TEST_CHECK(call["type"] == "function");
    TEST_CHECK(call["function"]["name"] == "read_file");
    TEST_CHECK(call["function"]["arguments"] == R"J({"path":"a.txt"})J");
    TEST_CHECK(body["messages"][3]["role"] == "tool");
    TEST_CHECK(body["messages"][3]["tool_call_id"] == "call_1");
    TEST_CHECK(body["messages"][3]["content"] == "file body");

    const auto plain = nlohmann::json::parse(
        luciole::ai::buildAiChatRequestBody(config, "system", {user, assistant, tool}, true, false)
    );
    TEST_CHECK(!plain.contains("tools"));
    TEST_CHECK(!plain.contains("tool_choice"));
    TEST_CHECK(plain["stream"] == true);
    TEST_CHECK(plain["messages"][2]["tool_calls"][0]["function"]["name"] == "read_file");
  }

  void testValidationAndRequestEdges() {
    AiConfig config = localConfig();
    config.baseUrl = "https://api.example.com/v1";
    config.apiKey = "   ";
    TEST_CHECK(contains(AiClient::validateConfig(config), "API key"));
    config.apiKey = " \tsk-ok\n ";
    TEST_CHECK(AiClient::validateConfig(config).empty());

    config.model = "\t\n";
    TEST_CHECK(contains(AiClient::validateConfig(config), "model"));
    config = localConfig();
    config.baseUrl = " \t ";
    TEST_CHECK(contains(AiClient::validateConfig(config), "base_url"));

    // Only exact loopback hosts skip the API key; lookalike hosts still require one.
    for (const char* url : {"http://localhost/v1", "https://[::1]:8443/v1", "HTTP://LOCALHOST:123"}) {
      AiConfig local = localConfig();
      local.baseUrl = url;
      local.apiKey = "  ";
      TEST_CHECK(AiClient::validateConfig(local).empty());
    }
    for (const char* url :
         {"http://localhost.evil.com/v1", "http://127.0.0.1.evil.com/v1", "http://127.0.0.2/v1",
          "http://localhost@evil.com/v1", "http://[::1]evil.com/v1"}) {
      AiConfig remote = localConfig();
      remote.baseUrl = url;
      remote.apiKey = "   ";
      TEST_CHECK(contains(AiClient::validateConfig(remote), "API key"));
    }

    AiConfig requestConfig = localConfig();
    requestConfig.model = "  padded-model  ";
    const auto empty = nlohmann::json::parse(luciole::ai::buildAiChatRequestBody(requestConfig, "", {}));
    TEST_CHECK(empty["model"] == "padded-model");
    TEST_CHECK(empty["messages"].is_array() && empty["messages"].empty());
    TEST_CHECK(!empty.contains("apiKey") && !empty.contains("api_key"));

    const std::string invalid = std::string("bad") + "\xff\xfe" + "text";
    const luciole::ai::AiMessage broken{
        .role = "user",
        .content = invalid,
        .attachments = {{
            .kind = luciole::ai::AiAttachmentKind::Text,
            .name = std::string("f") + "\xff" + ".txt",
            .mimeType = "text/plain",
            .data = "body",
        }},
    };
    luciole::ai::AiMessage mixed{
        .role = "user",
        .content = "see these",
        .attachments = {
            {.kind = luciole::ai::AiAttachmentKind::Text, .name = "a.txt", .mimeType = "text/plain", .data = "t1"},
            {.kind = luciole::ai::AiAttachmentKind::Image, .name = "one.png", .mimeType = "image/png", .data = "QQ=="},
            {.kind = luciole::ai::AiAttachmentKind::Image,
             .name = "two.webp",
             .mimeType = "image/webp",
             .data = "Qg=="},
        },
    };
    const std::string raw = luciole::ai::buildAiChatRequestBody(requestConfig, "system", {broken, std::move(mixed)});
    const auto parsed = nlohmann::json::parse(raw);
    const auto& system = parsed["messages"][0];
    TEST_CHECK(system["role"] == "system" && system["content"] == "system");
    const auto& brokenContent = parsed["messages"][1]["content"].get<std::string>();
    TEST_CHECK(brokenContent.contains("[附件: f"));
    TEST_CHECK(brokenContent.contains(".txt]"));
    TEST_CHECK(brokenContent.contains("body"));
    const auto& parts = parsed["messages"][2]["content"];
    TEST_CHECK(parts.is_array() && parts.size() == 3);
    TEST_CHECK(parts[0]["type"] == "text");
    const std::string mixedText = parts[0]["text"].get<std::string>();
    TEST_CHECK(mixedText.starts_with("see these"));
    TEST_CHECK(mixedText.contains("[附件: a.txt]"));
    TEST_CHECK(parts[1]["image_url"]["url"] == "data:image/png;base64,QQ==");
    TEST_CHECK(parts[2]["image_url"]["url"] == "data:image/webp;base64,Qg==");

    const luciole::ai::AiMessage noDataImage{
        .role = "user",
        .content = "",
        .attachments = {
            {.kind = luciole::ai::AiAttachmentKind::Image, .name = "empty.gif", .mimeType = "image/gif", .data = {}}
        },
    };
    const auto emptyImage =
        nlohmann::json::parse(luciole::ai::buildAiChatRequestBody(requestConfig, {}, {noDataImage}));
    TEST_CHECK(emptyImage["messages"][0]["content"].is_array());
    TEST_CHECK(emptyImage["messages"][0]["content"].size() == 1);
    TEST_CHECK(emptyImage["messages"][0]["content"][0]["image_url"]["url"] == "data:image/gif;base64,");
  }
  void testProfileTuningRequest() {
    AiConfig config = localConfig();
    const luciole::ai::AiMessage plain{.role = "user", .content = "hello", .attachments = {}};
    const auto defaults = nlohmann::json::parse(luciole::ai::buildAiChatRequestBody(config, {}, {plain}));
    TEST_CHECK(!defaults.contains("temperature"));
    TEST_CHECK(!defaults.contains("max_tokens"));

    config.temperature = 0.7;
    config.maxTokens = 4096;
    const auto tuned = nlohmann::json::parse(luciole::ai::buildAiChatRequestBody(config, {}, {plain}));
    TEST_CHECK(tuned["temperature"] == 0.7);
    TEST_CHECK(tuned["max_tokens"] == 4096);
  }
  void testWebSearchParser() {
    const std::string html = R"HTML(
      <table><tr><td class="result-link_cell">
      <a rel="nofollow" class="result-link" href="//duckduckgo.com/l/?uddg=https%3A%2F%2Fexample.com%2Fdocs%3Fa%3D1&amp;rut=abc">Example &amp; Docs</a>
      </td></tr><tr><td class="result-snippet">A <b>short</b> snippet &quot;here&quot;.</td></tr></table>
      <a rel="nofollow" class="result-link" href="https://lite.duckduckgo.com/lite/?q=test">Second</a>
      <td class="result-snippet">Second snippet</td>
    )HTML";
    const auto results = luciole::ai::parseDuckDuckGoLiteHtml(html);
    TEST_CHECK(results.size() == 2);
    TEST_CHECK(results[0].title == "Example & Docs");
    TEST_CHECK(results[0].url == "https://example.com/docs?a=1");
    TEST_CHECK(results[0].snippet == "A short snippet \"here\".");
    TEST_CHECK(results[1].title == "Second");
    TEST_CHECK(results[1].url == "https://lite.duckduckgo.com/lite/?q=test");
    TEST_CHECK(results[1].snippet == "Second snippet");
    TEST_CHECK(luciole::ai::parseDuckDuckGoLiteHtml("<html>no results</html>").empty());
  }

  void testBingParserAndDisabledProvider() {
    const std::string html = R"HTML(
      <ol id="b_results"><li class="b_algo"><h2><a href="https://mesonbuild.com/" h="ID=SERP">Meson &amp; Ninja</a></h2>
      <p class="b_lineclamp2">A <b>fast</b> build system&ensp;&#0183;&ensp;now&#x2014;ready.</p></li>
      <li class="b_algo"><div class="b_tpcn"><a href="https://ignored.example/">Caption</a></div>
      <h2><a href="https://github.com/mesonbuild/meson">Meson on GitHub</a></h2>
      <p class="b_lineclamp2">Source code &quot;repo&quot;.</p></li></ol>
    )HTML";
    const auto results = luciole::ai::parseBingHtml(html);
    TEST_CHECK(results.size() == 2);
    TEST_CHECK(results[0].title == "Meson & Ninja");
    TEST_CHECK(results[0].url == "https://mesonbuild.com/");
    TEST_CHECK(results[0].snippet == "A fast build system · now—ready.");
    TEST_CHECK(results[1].title == "Meson on GitHub");
    TEST_CHECK(results[1].url == "https://github.com/mesonbuild/meson");
    TEST_CHECK(results[1].snippet == "Source code \"repo\".");
    TEST_CHECK(luciole::ai::parseBingHtml("<html>no results</html>").empty());

    const auto disabled = AiClient::webSearchSync("query", "off");
    TEST_CHECK(!disabled.has_value());
  }

  void testCachedUsage() {
    const auto openai = luciole::ai::parseAiChatResponse(R"J({
      "choices":[{"message":{"content":"ok"}}],
      "usage":{"prompt_tokens":1200,"completion_tokens":50,"total_tokens":1250,
               "prompt_tokens_details":{"cached_tokens":1024}}
    })J");
    TEST_CHECK(openai.has_value());
    TEST_CHECK(openai->usage.valid);
    TEST_CHECK(openai->usage.cachedTokens == 1024);

    const auto deepseek = luciole::ai::parseAiChatResponse(R"J({
      "choices":[{"message":{"content":"ok"}}],
      "usage":{"prompt_tokens":1200,"completion_tokens":50,"total_tokens":1250,
               "prompt_cache_hit_tokens":900,"prompt_cache_miss_tokens":300}
    })J");
    TEST_CHECK(deepseek.has_value());
    TEST_CHECK(deepseek->usage.cachedTokens == 900);

    const auto stepfun = luciole::ai::parseAiChatResponse(R"J({
      "choices":[{"message":{"content":"ok"}}],
      "usage":{"prompt_tokens":600,"completion_tokens":20,"total_tokens":620,"cached_tokens":512}
    })J");
    TEST_CHECK(stepfun.has_value());
    TEST_CHECK(stepfun->usage.cachedTokens == 512);

    const auto responses = luciole::ai::parseAiChatResponse(R"J({
      "choices":[{"message":{"content":"ok"}}],
      "usage":{"prompt_tokens":600,"completion_tokens":20,"total_tokens":620,
               "input_tokens_details":{"cached_tokens":256}}
    })J");
    TEST_CHECK(responses.has_value());
    TEST_CHECK(responses->usage.cachedTokens == 256);

    const auto plain = luciole::ai::parseAiChatResponse(R"J({
      "choices":[{"message":{"content":"ok"}}],
      "usage":{"prompt_tokens":100,"completion_tokens":10,"total_tokens":110}
    })J");
    TEST_CHECK(plain.has_value());
    TEST_CHECK(plain->usage.cachedTokens == 0);

    luciole::ai::AiSseParser sse;
    (void)sse.feed(
        R"J(data: {"choices":[],"usage":{"prompt_tokens":1200,"completion_tokens":0,"total_tokens":1200,"prompt_tokens_details":{"cached_tokens":1024}}})J"
        "\n\n"
    );
    TEST_CHECK(sse.usage().cachedTokens == 1024);
  }
} // namespace

int main() {
  try {
    testValidateConfig();
    testBuildChatRequestBody();
    testSseParser();
    testParseResponses();
    testNativeToolsRequest();
    testValidationAndRequestEdges();
    testProfileTuningRequest();
    testWebSearchParser();
    testBingParserAndDisabledProvider();
    testCachedUsage();
    std::println("ai client checks passed");
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "ai client test: {}", error.what());
    return 1;
  }
}
