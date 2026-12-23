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

    const auto onlyEnabled = parseAiConfig("[ai]\nenabled = true\n");
    TEST_CHECK(onlyEnabled.has_value() && onlyEnabled->enabled);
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
)");
    TEST_CHECK(config.has_value());
    TEST_CHECK(config->enabled);
    TEST_CHECK(config->provider == "openai-compatible");
    TEST_CHECK(config->baseUrl == "https://openrouter.ai/api/v1/chat/completions");
    TEST_CHECK(config->apiKey == "inline-key");
    TEST_CHECK(config->model == "vendor/model:free");
    TEST_CHECK(config->timeoutSeconds == 120);
  }

  void testClampingAndFallbacks() {
    const auto config = parseAiConfig(R"(
[ai]
timeout_seconds = 99999
working_dir_scope = "home"
)");
    TEST_CHECK(config.has_value());
    TEST_CHECK(config->timeoutSeconds == 3600);

    const auto low = parseAiConfig("[ai]\ntimeout_seconds = 0\n");
    TEST_CHECK(low.has_value());
    TEST_CHECK(low->timeoutSeconds == 1);
  }

  void testMultipleProfiles() {
    const auto config = parseAiConfig(R"(
[ai]
enabled = true
active = "deepseek"

[[ai.profiles]]
name = "local"
base_url = "http://127.0.0.1:11434/v1"
model = "qwen2.5"

[[ai.profiles]]
name = "deepseek"
base_url = "https://api.deepseek.com/v1"
api_key = "sk-test"
model = "deepseek-chat"
timeout_seconds = 90
)");
    TEST_CHECK(config.has_value());
    TEST_CHECK(config->profiles.size() == 2);
    TEST_CHECK(config->activeProfile == "deepseek");
    TEST_CHECK(config->model == "deepseek-chat");
    TEST_CHECK(config->baseUrl == "https://api.deepseek.com/v1");
    TEST_CHECK(config->apiKey == "sk-test");
    TEST_CHECK(config->timeoutSeconds == 90);

    // Switching mirrors the profile into the flat fields.
    AiConfig switched = *config;
    TEST_CHECK(switched.selectProfile("local"));
    TEST_CHECK(switched.model == "qwen2.5");
    TEST_CHECK(switched.baseUrl == "http://127.0.0.1:11434/v1");
    TEST_CHECK(switched.apiKey.empty());
    TEST_CHECK(switched.timeoutSeconds == 60);
    TEST_CHECK(!switched.selectProfile("missing"));

    // Round-trip through serialization keeps every profile and the selection.
    const auto block = luciole::ai::serializeAiConfig(switched);
    TEST_CHECK(block.contains("[[ai.profiles]]"));
    const auto reparsed = parseAiConfig(block);
    TEST_CHECK(reparsed.has_value());
    TEST_CHECK(*reparsed == switched);

    // Editing the flat fields and syncing writes them back into the active profile.
    switched.model = "qwen2.5:14b";
    switched.syncActiveProfile();
    const auto synced = parseAiConfig(luciole::ai::serializeAiConfig(switched));
    TEST_CHECK(synced.has_value());
    TEST_CHECK(synced->model == "qwen2.5:14b");
    TEST_CHECK(synced->profiles.size() == 2);
    TEST_CHECK(synced->profiles[0].model == "qwen2.5:14b");
    TEST_CHECK(synced->profiles[1].model == "deepseek-chat");

    // Unknown active falls back to the first profile.
    const auto fallback = parseAiConfig(R"(
[ai]
active = "gone"
[[ai.profiles]]
name = "only"
model = "m1"
)");
    TEST_CHECK(fallback.has_value());
    TEST_CHECK(fallback->activeProfile == "only");
    TEST_CHECK(fallback->model == "m1");

    // [ai.profiles.NAME] tables are accepted as well.
    const auto byTable = parseAiConfig(R"(
[ai]
active = "b"

[ai.profiles.a]
model = "ma"

[ai.profiles.b]
model = "mb"
)");
    TEST_CHECK(byTable.has_value());
    TEST_CHECK(byTable->profiles.size() == 2);
    TEST_CHECK(byTable->activeProfile == "b");
    TEST_CHECK(byTable->model == "mb");

    // Legacy flat config exposes a synthesized default profile and converts on demand.
    auto legacy = parseAiConfig("[ai]\nbase_url = \"http://x/v1\"\nmodel = \"m\"\n");
    TEST_CHECK(legacy.has_value());
    TEST_CHECK(legacy->profiles.empty());
    TEST_CHECK(legacy->activeProfileName() == "profile");
    TEST_CHECK(legacy->profileList().size() == 1);
    TEST_CHECK(legacy->profileList()[0].model == "m");
    legacy->ensureProfiles();
    TEST_CHECK(legacy->profiles.size() == 1);
    TEST_CHECK(legacy->activeProfile == "profile");
    TEST_CHECK(luciole::ai::serializeAiConfig(*legacy).contains("[[ai.profiles]]"));
    // Profiles saved as "default" by older builds are normalized to the "profile" family.
    const auto migrated = parseAiConfig(R"(
[ai]
active = "default"
[[ai.profiles]]
name = "default"
model = "m1"
[[ai.profiles]]
name = "profile"
model = "m2"
)");
    TEST_CHECK(migrated.has_value());
    TEST_CHECK(migrated->profiles.size() == 2);
    TEST_CHECK(migrated->profiles[0].name == "profile");
    TEST_CHECK(migrated->profiles[1].name == "profile-2");
    TEST_CHECK(migrated->activeProfileName() == "profile");
    TEST_CHECK(migrated->model == "m1");
    const auto migratedActive = parseAiConfig(R"(
[ai]
active = "profile"
[[ai.profiles]]
name = "default"
model = "m1"
[[ai.profiles]]
name = "profile"
model = "m2"
)");
    TEST_CHECK(migratedActive.has_value());
    TEST_CHECK(migratedActive->activeProfileName() == "profile-2");
    TEST_CHECK(migratedActive->model == "m2");

    // Display text keeps the profile name so copies added with "+" stay distinguishable.
    const std::string localText = luciole::ai::profileDisplayText(config->profileList().front());
    TEST_CHECK(localText.contains("local"));
    TEST_CHECK(localText.contains("qwen2.5"));
    AiConfig copied = *config;
    const std::string addedName = copied.addProfile();
    TEST_CHECK(!addedName.empty());
    TEST_CHECK(copied.profiles.size() == 3);
    TEST_CHECK(copied.activeProfileName() == addedName);
    // The new profile copies the active one (address, key, model) and the originals stay untouched.
    TEST_CHECK(copied.model == "deepseek-chat");
    TEST_CHECK(copied.baseUrl == "https://api.deepseek.com/v1");
    TEST_CHECK(copied.apiKey == "sk-test");
    TEST_CHECK(copied.timeoutSeconds == 90);
    TEST_CHECK(copied.profiles[1].name == "deepseek");
    TEST_CHECK(copied.profiles[1].model == "deepseek-chat");
    TEST_CHECK(copied.profiles[0].model == "qwen2.5");
    TEST_CHECK(luciole::ai::profileDisplayText(copied.currentProfile()).contains(addedName));
    TEST_CHECK(
        luciole::ai::profileDisplayText(copied.currentProfile())
        != luciole::ai::profileDisplayText(copied.profileList().front())
    );

    // Removing a profile selects its neighbor: the next one, or the previous one when it was last.
    TEST_CHECK(copied.removeActiveProfile());
    TEST_CHECK(copied.profiles.size() == 2);
    TEST_CHECK(copied.activeProfileName() == "deepseek");
    TEST_CHECK(copied.model == "deepseek-chat");
    TEST_CHECK(copied.removeActiveProfile());
    TEST_CHECK(copied.profiles.size() == 1);
    TEST_CHECK(copied.activeProfileName() == "local");
    TEST_CHECK(!copied.removeActiveProfile());

    auto middle = parseAiConfig(R"(
[ai]
active = "b"
[[ai.profiles]]
name = "a"
model = "ma"
[[ai.profiles]]
name = "b"
model = "mb"
[[ai.profiles]]
name = "c"
model = "mc"
)");
    TEST_CHECK(middle.has_value());
    TEST_CHECK(middle->removeActiveProfile());
    TEST_CHECK(middle->profileList().size() == 2);
    TEST_CHECK(middle->activeProfileName() == "c");
    TEST_CHECK(middle->model == "mc");
  }

  void testProfileEdgeCases() {
    AiConfig legacy;
    legacy.model = "m";
    TEST_CHECK(legacy.activeProfileName() == "profile");
    TEST_CHECK(legacy.selectProfile("profile"));
    TEST_CHECK(!legacy.selectProfile("nope"));
    legacy.ensureProfiles();
    legacy.ensureProfiles();
    TEST_CHECK(legacy.profiles.size() == 1);
    TEST_CHECK(legacy.activeProfile == "profile");

    const auto emptyProfiles = parseAiConfig("[ai]\nprofiles = []\nmodel = \"flat\"\n");
    TEST_CHECK(emptyProfiles.has_value());
    TEST_CHECK(emptyProfiles->profiles.empty());
    TEST_CHECK(emptyProfiles->model == "flat");
    TEST_CHECK(!luciole::ai::serializeAiConfig(*emptyProfiles).contains("[[ai.profiles]]"));

    TEST_CHECK(!parseAiConfig("[ai]\nprofiles = [1]\n").has_value());
    TEST_CHECK(!parseAiConfig("[ai]\nprofiles = { a = 1 }\n").has_value());

    const auto duplicates = parseAiConfig(R"(
[ai]
active = "dup"
[[ai.profiles]]
name = "dup"
model = "first"
[[ai.profiles]]
name = "dup"
model = "second"
)");
    TEST_CHECK(duplicates.has_value());
    TEST_CHECK(duplicates->profiles.size() == 2);
    TEST_CHECK(duplicates->profiles[0].name == "dup");
    TEST_CHECK(duplicates->profiles[1].name == "dup-2");
    TEST_CHECK(duplicates->activeProfileName() == "dup");
    TEST_CHECK(duplicates->model == "first");

    const auto unnamed = parseAiConfig("[ai]\n[[ai.profiles]]\nmodel = \"a\"\n[[ai.profiles]]\nmodel = \"b\"\n");
    TEST_CHECK(unnamed.has_value());
    TEST_CHECK(unnamed->profiles.size() == 2);
    TEST_CHECK(unnamed->profiles[0].name == "profile");
    TEST_CHECK(unnamed->profiles[1].name == "profile-2");
    TEST_CHECK(unnamed->activeProfileName() == "profile");

    const auto noActive = parseAiConfig("[ai]\n[[ai.profiles]]\nname = \"a\"\nmodel = \"ma\"\n");
    TEST_CHECK(noActive.has_value());
    TEST_CHECK(noActive->activeProfileName() == "a");
    const auto emptyActive = parseAiConfig("[ai]\nactive = \"\"\n[[ai.profiles]]\nname = \"a\"\nmodel = \"ma\"\n");
    TEST_CHECK(emptyActive.has_value());
    TEST_CHECK(emptyActive->activeProfileName() == "a");

    const auto clampLow = parseAiConfig("[ai]\ntimeout_seconds = -5\n");
    TEST_CHECK(clampLow.has_value() && clampLow->timeoutSeconds == 1);
    const auto clampHigh = parseAiConfig("[ai]\ntimeout_seconds = 100000\n");
    TEST_CHECK(clampHigh.has_value() && clampHigh->timeoutSeconds == 3600);
    const auto wrongType = parseAiConfig("[ai]\ntimeout_seconds = \"fast\"\n");
    TEST_CHECK(wrongType.has_value() && wrongType->timeoutSeconds == 60);

    AiConfig config = *duplicates;
    const std::string added = config.addProfile();
    TEST_CHECK(added == "profile");
    TEST_CHECK(config.profiles.back().name == "profile");
    TEST_CHECK(config.profiles.back().model == "first");
    TEST_CHECK(config.activeProfileName() == "profile");
    TEST_CHECK(config.selectProfile("dup"));
    TEST_CHECK(config.model == "first");
    TEST_CHECK(config.removeActiveProfile());
    TEST_CHECK(config.activeProfileName() == "dup-2");
    TEST_CHECK(config.model == "second");
    TEST_CHECK(config.removeActiveProfile());
    TEST_CHECK(config.activeProfileName() == "profile");
    TEST_CHECK(!config.removeActiveProfile());
    TEST_CHECK(config.profiles.size() == 1);

    AiConfig fallbackRemove;
    fallbackRemove.profiles = {
        {.name = "a",
         .provider = "openai-compatible",
         .baseUrl = "http://a/v1",
         .apiKey = {},
         .model = "ma",
         .timeoutSeconds = 60},
        {.name = "b",
         .provider = "openai-compatible",
         .baseUrl = "http://b/v1",
         .apiKey = {},
         .model = "mb",
         .timeoutSeconds = 60},
    };
    fallbackRemove.activeProfile = "ghost";
    TEST_CHECK(fallbackRemove.removeActiveProfile());
    TEST_CHECK(fallbackRemove.profiles.size() == 1);
    TEST_CHECK(fallbackRemove.activeProfileName() == "b");
    TEST_CHECK(fallbackRemove.model == "mb");

    const luciole::ai::AiProfile nameless;
    const std::string namelessText = luciole::ai::profileDisplayText(nameless);
    TEST_CHECK(!namelessText.empty());
    TEST_CHECK(!namelessText.starts_with(" · "));
    luciole::ai::AiProfile named = nameless;
    named.name = "x";
    TEST_CHECK(luciole::ai::profileDisplayText(named).starts_with("x · "));
    TEST_CHECK(luciole::ai::profileDisplayText(named).ends_with(namelessText));

    AiConfig special;
    special.profiles = {
        {.name = "p \"1\"",
         .provider = "openai-compatible",
         .baseUrl = "https://x/v1",
         .apiKey = "a\"b\\c\nd",
         .model = "m\\1\n",
         .timeoutSeconds = 1},
        {.name = "p2",
         .provider = "openai-compatible",
         .baseUrl = "http://y/v1",
         .apiKey = {},
         .model = "model-二",
         .timeoutSeconds = 3600},
    };
    special.activeProfile = "missing";
    const std::string specialText = luciole::ai::serializeAiConfig(special);
    const auto reparsedSpecial = parseAiConfig(specialText);
    TEST_CHECK(reparsedSpecial.has_value());
    TEST_CHECK(reparsedSpecial->profiles.size() == 2);
    TEST_CHECK(reparsedSpecial->profiles[0].name == special.profiles[0].name);
    TEST_CHECK(reparsedSpecial->profiles[0].apiKey == special.profiles[0].apiKey);
    TEST_CHECK(reparsedSpecial->profiles[0].model == special.profiles[0].model);
    TEST_CHECK(reparsedSpecial->profiles[1].apiKey.empty());
    TEST_CHECK(reparsedSpecial->activeProfileName() == special.profiles[0].name);
    std::size_t apiKeyLines = 0;
    for (std::size_t pos = specialText.find("api_key"); pos != std::string::npos;
         pos = specialText.find("api_key", pos + 1)) {
      ++apiKeyLines;
    }
    TEST_CHECK(apiKeyLines == 1);
  }

  void testReplaceSectionEdges() {
    const std::string block = "[ai]\nenabled = true\n";
    const std::string inlineComments =
        "schema_version = 1\nmailbox = 2\n[ai] # old\nmodel = \"old\"\n[ai.safety]\nx = 1\n[other]\ny = 2";
    const std::string replaced = luciole::ai::replaceAiConfigSections(inlineComments, block);
    TEST_CHECK(replaced.contains("mailbox = 2"));
    TEST_CHECK(replaced.contains("[other]\ny = 2"));
    TEST_CHECK(!replaced.contains("[ai.safety]"));
    TEST_CHECK(replaced.contains("[ai]\nenabled = true"));

    const std::string similar = "[aix]\nkeep = 1\n[ai.profiles]\nold = true\n";
    const std::string replacedSimilar = luciole::ai::replaceAiConfigSections(similar, block);
    TEST_CHECK(replacedSimilar.contains("[aix]\nkeep = 1"));
    TEST_CHECK(!replacedSimilar.contains("[ai.profiles]"));

    const std::string fresh = luciole::ai::replaceAiConfigSections("", block);
    TEST_CHECK(fresh == block || fresh == block + "\n");
  }

  void testValidationEdges() {
    const auto valid = [](const std::string& url, const std::string& key = "sk-ok", const std::string& model = "m") {
      return luciole::ai::validateAiProfileForSaving({.name = "p",
                                                      .provider = "openai-compatible",
                                                      .baseUrl = url,
                                                      .apiKey = key,
                                                      .model = model,
                                                      .timeoutSeconds = 60})
          .empty();
    };
    TEST_CHECK(valid("http://127.0.0.1:11434/v1"));
    TEST_CHECK(valid("https://api.example.com/v1"));
    TEST_CHECK(valid("HTTP://EXAMPLE.COM/v1"));
    TEST_CHECK(valid("https://api.example.com/v1?x=1#frag"));
    TEST_CHECK(valid("https://user:pass@api.example.com:8443/v1"));
    TEST_CHECK(valid("http://[::1]:11434/v1"));
    TEST_CHECK(valid("http://[::1]/v1"));
    TEST_CHECK(valid("http://example.com:65535/v1"));
    TEST_CHECK(valid("http://example.com:1/v1"));
    TEST_CHECK(valid("  https://api.example.com/v1  "));
    TEST_CHECK(valid("https://api.example.com/v1\n"));
    TEST_CHECK(!valid("http://"));
    TEST_CHECK(!valid("https:///v1"));
    TEST_CHECK(!valid("http://:8080/v1"));
    TEST_CHECK(!valid("http://[::1/v1"));
    TEST_CHECK(!valid("http://[::1]x/v1"));
    TEST_CHECK(!valid("http://[::1]:/v1"));
    TEST_CHECK(!valid("http://example.com:/v1"));
    TEST_CHECK(!valid("http://example.com:0/v1"));
    TEST_CHECK(!valid("http://example.com:65536/v1"));
    TEST_CHECK(!valid("http://example.com:999999/v1"));
    TEST_CHECK(!valid("http://example.com:abc/v1"));
    TEST_CHECK(!valid("http://exa mple.com/v1"));
    TEST_CHECK(!valid("http://exa\nmple.com/v1"));
    TEST_CHECK(valid("https://api.example.com/v1", "  sk-ok  "));
    TEST_CHECK(!valid("https://api.example.com/v1", "sk ok"));
    TEST_CHECK(!valid("https://api.example.com/v1", "sk\tok"));
    TEST_CHECK(!valid("https://api.example.com/v1", "sk\nok"));
    TEST_CHECK(valid("https://api.example.com/v1", "密钥-123"));
    TEST_CHECK(!valid("https://api.example.com/v1", ""));
    TEST_CHECK(!valid("https://api.example.com/v1", "sk-ok", ""));
    TEST_CHECK(valid("https://api.example.com/v1", "sk-ok", "deepseek/deepseek-v4.1-flash"));
    TEST_CHECK(valid("https://api.example.com/v1", "sk-ok", "模型-1"));
    TEST_CHECK(!valid("https://api.example.com/v1", "sk-ok", "bad model"));
    TEST_CHECK(!valid("https://api.example.com/v1", "sk-ok", "bad\tmodel"));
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

  void testFillThenAddProfile() {
    const std::string content = R"(
[ai]
enabled = true
active = "profile"
[[ai.profiles]]
name = "profile"
base_url = "https://old.example/v1"
api_key = "sk-old"
model = "old-model"
timeout_seconds = 60
)";
    Fixture fixture;
    fixture.write(content);
    const auto parsed = parseAiConfig(content);
    TEST_CHECK(parsed.has_value());
    AiConfig config = *parsed;
    const auto base = config.currentProfile();

    // Settings order: fill base URL, API key and model first (committed into the active profile), then "+".
    config.baseUrl = "https://api.tokenrouter.com/v1";
    config.apiKey = "sk-new";
    config.model = "deepseek/deepseek-v4.1-flash";
    config.timeoutSeconds = 120;
    config.syncActiveProfile();
    const std::string added = config.addProfileKeepingBase(base);
    TEST_CHECK(added == "profile-2");
    TEST_CHECK(config.activeProfileName() == "profile-2");
    TEST_CHECK(config.profiles.size() == 2);
    // The previous profile keeps its old values; the new one holds the filled values.
    TEST_CHECK(config.profiles[0].name == "profile");
    TEST_CHECK(config.profiles[0].baseUrl == "https://old.example/v1");
    TEST_CHECK(config.profiles[0].apiKey == "sk-old");
    TEST_CHECK(config.profiles[0].model == "old-model");
    TEST_CHECK(config.profiles[0].timeoutSeconds == 60);
    TEST_CHECK(config.profiles[1].name == "profile-2");
    TEST_CHECK(config.profiles[1].baseUrl == "https://api.tokenrouter.com/v1");
    TEST_CHECK(config.profiles[1].apiKey == "sk-new");
    TEST_CHECK(config.profiles[1].model == "deepseek/deepseek-v4.1-flash");
    TEST_CHECK(config.profiles[1].timeoutSeconds == 120);
    TEST_CHECK(config.model == "deepseek/deepseek-v4.1-flash");
    TEST_CHECK(config.baseUrl == "https://api.tokenrouter.com/v1");
    TEST_CHECK(config.apiKey == "sk-new");

    // Persisted values survive a save/reload round trip.
    const auto saved = luciole::ai::saveAiConfig(config, fixture.directory / "config.toml");
    TEST_CHECK(saved.has_value());
    std::ifstream input(fixture.directory / "config.toml", std::ios::binary);
    const std::string written((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    const auto reloaded = parseAiConfig(written);
    TEST_CHECK(reloaded.has_value());
    TEST_CHECK(reloaded->profiles.size() == 2);
    TEST_CHECK(reloaded->activeProfileName() == "profile-2");
    TEST_CHECK(reloaded->profiles[0].model == "old-model");
    TEST_CHECK(reloaded->profiles[1].model == "deepseek/deepseek-v4.1-flash");
    TEST_CHECK(reloaded->profiles[1].apiKey == "sk-new");
    TEST_CHECK(reloaded->profiles[1].baseUrl == "https://api.tokenrouter.com/v1");

    // Validation: empty fields and malformed values are rejected.
    TEST_CHECK(luciole::ai::validateAiProfileForSaving(config.currentProfile()).empty());
    auto candidate = config.currentProfile();
    candidate.baseUrl.clear();
    TEST_CHECK(!luciole::ai::validateAiProfileForSaving(candidate).empty());
    candidate.baseUrl = "ftp://example.com/v1";
    TEST_CHECK(!luciole::ai::validateAiProfileForSaving(candidate).empty());
    candidate.baseUrl = "https://example.com/v1";
    candidate.baseUrl += " with space";
    TEST_CHECK(!luciole::ai::validateAiProfileForSaving(candidate).empty());
    candidate.baseUrl = "http://127.0.0.1:11434/v1";
    TEST_CHECK(luciole::ai::validateAiProfileForSaving(candidate).empty());
    candidate.apiKey.clear();
    TEST_CHECK(!luciole::ai::validateAiProfileForSaving(candidate).empty());
    candidate.apiKey = "sk bad";
    TEST_CHECK(!luciole::ai::validateAiProfileForSaving(candidate).empty());
    candidate.apiKey = "sk-ok";
    candidate.model.clear();
    TEST_CHECK(!luciole::ai::validateAiProfileForSaving(candidate).empty());
    candidate.model = "bad model";
    TEST_CHECK(!luciole::ai::validateAiProfileForSaving(candidate).empty());
    candidate.model = "deepseek/deepseek-v4.1-flash";
    TEST_CHECK(luciole::ai::validateAiProfileForSaving(candidate).empty());
  }

  void testSerializeAndSave() {
    AiConfig config;
    config.enabled = true;
    config.baseUrl = "https://example.com/v1";
    config.apiKey = "secret\"key";
    config.model = "m1";
    config.timeoutSeconds = 90;

    const auto block = luciole::ai::serializeAiConfig(config);
    TEST_CHECK(!block.contains("api_key_env"));
    TEST_CHECK(!block.contains("default_language"));
    TEST_CHECK(!block.contains("temperature"));
    TEST_CHECK(!block.contains("network_access"));
    TEST_CHECK(!block.contains("allow_shell"));
    TEST_CHECK(!block.contains("allowed_commands"));
    TEST_CHECK(!block.contains("forbidden_patterns"));
    TEST_CHECK(!block.contains("forbidden_commands"));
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
    testMultipleProfiles();
    testProfileEdgeCases();
    testReplaceSectionEdges();
    testValidationEdges();
    testInvalidToml();
    testServiceReloadAndErrors();
    testFillThenAddProfile();
    testSerializeAndSave();
    std::println("ai config checks passed");
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "ai config test: {}", error.what());
    return 1;
  }
}
