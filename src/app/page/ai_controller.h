#pragma once

#include "ai/ai_chat.h"
#include "ai/ai_client.h"
#include "ai/ai_config.h"
#include "ai/ai_executor.h"
#include "ai/ai_types.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

class AiPanelDialog;
class PageContext;

// Drives the AI chat assistant for one browser page: config hot reload, chat dialog, async model requests,
// read/write file actions, script safety review, dry-run, confirmed execution and the multi-step tool loop.
class AiController {
public:
  explicit AiController(PageContext& page);
  ~AiController();

  bool enabled() const noexcept { return m_config.config().enabled; }
  // The active configuration, as read from config.toml (and hot reloaded).
  const luciole::ai::AiConfig& config() const noexcept { return m_config.config(); }
  // Writes config.toml from Settings and reloads the active configuration. `error` is set on failure.
  bool saveConfig(const luciole::ai::AiConfig& config, std::string& error);
  // Opens the chat panel with an optional prefilled message (from the AI menu presets).
  void open(const std::string& instruction = {});

private:
  void onConfigChanged();
  void send(const std::string& text);
  void stop();
  void requestStep();
  void handleResponse(const std::string& raw);
  void handleAction(const luciole::ai::AiAction& action, const std::string& raw);
  void handleScript(const luciole::ai::AiAction& action, const std::string& raw);
  void executeScript(bool dryRun);
  void confirmExecution();
  void cancelExecution();
  void appendToolResult(const std::string& text);
  void finishTurn();
  void setBusy(bool busy, std::string_view hint = {});
  void updateDialogForConfig();
  void layoutPopup();

  PageContext& m_page;
  luciole::ai::AiConfigService m_config;
  std::shared_ptr<int> m_lifetime = std::make_shared<int>(0);
  AiPanelDialog* m_dialog = nullptr;
  std::shared_ptr<luciole::ai::AiRequestHandle> m_request;
  std::shared_ptr<luciole::ai::AiExecutionHandle> m_execution;
  luciole::ai::AiRequestContext m_context;
  std::vector<luciole::ai::AiMessage> m_history;
  std::optional<luciole::ai::AiAction> m_pendingScript;
  luciole::ai::AiAction m_activeScript;
  std::uint64_t m_generation = 0;
  int m_steps = 0;
  bool m_busy = false;
};
