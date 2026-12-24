#include "ai/ai_config.h"
#include "test_check.h"

#include <algorithm>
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
)");
    TEST_CHECK(config.has_value());
    TEST_CHECK(config->enabled);
    TEST_CHECK(config->provider == "openai-compatible");
    TEST_CHECK(config->baseUrl == "https://openrouter.ai/api/v1/chat/completions");
    TEST_CHECK(config->apiKey == "inline-key");
    TEST_CHECK(config->model == "vendor/model:free");
  }

  void testLegacyTimeoutAndUnknownKeysAreIgnored() {
    const auto config = parseAiConfig(R"(
[ai]
timeout_seconds = 99999
working_dir_scope = "home"
)");
    TEST_CHECK(config.has_value());
    TEST_CHECK(config->model.empty());
    const auto serialized = luciole::ai::serializeAiConfig(*config);
    TEST_CHECK(!serialized.contains("timeout_seconds"));
    TEST_CHECK(!serialized.contains("working_dir_scope"));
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
)");
    TEST_CHECK(config.has_value());
    TEST_CHECK(config->profiles.size() == 2);
    TEST_CHECK(config->activeProfile == "deepseek");
    TEST_CHECK(config->model == "deepseek-chat");
    TEST_CHECK(config->baseUrl == "https://api.deepseek.com/v1");
    TEST_CHECK(config->apiKey == "sk-test");

    // Switching mirrors the profile into the flat fields.
    AiConfig switched = *config;
    TEST_CHECK(switched.selectProfile("local"));
    TEST_CHECK(switched.model == "qwen2.5");
    TEST_CHECK(switched.baseUrl == "http://127.0.0.1:11434/v1");
    TEST_CHECK(switched.apiKey.empty());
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

    // Web search provider defaults to auto, accepts known values and normalizes unknown ones.
    TEST_CHECK(config->webSearchProvider == "auto");
    const auto bingConfig = parseAiConfig("[ai]\nweb_search_provider = \"bing\"\n");
    TEST_CHECK(bingConfig.has_value());
    TEST_CHECK(bingConfig->webSearchProvider == "bing");
    const auto roundTrip = parseAiConfig(luciole::ai::serializeAiConfig(*bingConfig));
    TEST_CHECK(roundTrip.has_value());
    TEST_CHECK(roundTrip->webSearchProvider == "bing");
    const auto unknownProvider = parseAiConfig("[ai]\nweb_search_provider = \"other\"\n");
    TEST_CHECK(unknownProvider.has_value());
    TEST_CHECK(unknownProvider->webSearchProvider == "auto");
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
        {.name = "a", .provider = "openai-compatible", .baseUrl = "http://a/v1", .apiKey = {}, .model = "ma"},
        {.name = "b", .provider = "openai-compatible", .baseUrl = "http://b/v1", .apiKey = {}, .model = "mb"},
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
         .model = "m\\1\n"},
        {.name = "p2", .provider = "openai-compatible", .baseUrl = "http://y/v1", .apiKey = {}, .model = "model-二"},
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
      return luciole::ai::validateAiProfileForSaving(
                 {.name = "p", .provider = "openai-compatible", .baseUrl = url, .apiKey = key, .model = model}
      )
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
    TEST_CHECK(config.profiles[1].name == "profile-2");
    TEST_CHECK(config.profiles[1].baseUrl == "https://api.tokenrouter.com/v1");
    TEST_CHECK(config.profiles[1].apiKey == "sk-new");
    TEST_CHECK(config.profiles[1].model == "deepseek/deepseek-v4.1-flash");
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

  void testToolModeAndSafety() {
    const auto defaults = parseAiConfig("");
    TEST_CHECK(defaults.has_value());
    TEST_CHECK(defaults->toolMode == "prompt");
    TEST_CHECK(defaults->contextBudgetTokens == 24000);
    TEST_CHECK(defaults->safety.requireConfirmation);
    TEST_CHECK(defaults->safety.sandbox);
    TEST_CHECK(std::ranges::find(defaults->safety.blockedCommands, "sudo") != defaults->safety.blockedCommands.end());
    TEST_CHECK(std::ranges::find(defaults->safety.blockedCommands, "mkfs*") != defaults->safety.blockedCommands.end());

    const auto config = parseAiConfig(R"(
[ai]
enabled = true
tool_mode = "native"
context_budget = 50000

[ai.safety]
require_confirmation = false
sandbox = false
blocked_commands = ["sudo", "rm*", "CustomCmd"]
)");
    TEST_CHECK(config.has_value());
    TEST_CHECK(config->toolMode == "native");
    TEST_CHECK(config->contextBudgetTokens == 50000);
    TEST_CHECK(!config->safety.requireConfirmation);
    TEST_CHECK(!config->safety.sandbox);
    TEST_CHECK((config->safety.blockedCommands == std::vector<std::string>{"sudo", "rm*", "CustomCmd"}));

    const std::string block = luciole::ai::serializeAiConfig(*config);
    TEST_CHECK(block.contains("[ai.safety]"));
    TEST_CHECK(block.contains("tool_mode = \"native\""));
    TEST_CHECK(block.contains("context_budget = 50000"));
    TEST_CHECK(block.contains("blocked_commands"));
    const auto reparsed = parseAiConfig(block);
    TEST_CHECK(reparsed.has_value());
    TEST_CHECK(*reparsed == *config);

    // Unknown tool modes fall back to "prompt" and the budget is clamped to the supported range.
    const auto fallbackMode = parseAiConfig("[ai]\ntool_mode = \"weird\"\ncontext_budget = 5\n");
    TEST_CHECK(fallbackMode.has_value());
    TEST_CHECK(fallbackMode->toolMode == "prompt");
    TEST_CHECK(fallbackMode->contextBudgetTokens == 2000);
    const auto hugeBudget = parseAiConfig("[ai]\ncontext_budget = 999999\n");
    TEST_CHECK(hugeBudget.has_value());
    TEST_CHECK(hugeBudget->contextBudgetTokens == 200000);
    AiConfig clamped;
    clamped.contextBudgetTokens = 1;
    const auto clampedBlock = luciole::ai::serializeAiConfig(clamped);
    TEST_CHECK(clampedBlock.contains("context_budget = 2000"));
    const auto clampedReparsed = parseAiConfig(clampedBlock);
    TEST_CHECK(clampedReparsed.has_value());
    TEST_CHECK(clampedReparsed->contextBudgetTokens == 2000);

    // Wrongly typed safety values keep their defaults instead of failing the whole file.
    const auto wrongTypes = parseAiConfig(R"(
[ai]
tool_mode = 5
context_budget = "big"

[ai.safety]
require_confirmation = "yes"
sandbox = 1
blocked_commands = "sudo"
)");
    TEST_CHECK(wrongTypes.has_value());
    TEST_CHECK(wrongTypes->toolMode == "prompt");
    TEST_CHECK(wrongTypes->contextBudgetTokens == 24000);
    TEST_CHECK(wrongTypes->safety.requireConfirmation);
    TEST_CHECK(wrongTypes->safety.sandbox);
    TEST_CHECK(wrongTypes->safety.blockedCommands == defaults->safety.blockedCommands);

    // An empty blocked list is preserved and round-trips.
    AiConfig noBlocked;
    noBlocked.safety.blockedCommands.clear();
    const auto noBlockedBlock = luciole::ai::serializeAiConfig(noBlocked);
    const auto noBlockedParsed = parseAiConfig(noBlockedBlock);
    TEST_CHECK(noBlockedParsed.has_value());
    TEST_CHECK(noBlockedParsed->safety.blockedCommands.empty());
    TEST_CHECK(*noBlockedParsed == noBlocked);
  }

  void testSerializeAndSave() {
    AiConfig config;
    config.enabled = true;
    config.baseUrl = "https://example.com/v1";
    config.apiKey = "secret\"key";
    config.model = "m1";

    const auto block = luciole::ai::serializeAiConfig(config);
    TEST_CHECK(!block.contains("api_key_env"));
    TEST_CHECK(!block.contains("default_language"));
    TEST_CHECK(!block.contains("temperature"));
    TEST_CHECK(!block.contains("timeout_seconds"));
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
  void testProfileTuningFields() {
    AiConfig config;
    config.enabled = true;
    config.baseUrl = "https://example.com/v1";
    config.apiKey = "secret";
    config.model = "m1";
    config.temperature = 0.7;
    config.maxTokens = 2048;
    config.systemPrompt = "Always cite file paths.";
    config.headers = "X-Request-Source: Luciole\nX-Trace-Id: 42";
    config.ensureProfiles();
    TEST_CHECK(config.profiles.front().temperature == 0.7);
    TEST_CHECK(config.profiles.front().maxTokens == 2048);
    TEST_CHECK(config.profiles.front().systemPrompt == "Always cite file paths.");
    TEST_CHECK(config.profiles.front().headers == "X-Request-Source: Luciole\nX-Trace-Id: 42");

    const auto block = luciole::ai::serializeAiConfig(config);
    const auto parsed = parseAiConfig(block);
    TEST_CHECK(parsed.has_value());
    TEST_CHECK(*parsed == config);
    TEST_CHECK(parsed->currentProfile().temperature == 0.7);
    TEST_CHECK(parsed->currentProfile().maxTokens == 2048);
    TEST_CHECK(parsed->currentProfile().systemPrompt == "Always cite file paths.");
    TEST_CHECK(parsed->currentProfile().headers == "X-Request-Source: Luciole\nX-Trace-Id: 42");

    Fixture fixture;
    const auto saved = luciole::ai::saveAiConfig(config, fixture.directory / "config.toml");
    TEST_CHECK(saved.has_value());
    const auto perms = std::filesystem::status(fixture.directory / "config.toml").permissions();
    TEST_CHECK(perms == (std::filesystem::perms::owner_read | std::filesystem::perms::owner_write));
  }
} // namespace

int main() {
  try {
    testDefaults();
    testFullConfig();
    testLegacyTimeoutAndUnknownKeysAreIgnored();
    testMultipleProfiles();
    testProfileEdgeCases();
    testReplaceSectionEdges();
    testValidationEdges();
    testInvalidToml();
    testServiceReloadAndErrors();
    testFillThenAddProfile();
    testToolModeAndSafety();
    testSerializeAndSave();
    testProfileTuningFields();
    std::println("ai config checks passed");
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "ai config test: {}", error.what());
    return 1;
  }
}
