#pragma once

#include "ai/ai_attachments.h"
#include "ai/ai_chat.h"
#include "ai/ai_client.h"
#include "ai/ai_config.h"
#include "ai/ai_executor.h"
#include "ai/ai_types.h"

#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

class AiPanelDialog;
class PageContext;

// Drives the AI chat assistant for one browser page: config hot reload, chat dialog, async model requests,
// ordered batch execution of actions, native file writes/deletions (OperationHub Undo/Redo), user-confirmed
// risky actions, risk-assessed bash/python script execution and the multi-step tool loop.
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
  // A risky action waiting for the user's explicit confirmation.
  struct PendingConfirmation {
    luciole::ai::AiAction action;
    // Confined absolute path for DeleteFile actions.
    std::string resolvedPath;
    bool runScript = false;
  };

  void onConfigChanged();
  void selectProfile(const std::string& name);
  void send(const std::string& text, const std::vector<luciole::ai::AiAttachment>& attachments = {});
  // Ctrl+V in the panel: intercepts when the clipboard offers an image or files (loaded asynchronously).
  bool pasteFromClipboard();
  // Loads a file path typed (or picked) in the panel as a pending attachment.
  void addAttachmentFromPath(const std::string& path);
  void addPendingAttachment(std::expected<luciole::ai::AiAttachment, std::string> attachment);
  void stop();
  void clearInterruptedWork();
  void requestStep();
  void handleResponse(const std::string& raw);
  void runNextAction();
  void finishBatch();
  bool runFileAction(const luciole::ai::AiAction& action);
  void startScript(const luciole::ai::AiAction& action);
  void trashPath(const std::string& path);
  void executeScript(const luciole::ai::AiAction& action, bool userConfirmed);
  void confirmPending();
  void cancelPending();
  void abortBatch(const std::string& toolText);
  void appendBatchResult(const std::string& text);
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
  std::vector<luciole::ai::AiAction> m_queue;
  std::size_t m_queueIndex = 0;
  std::string m_batchResults;
  std::optional<PendingConfirmation> m_pending;
  std::uint64_t m_generation = 0;
  int m_steps = 0;
  bool m_busy = false;
};
