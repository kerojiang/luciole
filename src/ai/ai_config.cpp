#include "ai/ai_config.h"

#include "config/toml_decoder.h"
#include "fs/atomic_file.h"
#include "i18n/i18n.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <format>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <utility>
#include <vector>

namespace luciole::ai {
  namespace {
    std::string_view trimView(std::string_view text) {
      while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
        text.remove_prefix(1);
      }
      while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) {
        text.remove_suffix(1);
      }
      return text;
    }

    bool isAiTableHeader(std::string_view line) {
      if (line.size() < 3 || line.front() != '[') {
        return false;
      }
      std::string_view name;
      if (line.starts_with("[[")) {
        const auto close = line.find("]]");
        if (close == std::string_view::npos) {
          return false;
        }
        name = trimView(line.substr(2, close - 2));
      } else {
        const auto close = line.find(']');
        if (close == std::string_view::npos) {
          return false;
        }
        name = trimView(line.substr(1, close - 1));
      }
      return name == "ai" || name.starts_with("ai.");
    }

    bool isAiTopLevelAssignment(std::string_view line) {
      if (!line.starts_with("ai")) {
        return false;
      }
      std::size_t index = 2;
      while (index < line.size() && (line[index] == ' ' || line[index] == '\t')) {
        ++index;
      }
      return index < line.size() && (line[index] == '.' || line[index] == '=');
    }
    void readString(const toml::table& table, std::string_view key, std::string& target) {
      if (const auto* node = table.get(key)) {
        if (const auto value = node->value<std::string>()) {
          target = *value;
        }
      }
    }

    void readBool(const toml::table& table, std::string_view key, bool& target) {
      if (const auto* node = table.get(key)) {
        if (const auto value = node->value<bool>()) {
          target = *value;
        }
      }
    }

    void readStringArray(const toml::table& table, std::string_view key, std::vector<std::string>& target) {
      if (const auto* node = table.get(key)) {
        if (const auto* array = node->as_array()) {
          std::vector<std::string> values;
          for (const auto& item : *array) {
            if (const auto value = item.value<std::string>()) {
              values.push_back(*value);
            }
          }
          target = std::move(values);
        }
      }
    }

    void readInt(const toml::table& table, std::string_view key, int& target) {
      if (const auto* node = table.get(key)) {
        if (const auto value = node->value<std::int64_t>()) {
          target = static_cast<int>(*value);
        }
      }
    }

    void readDouble(const toml::table& table, std::string_view key, double& target) {
      if (const auto* node = table.get(key)) {
        if (const auto value = node->value<double>()) {
          target = *value;
        }
      }
    }

    std::string uniqueProfileName(std::string base, const std::vector<AiProfile>& profiles) {
      if (base.empty()) {
        base = "profile";
      }
      const auto taken = [&profiles](const std::string& candidate) {
        return std::ranges::any_of(profiles, [&candidate](const AiProfile& profile) {
          return profile.name == candidate;
        });
      };
      if (!taken(base)) {
        return base;
      }
      for (std::size_t suffix = 2;; ++suffix) {
        std::string candidate = base + "-" + std::to_string(suffix);
        if (!taken(candidate)) {
          return candidate;
        }
      }
    }

    void readProfileFields(const toml::table& table, AiProfile& profile) {
      readString(table, "provider", profile.provider);
      readString(table, "base_url", profile.baseUrl);
      readString(table, "api_key", profile.apiKey);
      readString(table, "model", profile.model);
      readDouble(table, "temperature", profile.temperature);
      readInt(table, "max_tokens", profile.maxTokens);
      readString(table, "system_prompt", profile.systemPrompt);
      readString(table, "headers", profile.headers);
      profile.temperature = std::clamp(profile.temperature, 0.0, 2.0);
      profile.maxTokens = std::clamp(profile.maxTokens, 0, 200000);
    }

  } // namespace

  std::string profileDisplayText(const AiProfile& profile) {
    const std::string providerText =
        profile.provider == "openai-compatible" ? i18n::tr("settings.ai.provider.openai-compatible") : profile.provider;
    const std::string modelText = profile.model.empty() ? i18n::tr("ai.chat.model-unset") : profile.model;
    const std::string info = i18n::tr("ai.chat.backend-info", "provider", providerText, "model", modelText);
    return profile.name.empty() ? info : i18n::tr("ai.chat.profile-labeled", "name", profile.name, "info", info);
  }

  std::string validateAiProfileForSaving(const AiProfile& profile) {
    const auto hasWhitespaceOrControl = [](std::string_view text) {
      return std::ranges::any_of(text, [](char c) {
        return std::isspace(static_cast<unsigned char>(c)) != 0 || std::iscntrl(static_cast<unsigned char>(c)) != 0;
      });
    };
    const auto startsWithIgnoreCase = [](std::string_view text, std::string_view prefix) {
      if (text.size() < prefix.size()) {
        return false;
      }
      for (std::size_t index = 0; index < prefix.size(); ++index) {
        if (std::tolower(static_cast<unsigned char>(text[index]))
            != std::tolower(static_cast<unsigned char>(prefix[index]))) {
          return false;
        }
      }
      return true;
    };
    const auto isHttpUrl = [&hasWhitespaceOrControl, &startsWithIgnoreCase](std::string_view url) {
      std::string_view rest;
      if (startsWithIgnoreCase(url, "http://")) {
        rest = url.substr(7);
      } else if (startsWithIgnoreCase(url, "https://")) {
        rest = url.substr(8);
      } else {
        return false;
      }
      if (rest.empty() || hasWhitespaceOrControl(url)) {
        return false;
      }
      const auto hostEnd = rest.find_first_of("/?#");
      std::string_view authority = hostEnd == std::string_view::npos ? rest : rest.substr(0, hostEnd);
      if (const auto at = authority.rfind('@'); at != std::string_view::npos) {
        authority.remove_prefix(at + 1);
      }
      if (authority.empty()) {
        return false;
      }
      std::string_view host;
      std::string_view port;
      if (authority.front() == '[') {
        // Bracketed IPv4/IPv6 literal, optionally followed by ":port".
        const auto close = authority.find(']');
        if (close == std::string_view::npos || close <= 1) {
          return false;
        }
        host = authority.substr(0, close + 1);
        if (close + 1 < authority.size()) {
          if (authority[close + 1] != ':') {
            return false;
          }
          port = authority.substr(close + 2);
        }
      } else {
        const auto colon = authority.find(':');
        if (colon != std::string_view::npos) {
          host = authority.substr(0, colon);
          port = authority.substr(colon + 1);
        } else {
          host = authority;
        }
      }
      if (host.empty()) {
        return false;
      }
      if (!port.empty() || authority.ends_with(':')) {
        if (port.empty() || port.size() > 5 || !std::ranges::all_of(port, [](char c) {
              return std::isdigit(static_cast<unsigned char>(c)) != 0;
            })) {
          return false;
        }
        int portNumber = 0;
        for (const char c : port) {
          portNumber = portNumber * 10 + (c - '0');
        }
        if (portNumber < 1 || portNumber > 65535) {
          return false;
        }
      }
      return true;
    };
    const std::string baseUrl = std::string(trimView(profile.baseUrl));
    if (baseUrl.empty()) {
      return i18n::tr("settings.ai.error.base-url");
    }
    if (!isHttpUrl(baseUrl)) {
      return i18n::tr("settings.ai.error.base-url-format");
    }
    const std::string apiKey = std::string(trimView(profile.apiKey));
    if (apiKey.empty()) {
      return i18n::tr("settings.ai.error.api-key");
    }
    if (hasWhitespaceOrControl(apiKey)) {
      return i18n::tr("settings.ai.error.api-key-format");
    }
    const std::string model = std::string(trimView(profile.model));
    if (model.empty()) {
      return i18n::tr("settings.ai.error.model");
    }
    if (hasWhitespaceOrControl(model)) {
      return i18n::tr("settings.ai.error.model-format");
    }
    return {};
  }

  std::vector<AiProfile> AiConfig::profileList() const {
    if (!profiles.empty()) {
      return profiles;
    }
    return {AiProfile{
        .name = "profile",
        .provider = provider,
        .baseUrl = baseUrl,
        .apiKey = apiKey,
        .model = model,
        .temperature = temperature,
        .maxTokens = maxTokens,
        .systemPrompt = systemPrompt,
        .headers = headers,
    }};
  }

  AiProfile AiConfig::currentProfile() const {
    return AiProfile{
        .name = activeProfileName(),
        .provider = provider,
        .baseUrl = baseUrl,
        .apiKey = apiKey,
        .model = model,
        .temperature = temperature,
        .maxTokens = maxTokens,
        .systemPrompt = systemPrompt,
        .headers = headers,
    };
  }

  std::string AiConfig::activeProfileName() const {
    const auto list = profileList();
    const auto matches = [this](const AiProfile& profile) { return profile.name == activeProfile; };
    if (profiles.empty()) {
      return list.empty() ? std::string("profile") : list.front().name;
    }
    if (const auto it = std::ranges::find_if(profiles, matches); it != profiles.end()) {
      return it->name;
    }
    return list.empty() ? std::string("profile") : list.front().name;
  }

  bool AiConfig::selectProfile(std::string_view name) {
    if (profiles.empty()) {
      return name == "profile";
    }
    const auto it = std::ranges::find_if(profiles, [name](const AiProfile& profile) { return profile.name == name; });
    if (it == profiles.end()) {
      return false;
    }
    activeProfile = it->name;
    provider = it->provider;
    baseUrl = it->baseUrl;
    apiKey = it->apiKey;
    model = it->model;
    temperature = it->temperature;
    maxTokens = it->maxTokens;
    systemPrompt = it->systemPrompt;
    headers = it->headers;
    return true;
  }

  void AiConfig::syncActiveProfile() {
    if (profiles.empty()) {
      return;
    }
    const auto it =
        std::ranges::find_if(profiles, [this](const AiProfile& profile) { return profile.name == activeProfile; });
    if (it == profiles.end()) {
      return;
    }
    it->provider = provider;
    it->baseUrl = baseUrl;
    it->apiKey = apiKey;
    it->model = model;
    it->temperature = temperature;
    it->maxTokens = maxTokens;
    it->systemPrompt = systemPrompt;
    it->headers = headers;
  }

  void AiConfig::ensureProfiles() {
    if (!profiles.empty()) {
      return;
    }
    profiles.push_back(
        AiProfile{
            .name = "profile",
            .provider = provider,
            .baseUrl = baseUrl,
            .apiKey = apiKey,
            .model = model,
            .temperature = temperature,
            .maxTokens = maxTokens,
            .systemPrompt = systemPrompt,
            .headers = headers,
        }
    );
    activeProfile = "profile";
  }

  std::string AiConfig::addProfile() {
    ensureProfiles();
    syncActiveProfile();
    // A copy of the active profile (address, API key, model): the new profile is selected
    // immediately, so editing the fields afterwards leaves the source profile untouched.
    AiProfile copy = currentProfile();
    copy.name = uniqueProfileName("profile", profiles);
    profiles.push_back(std::move(copy));
    activeProfile = profiles.back().name;
    return activeProfile;
  }

  std::string AiConfig::addProfileKeepingBase(const AiProfile& base) {
    const std::string added = addProfile();
    for (auto& profile : profiles) {
      if (profile.name == base.name) {
        profile.provider = base.provider;
        profile.baseUrl = base.baseUrl;
        profile.apiKey = base.apiKey;
        profile.model = base.model;
        profile.temperature = base.temperature;
        profile.maxTokens = base.maxTokens;
        profile.systemPrompt = base.systemPrompt;
        profile.headers = base.headers;
        break;
      }
    }
    return added;
  }

  bool AiConfig::removeActiveProfile() {
    if (profiles.size() <= 1) {
      return false;
    }
    const std::string active = activeProfileName();
    const auto it =
        std::ranges::find_if(profiles, [&active](const AiProfile& profile) { return profile.name == active; });
    if (it == profiles.end()) {
      return false;
    }
    // Keep the selection adjacent: prefer the next profile, fall back to the previous one
    // when the last profile was removed.
    const std::size_t removedIndex = static_cast<std::size_t>(it - profiles.begin());
    profiles.erase(it);
    const std::size_t nextIndex = removedIndex < profiles.size() ? removedIndex : profiles.size() - 1;
    (void)selectProfile(profiles[nextIndex].name);
    return true;
  }

  std::expected<AiConfig, std::string> parseAiConfig(std::string_view text, const std::string& sourceName) {
    const auto parsed = parseToml(text, std::filesystem::path(sourceName));
    if (!parsed) {
      std::string message;
      for (const auto& issue : parsed.error()) {
        if (!message.empty()) {
          message += "; ";
        }
        message += issue.format();
      }
      return std::unexpected(message.empty() ? "invalid TOML" : std::move(message));
    }
    AiConfig config;
    const auto* ai = parsed->get("ai");
    if (ai == nullptr) {
      return config;
    }
    const auto* table = ai->as_table();
    if (table == nullptr) {
      return std::unexpected("[ai] must be a table");
    }
    readBool(*table, "enabled", config.enabled);
    readString(*table, "provider", config.provider);
    readString(*table, "base_url", config.baseUrl);
    readString(*table, "api_key", config.apiKey);
    readString(*table, "model", config.model);
    readString(*table, "tool_mode", config.toolMode);
    if (config.toolMode != "native") {
      config.toolMode = "prompt";
    }
    readInt(*table, "context_budget", config.contextBudgetTokens);
    config.contextBudgetTokens = std::clamp(config.contextBudgetTokens, 2000, 200000);
    readDouble(*table, "temperature", config.temperature);
    readInt(*table, "max_tokens", config.maxTokens);
    readString(*table, "system_prompt", config.systemPrompt);
    readString(*table, "headers", config.headers);
    config.temperature = std::clamp(config.temperature, 0.0, 2.0);
    config.maxTokens = std::clamp(config.maxTokens, 0, 200000);
    readStringArray(*table, "knowledge_dirs", config.knowledgeDirs);
    readString(*table, "web_search_provider", config.webSearchProvider);
    if (config.webSearchProvider != "auto"
        && config.webSearchProvider != "bing"
        && config.webSearchProvider != "duckduckgo"
        && config.webSearchProvider != "off") {
      config.webSearchProvider = "auto";
    }
    if (const auto* safetyNode = table->get("safety")) {
      if (const auto* safety = safetyNode->as_table()) {
        readBool(*safety, "require_confirmation", config.safety.requireConfirmation);
        readBool(*safety, "sandbox", config.safety.sandbox);
        readStringArray(*safety, "blocked_commands", config.safety.blockedCommands);
      }
    }

    // Older versions named the first profile "default"; normalize it to the "profile" family so every
    // profile is named uniformly. Tracks old->new names to keep `active` pointing at the same entry.
    std::map<std::string, std::string> renamed;
    if (const auto* profilesNode = table->get("profiles")) {
      const auto addProfile = [&config, &renamed](AiProfile profile, const std::string& explicitName) {
        if (profile.name.empty()) {
          profile.name = explicitName;
        }
        const std::string original = profile.name;
        const bool legacyDefault = profile.name == "default";
        if (legacyDefault) {
          profile.name.clear();
        }
        profile.name = uniqueProfileName(profile.name, config.profiles);
        // Remember which final name each requested name resolved to. The first entry claiming a name
        // keeps it, so duplicates stay pointing at the original entry while a renamed explicit profile
        // (e.g. "profile" colliding with a legacy "default") still resolves from `active`.
        if (!original.empty()) {
          renamed.try_emplace(original, profile.name);
        }
        config.profiles.push_back(std::move(profile));
      };
      if (const auto* array = profilesNode->as_array()) {
        for (const auto& item : *array) {
          const auto* entry = item.as_table();
          if (entry == nullptr) {
            return std::unexpected("[ai.profiles] entries must be tables");
          }
          AiProfile profile;
          readString(*entry, "name", profile.name);
          readProfileFields(*entry, profile);
          addProfile(std::move(profile), "profile");
        }
      } else if (const auto* byName = profilesNode->as_table()) {
        // Also accept [ai.profiles.NAME] tables, keyed by profile name.
        for (const auto& [key, value] : *byName) {
          const auto* entry = value.as_table();
          if (entry == nullptr) {
            return std::unexpected("[ai.profiles] entries must be tables");
          }
          AiProfile profile;
          readProfileFields(*entry, profile);
          addProfile(std::move(profile), std::string(key.str()));
        }
      } else {
        return std::unexpected("[ai.profiles] must be an array of tables or a table");
      }
    }
    if (!config.profiles.empty()) {
      std::string active;
      readString(*table, "active", active);
      if (const auto it = renamed.find(active); it != renamed.end()) {
        active = it->second;
      }
      // The active profile supplies the flat fields; fall back to the first profile when it is missing/unknown.
      if (!config.selectProfile(active)) {
        (void)config.selectProfile(config.profiles.front().name);
      }
    }
    return config;
  }

  AiConfigService::AiConfigService(ConfigPaths paths) : m_paths(std::move(paths)) {
    (void)reload();
    startWatching();
  }

  AiConfigService::~AiConfigService() {
    m_changed = {};
    stopWatching();
  }

  bool AiConfigService::reload() {
    const AiConfig previous = m_config;
    const std::string previousError = m_error;
    const std::string path = m_paths.base.string();
    if (!g_file_test(path.c_str(), G_FILE_TEST_EXISTS)) {
      m_config = AiConfig{};
      m_error.clear();
      if (m_config != previous || !previousError.empty()) {
        if (m_changed) {
          m_changed();
        }
      }
      return true;
    }
    GError* raw = nullptr;
    gchar* contents = nullptr;
    gsize length = 0;
    if (!g_file_get_contents(path.c_str(), &contents, &length, &raw)) {
      m_error = raw != nullptr ? raw->message : "could not read config.toml";
      if (raw != nullptr) {
        g_error_free(raw);
      }
      if (m_error != previousError && m_changed) {
        m_changed();
      }
      return false;
    }
    std::string text(contents, length);
    g_free(contents);
    auto parsed = parseAiConfig(text, path);
    if (!parsed) {
      m_error = parsed.error();
      if (m_error != previousError && m_changed) {
        m_changed();
      }
      return false;
    }
    m_config = std::move(*parsed);
    m_error.clear();
    if (m_config != previous || m_error != previousError) {
      if (m_changed) {
        m_changed();
      }
    }
    return true;
  }

  void AiConfigService::startWatching() {
    if (m_monitor != nullptr) {
      return;
    }
    auto directory = m_paths.base.parent_path();
    if (directory.empty()) {
      directory = ".";
    }
    GFile* dir = g_file_new_for_path(directory.c_str());
    m_monitor = g_file_monitor_directory(dir, G_FILE_MONITOR_NONE, nullptr, nullptr);
    g_object_unref(dir);
    if (m_monitor == nullptr) {
      return;
    }
    m_monitorHandler = g_signal_connect(m_monitor, "changed", G_CALLBACK(&AiConfigService::onMonitorChanged), this);
  }

  void AiConfigService::stopWatching() {
    if (m_reloadTimeout != 0) {
      g_source_remove(m_reloadTimeout);
      m_reloadTimeout = 0;
    }
    if (m_monitor != nullptr) {
      if (m_monitorHandler != 0) {
        g_signal_handler_disconnect(m_monitor, m_monitorHandler);
        m_monitorHandler = 0;
      }
      g_file_monitor_cancel(m_monitor);
      g_object_unref(m_monitor);
      m_monitor = nullptr;
    }
  }

  void
  AiConfigService::onMonitorChanged(GFileMonitor*, GFile* file, GFile* other, GFileMonitorEvent event, gpointer data) {
    auto* self = static_cast<AiConfigService*>(data);
    if (self == nullptr) {
      return;
    }
    if (event == G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT
        || event == G_FILE_MONITOR_EVENT_DELETED
        || event == G_FILE_MONITOR_EVENT_CREATED
        || event == G_FILE_MONITOR_EVENT_MOVED_IN
        || event == G_FILE_MONITOR_EVENT_MOVED
        || event == G_FILE_MONITOR_EVENT_RENAMED) {
      const std::string target = self->m_paths.base.filename().string();
      const auto matches = [&target](GFile* candidate) {
        if (candidate == nullptr) {
          return false;
        }
        gchar* base = g_file_get_basename(candidate);
        const bool same = base != nullptr && target == base;
        g_free(base);
        return same;
      };
      if (matches(file) || matches(other)) {
        self->scheduleReload();
      }
    }
  }

  void AiConfigService::scheduleReload() {
    if (m_reloadTimeout != 0) {
      return;
    }
    m_reloadTimeout = g_timeout_add(150, &AiConfigService::onReloadTimeout, this);
  }

  gboolean AiConfigService::onReloadTimeout(gpointer data) {
    auto* self = static_cast<AiConfigService*>(data);
    self->m_reloadTimeout = 0;
    (void)self->reload();
    return G_SOURCE_REMOVE;
  }

  std::string serializeAiConfig(const AiConfig& config) {
    toml::table ai;
    ai.insert_or_assign("enabled", config.enabled);
    if (config.profiles.empty()) {
      ai.insert_or_assign("provider", config.provider);
      ai.insert_or_assign("base_url", config.baseUrl);
      if (!config.apiKey.empty()) {
        ai.insert_or_assign("api_key", config.apiKey);
      }
      ai.insert_or_assign("model", config.model);
      if (config.temperature > 0.0) {
        ai.insert_or_assign("temperature", config.temperature);
      }
      if (config.maxTokens > 0) {
        ai.insert_or_assign("max_tokens", config.maxTokens);
      }
      if (!config.systemPrompt.empty()) {
        ai.insert_or_assign("system_prompt", config.systemPrompt);
      }
      if (!config.headers.empty()) {
        ai.insert_or_assign("headers", config.headers);
      }
    } else {
      ai.insert_or_assign("active", config.activeProfileName());
      toml::array profiles;
      for (const auto& profile : config.profiles) {
        toml::table entry;
        entry.insert_or_assign("name", profile.name);
        entry.insert_or_assign("provider", profile.provider);
        entry.insert_or_assign("base_url", profile.baseUrl);
        if (!profile.apiKey.empty()) {
          entry.insert_or_assign("api_key", profile.apiKey);
        }
        entry.insert_or_assign("model", profile.model);
        if (profile.temperature > 0.0) {
          entry.insert_or_assign("temperature", profile.temperature);
        }
        if (profile.maxTokens > 0) {
          entry.insert_or_assign("max_tokens", profile.maxTokens);
        }
        if (!profile.systemPrompt.empty()) {
          entry.insert_or_assign("system_prompt", profile.systemPrompt);
        }
        if (!profile.headers.empty()) {
          entry.insert_or_assign("headers", profile.headers);
        }
        profiles.push_back(std::move(entry));
      }
      ai.insert_or_assign("profiles", std::move(profiles));
    }
    ai.insert_or_assign("tool_mode", config.toolMode == "native" ? "native" : "prompt");
    ai.insert_or_assign("context_budget", std::clamp(config.contextBudgetTokens, 2000, 200000));
    ai.insert_or_assign("web_search_provider", config.webSearchProvider);
    if (!config.knowledgeDirs.empty()) {
      toml::array dirs;
      for (const auto& dir : config.knowledgeDirs) {
        dirs.push_back(dir);
      }
      ai.insert_or_assign("knowledge_dirs", std::move(dirs));
    }

    toml::table safety;
    safety.insert_or_assign("require_confirmation", config.safety.requireConfirmation);
    safety.insert_or_assign("sandbox", config.safety.sandbox);
    toml::array blocked;
    for (const auto& command : config.safety.blockedCommands) {
      blocked.push_back(command);
    }
    safety.insert_or_assign("blocked_commands", std::move(blocked));
    ai.insert_or_assign("safety", std::move(safety));

    toml::table root;
    root.insert_or_assign("ai", std::move(ai));
    std::ostringstream output;
    output << toml::toml_formatter{
        root, toml::toml_formatter::default_flags & ~toml::format_flags::allow_literal_strings
    };
    return output.str();
  }

  std::string replaceAiConfigSections(std::string_view existing, std::string_view block) {
    std::string kept;
    kept.reserve(existing.size() + block.size() + 2);
    bool inAi = false;
    bool inTopLevel = true;
    std::size_t pos = 0;
    while (pos < existing.size()) {
      const std::size_t newline = existing.find('\n', pos);
      const std::size_t end = newline == std::string_view::npos ? existing.size() : newline;
      const std::string_view rawLine = existing.substr(pos, end - pos);
      const std::string_view line = trimView(rawLine);
      bool drop = false;
      if (!line.empty() && line.front() == '[') {
        inTopLevel = false;
        inAi = isAiTableHeader(line);
        drop = inAi;
      } else if (inAi) {
        drop = true;
      } else if (inTopLevel && isAiTopLevelAssignment(line)) {
        drop = true;
      }
      if (!drop) {
        kept.append(rawLine);
        if (newline != std::string_view::npos) {
          kept.push_back('\n');
        }
      }
      if (newline == std::string_view::npos) {
        break;
      }
      pos = newline + 1;
    }
    while (!kept.empty() && std::isspace(static_cast<unsigned char>(kept.back()))) {
      kept.pop_back();
    }
    if (!kept.empty()) {
      kept += "\n\n";
    }
    kept.append(block);
    if (!kept.empty() && kept.back() != '\n') {
      kept.push_back('\n');
    }
    return kept;
  }

  std::expected<void, std::string> saveAiConfig(const AiConfig& config, const std::filesystem::path& configFile) {
    const std::string block = serializeAiConfig(config);
    const auto result = luciole::updateTextFileAtomic(
        configFile,
        [&](const std::optional<std::string>& current) -> std::expected<std::optional<std::string>, std::string> {
          if (current) {
            try {
              const toml::table parsed = toml::parse(*current, configFile.string());
              (void)parsed;
            } catch (const toml::parse_error& error) {
              return std::unexpected(std::format("config.toml is not valid TOML: {}", error.description()));
            }
          }
          std::string next = replaceAiConfigSections(current.value_or(std::string{}), block);
          if (current && *current == next) {
            return std::nullopt;
          }
          return next;
        }
    );
    if (result.state == luciole::AtomicWriteState::NotCommitted) {
      return std::unexpected(result.error.empty() ? "could not write config.toml" : result.error);
    }
    // config.toml stores api_key in plaintext; restrict it to the owning user after every save.
    ::chmod(configFile.c_str(), 0600);
    return {};
  }

} // namespace luciole::ai
