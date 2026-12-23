#include "app/page/ai_controller.h"

#include "ai/ai_prompt.h"
#include "ai/ai_safety_checker.h"
#include "app/page/active_popup.h"
#include "app/page/page_context.h"
#include "browser/browser_controller.h"
#include "clipboard/text_clipboard.h"
#include "fs/location.h"
#include "i18n/i18n.h"
#include "render/scene/input_dispatcher.h"
#include "ui/controls/input.h"
#include "ui/dialogs/ai_panel_dialog.h"
#include "wayland/popup_surface.h"

#include <algorithm>
#include <cctype>
#include <expected>
#include <string>
#include <utility>
#include <vector>

namespace {
  using luciole::ai::AiStatusLevel;
  constexpr int kMaxStepsPerTurn = 8;
  constexpr std::size_t kMaxToolResultChars = 120000;

  std::string trimCopy(std::string_view text) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
      text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) {
      text.remove_suffix(1);
    }
    return std::string(text);
  }

  std::string joinLines(const std::vector<std::string>& lines) {
    std::string out;
    for (const auto& line : lines) {
      if (!out.empty()) {
        out += '\n';
      }
      out += line;
    }
    return out;
  }
} // namespace

AiController::AiController(PageContext& page) : m_page(page) {
  m_config.setChangedCallback([this] { onConfigChanged(); });
}

AiController::~AiController() {
  m_config.setChangedCallback({});
  ++m_generation;
  if (m_request) {
    m_request->cancel();
  }
  if (m_execution) {
    m_execution->cancel();
  }
}

bool AiController::saveConfig(const luciole::ai::AiConfig& config, std::string& error) {
  const auto saved = luciole::ai::saveAiConfig(config, m_config.paths().base);
  if (!saved) {
    error = saved.error();
    return false;
  }
  if (!m_config.reload()) {
    error = m_config.loadError();
    return false;
  }
  return true;
}

void AiController::layoutPopup() {
  if (m_page.popupSurface()) {
    m_page.popupSurface()->requestLayout();
  }
}

void AiController::onConfigChanged() {
  // Menus depend on the configuration even without the panel open.
  m_page.requestSync();
  if (m_dialog == nullptr) {
    return;
  }
  updateDialogForConfig();
  if (m_dialog != nullptr && !m_config.loadError().empty()) {
    m_dialog->setStatus(AiStatusLevel::Error);
  }
  layoutPopup();
}

void AiController::updateDialogForConfig() {
  if (m_dialog == nullptr) {
    return;
  }
  const auto& cfg = m_config.config();
  m_dialog->setConfigurationEnabled(cfg.enabled);
  if (!cfg.enabled) {
    m_dialog->setStatus(AiStatusLevel::Error);
  } else if (!m_busy && !m_pendingScript) {
    m_dialog->setStatus(AiStatusLevel::Ready);
  }
}

void AiController::setBusy(bool busy, std::string_view hint) {
  m_busy = busy;
  if (m_dialog == nullptr) {
    return;
  }
  m_dialog->setBusy(busy, hint);
  m_dialog->setConfigurationEnabled(m_config.config().enabled);
}

void AiController::finishTurn() {
  setBusy(false);
  if (m_dialog != nullptr) {
    m_dialog->setStatus(AiStatusLevel::Ready);
  }
  layoutPopup();
}

void AiController::appendToolResult(const std::string& text) {
  std::string content = "[工具结果]\n";
  content += text;
  if (content.size() > kMaxToolResultChars) {
    content.resize(kMaxToolResultChars);
    content += "\n…（工具结果过长，已截断）";
  }
  m_history.push_back({.role = "user", .content = std::move(content)});
}

void AiController::open(const std::string& instruction) {
  if (!m_config.config().enabled) {
    m_page.actionError(i18n::tr("ai.error.disabled"));
    return;
  }
  if (m_dialog != nullptr) {
    return;
  }
  const auto location = m_page.locationBrowser().model().snapshot().location;
  if (!location || location->isTrash() || !location->nativePath()) {
    m_page.actionError(i18n::tr("ai.error.not-local"));
    return;
  }
  const std::string cwd = *location->nativePath();
  auto& model = m_page.browser().model();
  std::vector<std::string> selectedFiles;
  for (const auto id : model.selectedIds()) {
    if (const auto* entry = model.entry(id)) {
      selectedFiles.push_back(entry->name);
    }
  }
  m_context = luciole::ai::AiRequestContext{
      .currentDirectory = cwd,
      .selectedFiles = std::move(selectedFiles),
      .userInstruction = {},
  };
  ++m_generation;
  if (m_request) {
    m_request->cancel();
    m_request.reset();
  }
  if (m_execution) {
    m_execution->cancel();
    m_execution.reset();
  }
  m_history.clear();
  m_pendingScript.reset();
  m_activeScript = {};
  m_steps = 0;
  m_busy = false;

  auto root = std::make_unique<AiPanelDialog>(
      [this](const std::string& value) { send(value); }, [this] { stop(); }, [this] { confirmExecution(); },
      [this] { cancelExecution(); }, [this] { m_page.dismissPopup(); }
  );
  auto* dialog = root.get();
  dialog->setContext(m_context.currentDirectory, m_context.selectedFiles);
  dialog->addToolMessage(i18n::tr("ai.chat.welcome"));
  if (!trimCopy(instruction).empty()) {
    dialog->setInstruction(instruction, true);
  }
  m_page.showDialog(std::move(root), DialogWidth::Large, PopupDismiss::Explicit);
  if (!m_page.popupSurface()) {
    return;
  }
  m_dialog = dialog;
  m_page.activePopup().bind(ActivePopup::Kind::AiPanel, [this] {
    ++m_generation;
    if (m_request) {
      m_request->cancel();
    }
    if (m_execution) {
      m_execution->cancel();
    }
    m_dialog = nullptr;
    m_pendingScript.reset();
    m_request.reset();
    m_execution.reset();
    m_history.clear();
    m_busy = false;
    m_page.focusFileList();
  });
  m_page.popupDispatcher().setFocus(dialog->instructionInput()->inputArea());
  const auto& cfg = m_config.config();
  dialog->setConfigurationEnabled(cfg.enabled);
  dialog->setBusy(false);
  if (!m_config.loadError().empty()) {
    dialog->setStatus(AiStatusLevel::Error);
  } else if (!cfg.enabled) {
    dialog->setStatus(AiStatusLevel::Error);
  } else {
    dialog->setStatus(AiStatusLevel::Ready);
  }
  layoutPopup();
}

void AiController::stop() {
  if (m_dialog == nullptr) {
    return;
  }
  if (m_request) {
    m_request->cancel();
    m_request.reset();
  }
  if (m_execution) {
    m_execution->cancel();
    m_execution.reset();
  }
  ++m_generation;
  if (m_pendingScript) {
    m_pendingScript.reset();
    m_dialog->setConfirmationVisible(false);
  }
  setBusy(false);
  m_dialog->setStatus(m_config.config().enabled ? AiStatusLevel::Ready : AiStatusLevel::Error);
  m_dialog->addToolMessage(i18n::tr("ai.chat.tool.cancelled"));
  layoutPopup();
}

void AiController::send(const std::string& text) {
  if (m_dialog == nullptr) {
    return;
  }
  const auto config = m_config.config();
  if (!config.enabled) {
    m_dialog->setStatus(AiStatusLevel::Error);
    layoutPopup();
    return;
  }
  if (const auto error = luciole::ai::AiClient::validateConfig(config); !error.empty()) {
    m_dialog->addToolMessage(i18n::tr("ai.chat.tool.request-failed", "detail", error), true);
    m_dialog->setStatus(AiStatusLevel::Error);
    layoutPopup();
    return;
  }
  const std::string cleaned = trimCopy(text);
  if (cleaned.empty()) {
    return;
  }
  // A new user message interrupts the active turn. requestStep() increments the generation and cancels
  // both handles, so late callbacks from the previous turn are discarded before touching m_history.
  if (m_busy || m_request || m_execution || m_pendingScript) {
    if (m_request) {
      m_request->cancel();
      m_request.reset();
    }
    if (m_execution) {
      m_execution->cancel();
      m_execution.reset();
    }
    ++m_generation;
    setBusy(false);
    m_dialog->addToolMessage(i18n::tr("ai.chat.tool.cancelled"));
  }
  if (m_pendingScript) {
    m_pendingScript.reset();
    m_dialog->setConfirmationVisible(false);
    appendToolResult("用户取消了脚本执行。");
  }
  m_dialog->addUserMessage(cleaned);
  m_history.push_back({.role = "user", .content = cleaned});
  m_steps = 0;
  requestStep();
}

void AiController::requestStep() {
  if (m_dialog == nullptr) {
    return;
  }
  const auto config = m_config.config();
  if (!config.enabled) {
    m_dialog->setStatus(AiStatusLevel::Error);
    finishTurn();
    return;
  }
  if (const auto error = luciole::ai::AiClient::validateConfig(config); !error.empty()) {
    m_dialog->addToolMessage(i18n::tr("ai.chat.tool.request-failed", "detail", error), true);
    m_dialog->setStatus(AiStatusLevel::Error);
    finishTurn();
    return;
  }
  if (m_steps >= kMaxStepsPerTurn) {
    m_dialog->addToolMessage(i18n::tr("ai.chat.tool.step-limit"));
    finishTurn();
    return;
  }
  ++m_steps;
  ++m_generation;
  if (m_request) {
    m_request->cancel();
    m_request.reset();
  }
  if (m_execution) {
    m_execution->cancel();
    m_execution.reset();
  }
  const std::uint64_t serial = m_generation;
  const std::weak_ptr<int> lifetime = m_lifetime;
  setBusy(true, i18n::tr("ai.chat.status.thinking"));
  m_dialog->setStatus(AiStatusLevel::Busy);
  layoutPopup();
  std::string systemPrompt = luciole::ai::buildAiSystemPrompt(config, m_context);
  auto messages = m_history;
  m_request = luciole::ai::AiClient::chatAsync(
      config, std::move(systemPrompt), std::move(messages),
      [this, lifetime, serial](std::expected<std::string, std::string> result) {
        if (lifetime.expired() || serial != m_generation || m_dialog == nullptr) {
          return;
        }
        m_request.reset();
        if (!result) {
          setBusy(false);
          if (result.error() != i18n::tr("ai.error.cancelled")) {
            m_dialog->addToolMessage(i18n::tr("ai.chat.tool.request-failed", "detail", result.error()), true);
            m_dialog->setStatus(AiStatusLevel::Error);
          }
          layoutPopup();
          return;
        }
        handleResponse(*result);
      }
  );
}

void AiController::handleResponse(const std::string& raw) {
  auto action = luciole::ai::parseAiAction(raw);
  if (!action) {
    m_history.push_back({.role = "assistant", .content = raw});
    m_dialog->addToolMessage(i18n::tr("ai.chat.tool.parse-failed", "detail", action.error()), true);
    appendToolResult("无法解析你上一条回复：" + action.error() + "。请只输出系统提示规定格式的 JSON 对象。");
    requestStep();
    return;
  }
  handleAction(*action, raw);
}

void AiController::handleAction(const luciole::ai::AiAction& action, const std::string& raw) {
  switch (action.kind) {
  case luciole::ai::AiActionKind::Reply:
    m_history.push_back({.role = "assistant", .content = raw});
    m_dialog->addAssistantMessage(action.content);
    finishTurn();
    break;
  case luciole::ai::AiActionKind::ReadFile: {
    m_history.push_back({.role = "assistant", .content = raw});
    const std::string path = luciole::ai::resolveAiPath(m_context.currentDirectory, action.path);
    const auto result = luciole::ai::readAiFile(path);
    if (result.ok) {
      m_dialog->addToolMessage(
          i18n::tr("ai.chat.tool.read-ok", "path", path, "bytes", static_cast<long>(result.text.size()))
      );
      appendToolResult("读取文件：" + path + "\n状态：成功\n内容：\n" + result.text);
    } else {
      m_dialog->addToolMessage(i18n::tr("ai.chat.tool.read-failed", "path", path, "detail", result.text), true);
      appendToolResult("读取文件：" + path + "\n状态：失败\n原因：" + result.text);
    }
    requestStep();
    break;
  }
  case luciole::ai::AiActionKind::WriteFile: {
    m_history.push_back({.role = "assistant", .content = raw});
    const std::string path = luciole::ai::resolveAiPath(m_context.currentDirectory, action.path);
    const auto result = luciole::ai::writeAiFile(path, action.content);
    if (result.ok) {
      m_dialog->addToolMessage(
          i18n::tr("ai.chat.tool.write-ok", "path", path, "bytes", static_cast<long>(action.content.size()))
      );
      appendToolResult("写入文件：" + path + "\n状态：成功\n字节数：" + std::to_string(action.content.size()));
      // Files may have changed: refresh the folder listing behind the dialog.
      m_page.browser().refresh();
    } else {
      m_dialog->addToolMessage(i18n::tr("ai.chat.tool.write-failed", "path", path, "detail", result.text), true);
      appendToolResult("写入文件：" + path + "\n状态：失败\n原因：" + result.text);
    }
    requestStep();
    break;
  }
  case luciole::ai::AiActionKind::ListDirectory: {
    m_history.push_back({.role = "assistant", .content = raw});
    const std::string path = luciole::ai::resolveAiPath(m_context.currentDirectory, action.path);
    const auto result = luciole::ai::listAiDirectory(path);
    if (result.ok) {
      const auto count = static_cast<long>(result.text.empty() ? 0 : std::ranges::count(result.text, '\n') + 1);
      m_dialog->addToolMessage(i18n::tr("ai.chat.tool.list-ok", "path", path, "count", count));
      appendToolResult("列出目录：" + path + "\n状态：成功\n内容：\n" + result.text);
    } else {
      m_dialog->addToolMessage(i18n::tr("ai.chat.tool.list-failed", "path", path, "detail", result.text), true);
      appendToolResult("列出目录：" + path + "\n状态：失败\n原因：" + result.text);
    }
    requestStep();
    break;
  }
  case luciole::ai::AiActionKind::Script:
    handleScript(action, raw);
    break;
  }
}

void AiController::handleScript(const luciole::ai::AiAction& action, const std::string& raw) {
  m_history.push_back({.role = "assistant", .content = raw});
  // Scripts are always copied to the clipboard automatically.
  bool copied = false;
  if (m_page.clipboard().available()) {
    m_page.clipboard().setClipboardText(action.script.script);
    copied = true;
  }
  m_dialog->addScriptMessage(action.script, copied);
  if (!copied) {
    m_dialog->addToolMessage(i18n::tr("ai.error.clipboard-unavailable"), true);
  }
  const auto config = m_config.config();
  const auto safety = luciole::ai::checkAiScript(action.script, config, m_context.currentDirectory);
  std::vector<std::string> lines;
  lines.reserve(safety.warnings.size());
  for (const auto& warning : safety.warnings) {
    lines.push_back("⚠ " + warning);
  }
  for (const auto& error : safety.errors) {
    lines.push_back(i18n::tr("ai.panel.error-line", "message", error));
  }
  if (!lines.empty()) {
    m_dialog->addToolMessage(joinLines(lines), !safety.allowed);
  }
  if (!safety.allowed) {
    appendToolResult("脚本未通过安全检查：\n" + joinLines(safety.errors));
    requestStep();
    return;
  }
  m_activeScript = action;
  if (action.dryRun) {
    executeScript(true);
    return;
  }
  if (config.requireConfirmation) {
    m_pendingScript = action;
    m_dialog->setConfirmationVisible(true);
    m_dialog->setStatus(AiStatusLevel::Busy);
    setBusy(false);
    layoutPopup();
    return;
  }
  executeScript(false);
}

void AiController::executeScript(bool dryRun) {
  if (m_dialog == nullptr) {
    return;
  }
  const auto config = m_config.config();
  if (!config.enabled) {
    m_dialog->addToolMessage(i18n::tr("ai.error.disabled"), true);
    finishTurn();
    return;
  }
  ++m_generation;
  if (m_execution) {
    m_execution->cancel();
    m_execution.reset();
  }
  const std::uint64_t serial = m_generation;
  const std::weak_ptr<int> lifetime = m_lifetime;
  setBusy(true, i18n::tr(dryRun ? "ai.status.dry-run-running" : "ai.status.running"));
  m_dialog->setStatus(AiStatusLevel::Busy);
  layoutPopup();
  m_execution = luciole::ai::AiExecutor::executeAsync(
      config, m_context.currentDirectory, m_activeScript.script.language, m_activeScript.script.script, dryRun, true,
      [this, lifetime, serial, dryRun](const luciole::ai::ExecutionResult& result) {
        if (lifetime.expired() || serial != m_generation || m_dialog == nullptr) {
          return;
        }
        m_execution.reset();
        m_dialog->addExecutionMessage(dryRun, result);
        std::string tool = dryRun ? "试运行结果：" : "执行结果：";
        tool += "退出码 " + std::to_string(result.exitCode);
        if (result.timedOut) {
          tool += "（超时）";
        }
        if (result.cancelled) {
          tool += "（已取消）";
        }
        tool += "\nstdout:\n";
        tool += result.stdoutText.empty() ? "（无输出）" : result.stdoutText;
        tool += "\nstderr:\n";
        tool += result.stderrText.empty() ? "（无输出）" : result.stderrText;
        appendToolResult(tool);
        if (!dryRun) {
          // Files may have changed: refresh the folder listing behind the dialog.
          m_page.browser().refresh();
        }
        requestStep();
      }
  );
}

void AiController::confirmExecution() {
  if (m_dialog == nullptr || m_busy || !m_pendingScript) {
    return;
  }
  m_activeScript = *m_pendingScript;
  m_pendingScript.reset();
  m_dialog->setConfirmationVisible(false);
  executeScript(false);
}

void AiController::cancelExecution() {
  if (m_dialog == nullptr || !m_pendingScript) {
    return;
  }
  m_pendingScript.reset();
  m_dialog->setConfirmationVisible(false);
  m_dialog->addToolMessage(i18n::tr("ai.chat.tool.cancelled"));
  appendToolResult("用户取消了脚本执行。");
  requestStep();
}
