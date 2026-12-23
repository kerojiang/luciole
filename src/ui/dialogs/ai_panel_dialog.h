#pragma once

#include "ai/ai_ui_panel.h"
#include "ui/controls/flex.h"

#include <functional>
#include <string>
#include <string_view>
#include <vector>

class Box;
class Button;
class Checkbox;
class Input;
class Label;
class ScrollView;
class Spinner;

// AI assistant chat dialog: context line, scrollable message log, input box with send button,
// inline script-execution confirmation and status line. The controller (app/page/ai_controller.*)
// owns the workflow; this widget only renders state and emits callbacks.
class AiPanelDialog final : public Flex, public luciole::ai::AiPanelView {
public:
  AiPanelDialog(
      std::function<void(const std::string&)> send, std::function<void()> stop, std::function<void()> confirmExecute,
      std::function<void()> cancelExecute, std::function<void()> close
  );
  ~AiPanelDialog() override = default;

  // luciole::ai::AiPanelView
  void setContext(const std::string& directory, const std::vector<std::string>& selectedFiles) override;
  void addUserMessage(const std::string& text) override;
  void addAssistantMessage(const std::string& text) override;
  void addToolMessage(const std::string& text, bool error = false) override;
  void addScriptMessage(const luciole::ai::AiScriptResult& script, bool copied) override;
  void addExecutionMessage(bool dryRun, const luciole::ai::ExecutionResult& result) override;
  void setStatus(luciole::ai::AiStatusLevel level) override;
  void setBusy(bool busy, std::string_view hint = {}) override;

  // Controller helpers.
  Input* instructionInput() const { return m_input; }
  Button* sendButton() const { return m_send; }
  Button* stopButton() const { return m_stop; }
  void submitInput();
  void setInstruction(std::string_view text, bool selectAll = true);
  void setConfigurationEnabled(bool enabled);
  void setConfirmationVisible(bool visible);

private:
  void updateSendEnabled();
  void scrollToBottom();
  void layoutChanged();
  void showThinking(bool busy, std::string_view hint);
  Flex* addBubbleRow(FlexJustify justify, ColorSpec fill, float maxWidth, float padding);
  std::function<void(const std::string&)> m_onSend;
  std::function<void()> m_onStop;
  std::function<void()> m_onConfirmExecute;
  std::function<void()> m_onCancelExecute;
  std::function<void()> m_onClose;
  ScrollView* m_scroll = nullptr;
  Flex* m_messages = nullptr;
  Flex* m_confirmRow = nullptr;
  Label* m_confirmLabel = nullptr;
  Label* m_context = nullptr;
  Box* m_statusDot = nullptr;
  Input* m_input = nullptr;
  Button* m_send = nullptr;
  Button* m_stop = nullptr;
  Button* m_confirmExecute = nullptr;
  Button* m_cancelExecute = nullptr;
  Flex* m_thinkingRow = nullptr;
  Spinner* m_thinkingSpinner = nullptr;
  Label* m_thinkingLabel = nullptr;
  bool m_configEnabled = true;
  bool m_busy = false;
  bool m_hasInputText = false;
};
