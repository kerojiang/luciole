#pragma once

#include "ai/ai_types.h"
#include "config/settings.h"

#include <expected>
#include <filesystem>
#include <functional>
#include <gio/gio.h>
#include <string>
#include <string_view>

namespace luciole::ai {

  // Display text of a profile ("name · 后端：OpenAI 兼容 · 模型：model") used by the panel and settings selectors.
  // The profile name keeps copies added with the "+" button distinguishable in both dropdowns.
  std::string profileDisplayText(const AiProfile& profile);

  // Checks a profile's user-entered fields before settings are saved: address, API key and model must
  // be filled, the address must be an http(s) URL, and key/model must not contain whitespace or control
  // characters. Returns a localized error message, or "" when the profile is complete and well-formed.
  std::string validateAiProfileForSaving(const AiProfile& profile);

  // Parses the [ai] and [ai.safety] tables. Missing fields keep their defaults; wrong types are reported.
  std::expected<AiConfig, std::string>
  parseAiConfig(std::string_view text, const std::string& sourceName = "config.toml");

  // Serializes `config` as the [ai] and [ai.safety] tables of config.toml.
  std::string serializeAiConfig(const AiConfig& config);
  // Replaces the [ai] / [ai.safety] tables (and top-level ai.* keys) in `existing`, keeping every other section intact.
  std::string replaceAiConfigSections(std::string_view existing, std::string_view block);
  // Atomically writes the [ai] tables to configFile, preserving unrelated sections. Returns an error on failure.
  std::expected<void, std::string> saveAiConfig(const AiConfig& config, const std::filesystem::path& configFile);

  // Reads [ai] from ConfigPaths::base (config.toml), caches it and watches the file for hot reloads on the
  // main context. A broken reload keeps the last good configuration and exposes the error via loadError().
  class AiConfigService {
  public:
    explicit AiConfigService(ConfigPaths paths = ConfigPaths::fromEnvironment());
    ~AiConfigService();
    AiConfigService(const AiConfigService&) = delete;
    AiConfigService& operator=(const AiConfigService&) = delete;

    const AiConfig& config() const noexcept { return m_config; }
    const std::string& loadError() const noexcept { return m_error; }
    const ConfigPaths& paths() const noexcept { return m_paths; }

    // Re-reads config.toml now. Returns false when the file could not be parsed; the old config stays active.
    bool reload();

    // Called on the main context after a successful reload or a changed load error.
    void setChangedCallback(std::function<void()> callback) { m_changed = std::move(callback); }

  private:
    void startWatching();
    void stopWatching();
    void scheduleReload();
    static void
    onMonitorChanged(GFileMonitor* monitor, GFile* file, GFile* other, GFileMonitorEvent event, gpointer data);
    static gboolean onReloadTimeout(gpointer data);

    ConfigPaths m_paths;
    AiConfig m_config;
    std::string m_error;
    std::function<void()> m_changed;
    GFileMonitor* m_monitor = nullptr;
    gulong m_monitorHandler = 0;
    guint m_reloadTimeout = 0;
  };

} // namespace luciole::ai
