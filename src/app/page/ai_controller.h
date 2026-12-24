#pragma once

#include "ai/ai_attachments.h"
#include "ai/ai_chat.h"
#include "ai/ai_client.h"
#include "ai/ai_config.h"
#include "ai/ai_executor.h"
#include "ai/ai_knowledge.h"
#include "ai/ai_session.h"
#include "ai/ai_types.h"
#include "clipboard/text_clipboard.h"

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
  // Files dragged from another application onto the open AI panel (popup surface coordinates).
  luciole::FileDropTarget dropTargetAt(float x, float y);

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
  void send(
      const std::string& text, const std::vector<luciole::ai::AiAttachment>& attachments = {},
      const std::string& displayText = {}
  );
  // Ctrl+V in the panel: intercepts when the clipboard offers an image or files (loaded asynchronously).
  bool pasteFromClipboard();
  // Loads a file path typed (or picked) in the panel as a pending attachment.
  void addAttachmentFromPath(const std::string& path);
  void addPendingAttachment(std::expected<luciole::ai::AiAttachment, std::string> attachment);
  void stop();
  // Translates the panel's input text and/or pending attachments (auto Chinese <-> other, or the target
  // language picked next to the button) through the model.
  void translate();
  void clearInterruptedWork();
  void requestStep();
  void handleResponse(const std::string& raw);
  void handleResult(const luciole::ai::AiChatResult& result);
  void retryLastRequest();
  void continueRequest();
  void regenerateLastReply();
  void editLastUserMessage();
  void selectSession(const std::string& id);
  void newSession();
  void exportSession();
  // Removes the active session and selects the next one in list order (the previous one when it was
  // last), falling back to a fresh empty session when no session remains.
  void deleteSession();
  void loadSessions();
  void saveSessions();
  void syncSessionFromHistory();
  void updateSessionList();
  void replaySession();
  void refreshContext();
  void updateUsageText();
  void finishNativeBatch();
  void appendNativeResult(const std::string& text);
  // Shows the planned actions of the current multi-step batch before execution starts.
  void showPlan();
  // Side question asked while a tool action or confirmation is pending: answered concurrently so the
  // original task keeps running and resumes once the answer is merged back into the history.
  void startSideQuestion();
  void resumeAfterSideQuestion();
  void flushSideHistory();
  void resetSideQuestion();
  void runNextAction();
  void finishBatch();
  bool runFileAction(const luciole::ai::AiAction& action);
  bool startWebSearch(const luciole::ai::AiAction& action);
  bool startWriteFile(const luciole::ai::AiAction& action);
  void finishWriteFile(bool ok, const std::string& detail, const std::string& path, std::size_t bytes);
  void startRename(const luciole::ai::AiAction& action);
  void startTransfer(const luciole::ai::AiAction& action, bool copy);
  void finishTransfer(bool ok, const std::string& detail, const std::string& source, const std::string& target);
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

  // An AI write/edit/mkdir using CreateService: prepare runs on a worker, then create runs after it is ready.
  struct PendingWrite {
    enum class Phase : std::uint8_t { Preparing, Creating };
    enum class Mode : std::uint8_t { Write, Edit, Mkdir };
    std::shared_ptr<OperationJob> job;
    std::string path;
    std::string parentPath;
    std::string filename;
    std::size_t bytes = 0;
    Phase phase = Phase::Preparing;
    Mode mode = Mode::Write;
  };
  std::optional<PendingWrite> m_write;
  bool m_writeDirty = false;
  // An AI rename using RenameService: prepare runs on a worker, then rename starts when ready.
  struct PendingRename {
    std::shared_ptr<OperationJob> job;
    std::string path;
    std::string newName;
    std::string destination;
    bool submitted = false;
  };
  std::optional<PendingRename> m_rename;
  bool m_renameDirty = false;
  // An AI move/copy using TransferService: finishes when the native job reports its results.
  struct PendingTransfer {
    std::shared_ptr<OperationJob> job;
    std::string source;
    std::string target;
    bool copy = false;
  };
  std::optional<PendingTransfer> m_transfer;
  bool m_transferDirty = false;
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
  std::shared_ptr<luciole::ai::AiRequestHandle> m_webSearchCancel;
  std::shared_ptr<luciole::ai::AiExecutionHandle> m_execution;
  luciole::ai::AiRequestContext m_context;
  std::vector<luciole::ai::AiMessage> m_history;
  std::optional<SideQuestion> m_side;
  std::vector<luciole::ai::AiMessage> m_sideHistory;
  std::uint64_t m_sideGeneration = 0;
  PendingResume m_pendingResume = PendingResume::None;
  std::vector<luciole::ai::AiAction> m_queue;
  // Native tool mode: the tool_call id each queued action answers (empty entries in prompt mode).
  std::vector<std::string> m_queueToolCallIds;
  std::vector<std::string> m_nativeCallIds;
  std::size_t m_queueIndex = 0;
  std::string m_batchResults;
  // Images loaded by read_image actions during the current batch: attached to the tool-result
  // message when the batch finishes so the model sees them as vision input on the next step.
  std::vector<luciole::ai::AiAttachment> m_batchAttachments;
  std::optional<PendingConfirmation> m_pending;
  std::uint64_t m_generation = 0;
  int m_steps = 0;
  bool m_busy = false;
  // Conversation sessions for the current working directory.
  std::vector<luciole::ai::AiSession> m_sessions;
  std::string m_sessionId;
  std::string m_sessionDirectory;
  // Token usage accumulated while the panel is open.
  luciole::ai::AiUsage m_usage;
  luciole::ai::AiKnowledgeIndex m_knowledge;
  // Streaming reply state for the current request.
  bool m_streamActive = false;
  bool m_streamVisible = false;
  std::string m_streamRaw;
  // Native tool-call batch: assistant tool_calls are answered by one tool message per call id.
  bool m_nativeBatch = false;
  std::string m_currentToolCallId;
  std::vector<std::pair<std::string, std::string>> m_nativeResults;
  // True when the last request failed and can be retried with the same history.
  bool m_retryable = false;
};
