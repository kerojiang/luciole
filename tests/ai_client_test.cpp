#include "ai/ai_client.h"
#include "test_check.h"

#include <print>
#include <string>

namespace {
  using luciole::ai::AiClient;
  using luciole::ai::AiConfig;

  bool contains(const std::string& text, std::string_view needle) {
    return text.find(needle) != std::string::npos;
  }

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
} // namespace

int main() {
  try {
    testValidateConfig();
    std::println("ai client checks passed");
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "ai client test: {}", error.what());
    return 1;
  }
}
