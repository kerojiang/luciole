#include "ai/ai_config.h"
#include "test_check.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <print>
#include <string>

namespace {
  namespace fs = std::filesystem;
  using luciole::ai::AiConfig;
  using luciole::ai::AiConfigService;
  using luciole::ai::parseAiConfig;

  struct Fixture {
    fs::path directory;
    Fixture() {
      auto pattern = (fs::temp_directory_path() / "luciole-ai-config-test-XXXXXX").native();
      const char* created = ::mkdtemp(pattern.data());
      TEST_CHECK(created != nullptr);
      directory = created;
    }
    ~Fixture() {
      std::error_code ignored;
      fs::remove_all(directory, ignored);
    }
    Fixture(const Fixture&) = delete;
    Fixture& operator=(const Fixture&) = delete;

    void write(const std::string& text) const {
      std::ofstream file(directory / "config.toml", std::ios::binary | std::ios::trunc);
      file << text;
      TEST_CHECK(file.good());
    }
    luciole::ConfigPaths paths() const {
      return {.base = directory / "config.toml", .overrides = directory / "settings.toml"};
    }
  };

  void testDefaults() {
    const auto config = parseAiConfig("");
    TEST_CHECK(config.has_value());
    TEST_CHECK(!config->enabled);
    TEST_CHECK(config->provider == "openai-compatible");
    TEST_CHECK(config->baseUrl == "http://127.0.0.1:11434/v1");
    TEST_CHECK(config->apiKey.empty());
    TEST_CHECK(config->model.empty());
    TEST_CHECK(config->timeoutSeconds == 60);
    TEST_CHECK(config->requireConfirmation);
    TEST_CHECK(config->forbiddenCommands == AiConfig::defaultForbiddenCommands());

    const auto onlyEnabled = parseAiConfig("[ai]\nenabled = true\n");
    TEST_CHECK(onlyEnabled.has_value() && onlyEnabled->enabled);
    TEST_CHECK(onlyEnabled->forbiddenCommands == AiConfig::defaultForbiddenCommands());
  }

  void testFullConfig() {
    const auto config = parseAiConfig(R"(
[ai]
enabled = true
provider = "openai-compatible"
base_url = "https://openrouter.ai/api/v1/chat/completions"
api_key = "inline-key"
model = "vendor/model:free"
timeout_seconds = 120

[ai.safety]
require_confirmation = false
forbidden_commands = ["sudo", "shutdown"]
)");
    TEST_CHECK(config.has_value());
    TEST_CHECK(config->enabled);
    TEST_CHECK(config->provider == "openai-compatible");
    TEST_CHECK(config->baseUrl == "https://openrouter.ai/api/v1/chat/completions");
    TEST_CHECK(config->apiKey == "inline-key");
    TEST_CHECK(config->model == "vendor/model:free");
    TEST_CHECK(config->timeoutSeconds == 120);
    TEST_CHECK(!config->requireConfirmation);
    TEST_CHECK((config->forbiddenCommands == std::vector<std::string>{"sudo", "shutdown"}));
  }

  void testClampingAndFallbacks() {
    const auto config = parseAiConfig(R"(
[ai]
timeout_seconds = 99999
working_dir_scope = "home"
forbidden_commands = ["custom"]
)");
    TEST_CHECK(config.has_value());
    TEST_CHECK(config->timeoutSeconds == 3600);
    TEST_CHECK((config->forbiddenCommands == std::vector<std::string>{"custom"}));

    const auto low = parseAiConfig("[ai]\ntimeout_seconds = 0\n");
    TEST_CHECK(low.has_value());
    TEST_CHECK(low->timeoutSeconds == 1);
  }

  void testInvalidToml() {
    const auto broken = parseAiConfig("[ai\nenabled = true\n");
    TEST_CHECK(!broken.has_value());
    TEST_CHECK(!broken.error().empty());
    const auto notTable = parseAiConfig("ai = 3\n");
    TEST_CHECK(!notTable.has_value());
    TEST_CHECK(!notTable.error().empty());
  }

  void testServiceReloadAndErrors() {
    Fixture fixture;
    AiConfigService service(fixture.paths());
    TEST_CHECK(!service.config().enabled);
    TEST_CHECK(service.loadError().empty());

    fixture.write(R"(
[ai]
enabled = true
base_url = "http://127.0.0.1:8080/v1"
model = "local-model"
)");
    TEST_CHECK(service.reload());
    TEST_CHECK(service.config().enabled);
    TEST_CHECK(service.config().model == "local-model");
    TEST_CHECK(service.loadError().empty());

    int changes = 0;
    service.setChangedCallback([&changes] { ++changes; });
    fixture.write("[ai\nbroken = \n");
    TEST_CHECK(!service.reload());
    TEST_CHECK(!service.loadError().empty());
    // The last good configuration stays active after a broken reload.
    TEST_CHECK(service.config().enabled);
    TEST_CHECK(service.config().model == "local-model");
    TEST_CHECK(changes == 1);

    // Same broken content does not notify again.
    TEST_CHECK(!service.reload());
    TEST_CHECK(changes == 1);

    fixture.write("[ai]\nenabled = false\n");
    TEST_CHECK(service.reload());
    TEST_CHECK(!service.config().enabled);
    TEST_CHECK(service.loadError().empty());
    TEST_CHECK(changes == 2);

    std::error_code ignored;
    fs::remove(fixture.directory / "config.toml", ignored);
    TEST_CHECK(service.reload());
    TEST_CHECK(!service.config().enabled);
    TEST_CHECK(service.loadError().empty());
  }

  void testSerializeAndSave() {
    AiConfig config;
    config.enabled = true;
    config.baseUrl = "https://example.com/v1";
    config.apiKey = "secret\"key";
    config.model = "m1";
    config.timeoutSeconds = 90;
    config.requireConfirmation = false;
    config.forbiddenCommands = {"sudo", "shutdown"};

    const auto block = luciole::ai::serializeAiConfig(config);
    TEST_CHECK(!block.contains("api_key_env"));
    TEST_CHECK(!block.contains("default_language"));
    TEST_CHECK(!block.contains("temperature"));
    TEST_CHECK(!block.contains("network_access"));
    TEST_CHECK(!block.contains("allow_shell"));
    TEST_CHECK(!block.contains("allowed_commands"));
    TEST_CHECK(!block.contains("forbidden_patterns"));
    TEST_CHECK(block.contains("forbidden_commands"));
    const auto parsed = parseAiConfig(block);
    TEST_CHECK(parsed.has_value());
    TEST_CHECK(*parsed == config);

    const std::string existing =
        "schema_version = 1\n\n# keep me\n[browser]\nshow_hidden = true\n\n[ai]\nenabled = false\n"
        "bad = [1, 2]\n\n[ai.safety]\nrequire_confirmation = true\n\n[other]\nx = 1\n";
    const std::string replaced = luciole::ai::replaceAiConfigSections(existing, block);
    TEST_CHECK(replaced.contains("# keep me"));
    TEST_CHECK(replaced.contains("[browser]"));
    TEST_CHECK(replaced.contains("show_hidden = true"));
    TEST_CHECK(replaced.contains("[other]"));
    TEST_CHECK(!replaced.contains("bad = [1, 2]"));
    std::size_t count = 0;
    std::size_t pos = 0;
    while ((pos = replaced.find("[ai]", pos)) != std::string::npos) {
      ++count;
      pos += 4;
    }
    TEST_CHECK(count == 1);
    const auto reparsed = parseAiConfig(replaced);
    TEST_CHECK(reparsed.has_value());
    TEST_CHECK(*reparsed == config);

    const std::string dotted = "schema_version = 1\nai.enabled = true\nai.model = \"x\"\n\n[other]\nx = 1\n";
    const std::string normalized = luciole::ai::replaceAiConfigSections(dotted, block);
    TEST_CHECK(!normalized.contains("ai.enabled"));
    TEST_CHECK(normalized.contains("[other]"));

    Fixture fixture;
    fixture.write(existing);
    const auto saved = luciole::ai::saveAiConfig(config, fixture.directory / "config.toml");
    TEST_CHECK(saved.has_value());
    std::ifstream in(fixture.directory / "config.toml", std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    TEST_CHECK(text.contains("[browser]"));
    TEST_CHECK(text.contains("[other]"));
    const auto persisted = parseAiConfig(text);
    TEST_CHECK(persisted.has_value());
    TEST_CHECK(*persisted == config);
    TEST_CHECK(luciole::ai::saveAiConfig(config, fixture.directory / "config.toml").has_value());

    fixture.write("[broken\n");
    const auto rejected = luciole::ai::saveAiConfig(config, fixture.directory / "config.toml");
    TEST_CHECK(!rejected.has_value());
    std::ifstream broken(fixture.directory / "config.toml", std::ios::binary);
    const std::string still((std::istreambuf_iterator<char>(broken)), std::istreambuf_iterator<char>());
    TEST_CHECK(still == "[broken\n");
  }
} // namespace

int main() {
  try {
    testDefaults();
    testFullConfig();
    testClampingAndFallbacks();
    testInvalidToml();
    testServiceReloadAndErrors();
    testSerializeAndSave();
    std::println("ai config checks passed");
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "ai config test: {}", error.what());
    return 1;
  }
}
