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
class OperationJob;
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
  // Advances asynchronous native file work (CreateService prepare/create phases) from the page frame.
  void onFrame();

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
  // Side question asked while a tool action or confirmation is pending: answered concurrently so the
  // original task keeps running and resumes once the answer is merged back into the history.
  void startSideQuestion();
  void resumeAfterSideQuestion();
  void flushSideHistory();
  void resetSideQuestion();
  void runNextAction();
  void finishBatch();
  bool runFileAction(const luciole::ai::AiAction& action);
  bool startWriteFile(const luciole::ai::AiAction& action);
  void finishWriteFile(bool ok, const std::string& detail, const std::string& path, std::size_t bytes);
  void startScript(const luciole::ai::AiAction& action);
  void trashPath(const std::string& path);
  void executeScript(const luciole::ai::AiAction& action, bool userConfirmed);
  void confirmPending();
  void cancelPending();
  void abortBatch(const std::string& toolText);
  void appendBatchResult(const std::string& text);
  void appendToolResult(const std::string& text, const std::vector<luciole::ai::AiAttachment>& attachments = {});
  void finishTurn();
  void setBusy(bool busy, std::string_view hint = {});
  void updateDialogForConfig();
  void layoutPopup();

  // An AI write_file using CreateService: prepare runs on a worker, then create runs after it is ready.
  struct PendingWrite {
    enum class Phase : std::uint8_t { Preparing, Creating };
    std::shared_ptr<OperationJob> job;
    std::string path;
    std::string parentPath;
    std::string filename;
    std::size_t bytes = 0;
    Phase phase = Phase::Preparing;
  };
  std::optional<PendingWrite> m_write;
  bool m_writeDirty = false;
  // A question asked while the original task is still executing. Its user messages have already been
  // shown in the panel; the model answer is shown when the side request finishes and later merged into
  // the main history so the original task resumes with the side answer in view.
  struct SideQuestion {
    std::vector<luciole::ai::AiMessage> messages;
    std::shared_ptr<luciole::ai::AiRequestHandle> request;
  };
  enum class PendingResume : std::uint8_t { None, RequestStep, FinishTurn };
  PageContext& m_page;
  luciole::ai::AiConfigService m_config;
  std::shared_ptr<int> m_lifetime = std::make_shared<int>(0);
  AiPanelDialog* m_dialog = nullptr;
  std::shared_ptr<luciole::ai::AiRequestHandle> m_request;
  std::shared_ptr<luciole::ai::AiExecutionHandle> m_execution;
  luciole::ai::AiRequestContext m_context;
  std::vector<luciole::ai::AiMessage> m_history;
  std::optional<SideQuestion> m_side;
  std::vector<luciole::ai::AiMessage> m_sideHistory;
  std::uint64_t m_sideGeneration = 0;
  PendingResume m_pendingResume = PendingResume::None;
  std::vector<luciole::ai::AiAction> m_queue;
  std::size_t m_queueIndex = 0;
  std::string m_batchResults;
  // Images loaded by read_image actions during the current batch: attached to the tool-result
  // message when the batch finishes so the model sees them as vision input on the next step.
  std::vector<luciole::ai::AiAttachment> m_batchAttachments;
  std::optional<PendingConfirmation> m_pending;
  std::uint64_t m_generation = 0;
  int m_steps = 0;
  bool m_busy = false;
};
