#pragma once

#include "ai/ai_ui_panel.h"
#include "ui/controls/flex.h"

#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

class Box;
class Button;
class Checkbox;
class Input;
class Label;
class ScrollView;
class Select;
class Spinner;

// AI assistant chat dialog: context line, scrollable message log, input box with send/stop buttons,
// inline confirmation for high-risk file operations and status line. The controller (app/page/ai_controller.*)
// owns the workflow; this widget only renders state and emits callbacks.
class AiPanelDialog final : public Flex, public luciole::ai::AiPanelView {
public:
  AiPanelDialog(
      std::function<void(const std::string&, const std::vector<luciole::ai::AiAttachment>&)> send,
      std::function<void()> stop, std::function<void()> confirmExecute, std::function<void()> cancelExecute,
      std::function<void()> close, std::function<void(const std::string&)> selectProfile = {},
      std::function<bool()> pasteClipboard = {}, std::function<void(const std::string&)> addFilePath = {},
      std::function<void(const std::string&)> selectSession = {}, std::function<void()> newSession = {},
      std::function<void()> exportSession = {}, std::function<void()> retryRequest = {},
      std::function<void()> translate = {}, std::function<void()> deleteSession = {}
  );
  ~AiPanelDialog() override;

  // luciole::ai::AiPanelView
  void setContext(const std::string& directory, const std::vector<std::string>& selectedFiles) override;
  void addUserMessage(const std::string& text, const std::vector<luciole::ai::AiAttachment>& attachments = {}) override;
  void addAssistantMessage(const std::string& text) override;
  void addToolMessage(const std::string& text, bool error = false) override;
  void addPlanMessage(const std::vector<std::string>& steps) override;
  void addScriptMessage(const luciole::ai::AiScriptResult& script, bool copied) override;
  void addExecutionMessage(const luciole::ai::ExecutionResult& result) override;
  void setStatus(luciole::ai::AiStatusLevel level) override;
  void setBusy(bool busy, std::string_view hint = {}) override;

  // Controller helpers.
  Input* instructionInput() const { return m_input; }
  Button* sendButton() const { return m_send; }
  Button* stopButton() const { return m_stop; }
  Button* attachButton() const { return m_attachButton; }
  Button* translateButton() const { return m_translateButton; }
  Input* fileInput() const { return m_fileInput; }
  Select* profileSelect() const { return m_profileSelect; }
  bool copyNoticeVisible() const;
  bool attachInputVisible() const;
  // Adds one attachment to the pending list shown above the input. False when the list is full.
  bool addPendingAttachment(const luciole::ai::AiAttachment& attachment);
  void removePendingAttachment(std::size_t index);
  void clearPendingAttachments();
  const std::vector<luciole::ai::AiAttachment>& pendingAttachments() const { return m_pendingAttachments; }
  void submitInput();
  // Ctrl+V handler: true when the controller attached clipboard images/files instead of pasting text.
  bool pasteFromClipboard();
  // Toggles/commits the inline file-path row opened by the paperclip button.
  void setAttachInputVisible(bool visible);
  void submitFilePath();
  // Inline file picker for attachments, rooted at the panel's current working directory.
  bool filePickerVisible() const;
  void toggleFilePicker();
  void setInstruction(std::string_view text, bool selectAll = true);
  void setConfigurationEnabled(bool enabled);
  // Fills the header dropdown with the configured backend/model profiles and selects `activeName`.
  void setProfiles(const std::vector<luciole::ai::AiProfile>& profiles, const std::string& activeName);
  // Fills the session dropdown with (id, title) pairs and selects `activeId`.
  void setSessions(const std::vector<std::pair<std::string, std::string>>& sessions, const std::string& activeId);
  // Removes every message bubble (used when switching sessions before replaying history).
  void clearMessages();
  // Streaming assistant bubble shown while a plain-text reply is being generated.
  void beginStreaming();
  void appendStreamDelta(std::string_view delta);
  void endStreaming();
  // Shows/hides the retry row under the message log.
  void setRetryVisible(bool visible);
  // Shows/hides the "continue" row when a turn reaches the step limit.
  void setContinueHandler(std::function<void()> handler);
  void setContinueVisible(bool visible);
  bool continueVisible() const;
  // Regenerate / edit actions shown after a completed turn.
  void setTurnActions(std::function<void()> regenerate, std::function<void()> editLastUser);
  void setTurnActionsVisible(bool visible);
  // Token usage caption in the session row (empty hides it).
  void setUsageText(std::string_view text);
  // Shows the inline confirmation row with `message` (keeps the previous text when empty).
  void setConfirmationVisible(bool visible, std::string_view message = {});

private:
  void updateSendEnabled();
  void scrollToBottom();
  void layoutChanged();
  void showThinking(bool busy, std::string_view hint);
  void notifyCopied();
  void refreshThinkingElapsed();
  void startThinkingTimer();
  void stopThinkingTimer();
  void refreshAttachments();
  void refreshUploadPreview();
  void refreshFilePicker();
  void pickFile(const std::string& path);
  void setFilePickerVisible(bool visible);
  void buildComposer();
  void buildTurnActions();
  // Plain Up/Down in the input recalls previously sent messages; returns true when consumed.
  bool handleHistoryKey(std::uint32_t sym);
  void applyHistoryText(std::string_view text);
  void resetHistoryNavigation();
  // Adds a message bubble with the default avatar of its sender (`assistant` or user).
  Flex* addBubbleRow(FlexJustify justify, bool assistant, ColorSpec fill, float maxWidth, float padding);
  std::function<void(const std::string&, const std::vector<luciole::ai::AiAttachment>&)> m_onSend;
  std::function<void()> m_onStop;
  std::function<void()> m_onConfirmExecute;
  std::function<void()> m_onCancelExecute;
  std::function<void()> m_onClose;
  std::function<void(const std::string&)> m_onSelectProfile;
  std::function<bool()> m_onPasteClipboard;
  std::function<void(const std::string&)> m_onAddFilePath;
  std::function<void(const std::string&)> m_onSelectSession;
  std::function<void()> m_onNewSession;
  std::function<void()> m_onExportSession;
  std::function<void()> m_onRetry;
  std::function<void()> m_onTranslate;
  std::function<void()> m_onDeleteSession;
  ScrollView* m_scroll = nullptr;
  Flex* m_messages = nullptr;
  Flex* m_confirmRow = nullptr;
  Label* m_confirmLabel = nullptr;
  Label* m_context = nullptr;
  Select* m_profileSelect = nullptr;
  std::vector<std::string> m_profileNames;
  Select* m_sessionSelect = nullptr;
  std::vector<std::string> m_sessionIds;
  Label* m_usageLabel = nullptr;
  Flex* m_retryRow = nullptr;
  Flex* m_continueRow = nullptr;
  Flex* m_turnActionsRow = nullptr;
  std::function<void()> m_onContinue;
  std::function<void()> m_onRegenerate;
  std::function<void()> m_onEditLastUser;
  Flex* m_streamRow = nullptr;
  Label* m_streamLabel = nullptr;
  std::string m_streamText;
  Label* m_copyNotice = nullptr;
  Box* m_statusDot = nullptr;
  Input* m_input = nullptr;
  Button* m_send = nullptr;
  Button* m_stop = nullptr;
  Button* m_confirmExecute = nullptr;
  Button* m_cancelExecute = nullptr;
  Flex* m_thinkingRow = nullptr;
  Spinner* m_thinkingSpinner = nullptr;
  Label* m_thinkingLabel = nullptr;
  Label* m_thinkingElapsed = nullptr;
  Flex* m_attachmentsRow = nullptr;
  Flex* m_uploadPreviewRow = nullptr;
  Label* m_uploadPreview = nullptr;
  Flex* m_fileRow = nullptr;
  Input* m_fileInput = nullptr;
  Flex* m_pickerRow = nullptr;
  Label* m_pickerLabel = nullptr;
  Flex* m_pickerList = nullptr;
  std::string m_contextDirectory;
  std::string m_pickerDirectory;
  Button* m_attachButton = nullptr;
  Button* m_translateButton = nullptr;
  std::vector<luciole::ai::AiAttachment> m_pendingAttachments;
  std::vector<std::string> m_sentHistory;
  std::optional<std::size_t> m_historyIndex;
  std::string m_historyDraft;
  unsigned int m_copyNoticeTimer = 0;
  unsigned int m_thinkingTimer = 0;
  std::chrono::steady_clock::time_point m_busyStarted;
  bool m_configEnabled = true;
  bool m_busy = false;
  bool m_hasInputText = false;
};
