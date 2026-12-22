#include "ai/ai_config.h"

#include "config/toml_decoder.h"
#include "fs/atomic_file.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <format>
#include <optional>
#include <sstream>
#include <string>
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

    void readInt(const toml::table& table, std::string_view key, int& target, int minimum, int maximum) {
      if (const auto* node = table.get(key)) {
        if (const auto value = node->value<std::int64_t>()) {
          target = static_cast<int>(std::clamp<std::int64_t>(*value, minimum, maximum));
        }
      }
    }

    void readStringArray(const toml::table& table, std::string_view key, std::vector<std::string>& target) {
      const auto* node = table.get(key);
      if (node == nullptr) {
        return;
      }
      const auto* array = node->as_array();
      if (array == nullptr) {
        return;
      }
      std::vector<std::string> values;
      values.reserve(array->size());
      for (const auto& item : *array) {
        if (const auto value = item.value<std::string>()) {
          if (!value->empty()) {
            values.push_back(*value);
          }
        }
      }
      target = std::move(values);
    }
  } // namespace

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
    readInt(*table, "timeout_seconds", config.timeoutSeconds, 1, 3600);

    const toml::table* safety = table;
    if (const auto* safetyNode = table->get("safety")) {
      if (const auto* safetyTable = safetyNode->as_table()) {
        safety = safetyTable;
      }
    }
    readBool(*safety, "require_confirmation", config.requireConfirmation);
    if (safety != table) {
      readStringArray(*safety, "forbidden_commands", config.forbiddenCommands);
    } else {
      // Also accept the array directly under [ai], which older hand-written configs used.
      readStringArray(*table, "forbidden_commands", config.forbiddenCommands);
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
    ai.insert_or_assign("provider", config.provider);
    ai.insert_or_assign("base_url", config.baseUrl);
    if (!config.apiKey.empty()) {
      ai.insert_or_assign("api_key", config.apiKey);
    }
    ai.insert_or_assign("model", config.model);
    ai.insert_or_assign("timeout_seconds", static_cast<std::int64_t>(config.timeoutSeconds));

    toml::table safety;
    safety.insert_or_assign("require_confirmation", config.requireConfirmation);
    toml::array commands;
    for (const auto& command : config.forbiddenCommands) {
      commands.push_back(command);
    }
    safety.insert_or_assign("forbidden_commands", std::move(commands));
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
    return {};
  }

} // namespace luciole::ai
