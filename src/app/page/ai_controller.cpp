#include "app/page/ai_controller.h"

#include "ai/ai_prompt.h"
#include "ai/ai_safety_checker.h"
#include "app/operation_hub.h"
#include "app/page/active_popup.h"
#include "app/page/dialog_dropdown.h"
#include "app/page/page_context.h"
#include "browser/browser_controller.h"
#include "clipboard/text_clipboard.h"
#include "fs/location.h"
#include "i18n/i18n.h"
#include "operations/create_service.h"
#include "operations/trash_service.h"
#include "render/scene/input_dispatcher.h"
#include "ui/browser/file_error_text.h"
#include "ui/controls/input.h"
#include "ui/dialogs/ai_panel_dialog.h"
#include "wayland/popup_surface.h"

#include <algorithm>
#include <cctype>
#include <expected>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace {
  using luciole::ai::AiStatusLevel;
  constexpr int kMaxStepsPerTurn = 32;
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

  // Text shown for a side-question answer: its Reply content when the model obeyed the side
  // instruction, otherwise the raw model text so the answer is never silently dropped.
  std::string extractSideReplyText(const std::string& raw) {
    const auto actions = luciole::ai::parseAiActions(raw);
    if (!actions) {
      return raw;
    }
    std::string text;
    for (const auto& action : *actions) {
      if (action.kind == luciole::ai::AiActionKind::Reply) {
        if (!text.empty()) {
          text += "\n\n";
        }
        text += action.content;
      }
    }
    return text.empty() ? raw : text;
  }

} // namespace

AiController::AiController(PageContext& page) : m_page(page) {
  m_config.setChangedCallback([this] { onConfigChanged(); });
}

AiController::~AiController() {
  m_config.setChangedCallback({});
  resetSideQuestion();
  ++m_generation;
  if (m_request) {
    m_request->cancel();
  }
  if (m_execution) {
    m_execution->cancel();
  }
  if (m_write && m_write->job && m_write->job->running()) {
    m_write->job->cancel();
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
  m_dialog->setProfiles(cfg.profileList(), cfg.activeProfileName());
  if (!cfg.enabled) {
    m_dialog->setStatus(AiStatusLevel::Error);
  } else if (!m_busy) {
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
  if (m_side) {
    // The main task finished while a side question is still being answered: let the answer arrive
    // first, then close the turn so both messages keep their context.
    m_pendingResume = PendingResume::FinishTurn;
    return;
  }
  flushSideHistory();
  setBusy(false);
  if (m_dialog != nullptr) {
    m_dialog->setStatus(AiStatusLevel::Ready);
  }
  layoutPopup();
}

void AiController::flushSideHistory() {
  if (m_sideHistory.empty()) {
    return;
  }
  for (auto& message : m_sideHistory) {
    m_history.push_back(std::move(message));
  }
  m_sideHistory.clear();
}

void AiController::resetSideQuestion() {
  ++m_sideGeneration;
  if (m_side) {
    if (m_side->request) {
      m_side->request->cancel();
    }
    m_side.reset();
  }
  m_sideHistory.clear();
  m_pendingResume = PendingResume::None;
}

void AiController::resumeAfterSideQuestion() {
  const PendingResume resume = m_pendingResume;
  m_pendingResume = PendingResume::None;
  if (resume == PendingResume::RequestStep) {
    requestStep();
  } else if (resume == PendingResume::FinishTurn) {
    finishTurn();
  }
}

void AiController::startSideQuestion() {
  if (m_dialog == nullptr || !m_side) {
    return;
  }
  const auto config = m_config.config();
  std::string error = luciole::ai::AiClient::validateConfig(config);
  if (!config.enabled) {
    error = i18n::tr("ai.error.disabled");
  }
  if (!error.empty()) {
    if (m_side->request) {
      m_side->request->cancel();
    }
    m_side.reset();
    ++m_sideGeneration;
    m_dialog->addToolMessage(i18n::tr("ai.chat.tool.request-failed", "detail", error), true);
    resumeAfterSideQuestion();
    layoutPopup();
    return;
  }
  if (m_side->request) {
    m_side->request->cancel();
    m_side->request.reset();
  }
  std::vector<luciole::ai::AiMessage> messages = m_history;
  // Hide the not-yet-finished tool action from the side request so the model answers only the new
  // question instead of repeating the running action.
  if (!messages.empty() && messages.back().role == "assistant") {
    messages.pop_back();
  }
  for (const auto& message : m_sideHistory) {
    messages.push_back(message);
  }
  for (const auto& message : m_side->messages) {
    messages.push_back(message);
  }
  std::string systemPrompt = luciole::ai::buildAiSystemPrompt(config, m_context);
  systemPrompt += "\n\n用户在你执行任务的过程中插入了一个新问题。请只针对这个新问题输出单个 "
                  "{\"type\":\"reply\",\"content\":\"...\"} JSON 对象，不要调用任何工具，也不要重复之前的操作；"
                  "之前未完成的任务会在回答之后继续，不要主动中断或放弃它。";
  const std::uint64_t serial = ++m_sideGeneration;
  const std::weak_ptr<int> lifetime = m_lifetime;
  m_side->request = luciole::ai::AiClient::chatAsync(
      config, std::move(systemPrompt), std::move(messages),
      [this, lifetime, serial](std::expected<std::string, std::string> result) {
        if (lifetime.expired() || serial != m_sideGeneration || !m_side || m_dialog == nullptr) {
          return;
        }
        m_side->request.reset();
        if (!result) {
          if (result.error() != i18n::tr("ai.error.cancelled")) {
            m_dialog->addToolMessage(i18n::tr("ai.chat.tool.request-failed", "detail", result.error()), true);
          }
          m_side.reset();
          resumeAfterSideQuestion();
          layoutPopup();
          return;
        }
        m_dialog->addAssistantMessage(extractSideReplyText(*result));
        auto pending = std::move(m_side->messages);
        m_side.reset();
        for (auto& message : pending) {
          m_sideHistory.push_back(std::move(message));
        }
        m_sideHistory.push_back({.role = "assistant", .content = *result, .attachments = {}});
        resumeAfterSideQuestion();
        layoutPopup();
      }
  );
}

void AiController::appendBatchResult(const std::string& text) {
  if (!m_batchResults.empty()) {
    m_batchResults += "\n\n";
  }
  m_batchResults += text;
}

void AiController::appendToolResult(
    const std::string& text, const std::vector<luciole::ai::AiAttachment>& attachments
) {
  if (!attachments.empty()) {
    // Keep the context bounded while the assistant works with screenshots: a new tool-result image
    // replaces the images of earlier read_image tool results. Images attached by the user stay untouched.
    for (auto& message : m_history) {
      if (message.role == "user" && message.content.starts_with("[工具结果]") && !message.attachments.empty()) {
        message.attachments.clear();
      }
    }
  }
  std::string content = "[工具结果]\n";
  content += text;
  if (content.size() > kMaxToolResultChars) {
    content.resize(kMaxToolResultChars);
    content += "\n…（工具结果过长，已截断）";
  }
  m_history.push_back({.role = "user", .content = std::move(content), .attachments = attachments});
}

void AiController::clearInterruptedWork() {
  if (m_request) {
    m_request->cancel();
    m_request.reset();
  }
  if (m_execution) {
    m_execution->cancel();
    m_execution.reset();
  }
  ++m_generation;
  resetSideQuestion();
  if (m_write && m_write->job && m_write->job->running()) {
    m_write->job->cancel();
  }
  m_write.reset();
  m_writeDirty = false;
  m_pending.reset();
  m_queue.clear();
  m_queueIndex = 0;
  m_batchResults.clear();
  m_batchAttachments.clear();
  if (m_dialog != nullptr) {
    m_dialog->setConfirmationVisible(false);
  }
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
  if (m_write && m_write->job && m_write->job->running()) {
    m_write->job->cancel();
  }
  m_write.reset();
  m_writeDirty = false;
  resetSideQuestion();
  m_history.clear();
  m_queue.clear();
  m_queueIndex = 0;
  m_batchResults.clear();
  m_batchAttachments.clear();
  m_pending.reset();
  m_steps = 0;
  m_busy = false;

  auto root = std::make_unique<AiPanelDialog>(
      [this](const std::string& value, const std::vector<luciole::ai::AiAttachment>& attachments) {
        send(value, attachments);
      },
      [this] { stop(); }, [this] { confirmPending(); }, [this] { cancelPending(); }, [this] { m_page.dismissPopup(); },
      [this](const std::string& name) { selectProfile(name); }, [this] { return pasteFromClipboard(); },
      [this](const std::string& path) { addAttachmentFromPath(path); }
  );
  auto* dialog = root.get();
  dialog->setContext(m_context.currentDirectory, m_context.selectedFiles);
  dialog->setProfiles(m_config.config().profileList(), m_config.config().activeProfileName());
  dialog->addToolMessage(i18n::tr("ai.chat.welcome"));
  if (!trimCopy(instruction).empty()) {
    dialog->setInstruction(instruction, true);
  }
  root->setPopupContext(&m_page.dialogDropdown());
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
    if (m_write && m_write->job && m_write->job->running()) {
      m_write->job->cancel();
    }
    m_dialog = nullptr;
    m_request.reset();
    m_execution.reset();
    m_write.reset();
    m_writeDirty = false;
    resetSideQuestion();
    m_pending.reset();
    m_queue.clear();
    m_queueIndex = 0;
    m_batchResults.clear();
    m_batchAttachments.clear();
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

void AiController::selectProfile(const std::string& name) {
  if (m_dialog == nullptr) {
    return;
  }
  luciole::ai::AiConfig next = m_config.config();
  if (!next.selectProfile(name)) {
    m_dialog->setProfiles(m_config.config().profileList(), m_config.config().activeProfileName());
    return;
  }
  std::string error;
  if (!saveConfig(next, error)) {
    m_dialog->addToolMessage(i18n::tr("ai.error.profile-save", "detail", error), true);
    m_dialog->setProfiles(m_config.config().profileList(), m_config.config().activeProfileName());
    layoutPopup();
    return;
  }
  const auto& saved = m_config.config();
  m_dialog->setProfiles(saved.profileList(), saved.activeProfileName());
  m_dialog->addToolMessage(
      i18n::tr("ai.chat.profile-switched", "profile", luciole::ai::profileDisplayText(saved.currentProfile()))
  );
  layoutPopup();
}

void AiController::stop() {
  if (m_dialog == nullptr) {
    return;
  }
  clearInterruptedWork();
  setBusy(false);
  m_dialog->setStatus(m_config.config().enabled ? AiStatusLevel::Ready : AiStatusLevel::Error);
  m_dialog->addToolMessage(i18n::tr("ai.chat.tool.cancelled"));
  layoutPopup();
}

void AiController::send(const std::string& text, const std::vector<luciole::ai::AiAttachment>& attachments) {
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
  if (cleaned.empty() && attachments.empty()) {
    return;
  }
  m_dialog->addUserMessage(cleaned, attachments);
  const luciole::ai::AiMessage message{
      .role = "user",
      .content = cleaned.empty() ? i18n::tr("ai.chat.attachment-only-prompt") : cleaned,
      .attachments = attachments
  };

  // The model is generating a reply: cancel only that in-flight HTTP request and ask again with the
  // new question appended. Task history, batches and pending work stay untouched so nothing is lost.
  if (m_request) {
    m_request->cancel();
    m_request.reset();
    ++m_generation;
    m_dialog->addToolMessage(i18n::tr("ai.chat.merged"));
    m_history.push_back(message);
    m_steps = 0;
    requestStep();
    return;
  }
  // A tool action, file write or confirmation is in progress: never cancel or discard it. Answer the
  // new question on the side while the task keeps running; the answer is merged into the history and
  // the task resumes automatically afterwards until it finishes or the user presses Stop.
  if (m_side || m_execution || m_write || m_pending || !m_queue.empty() || m_busy) {
    if (!m_side) {
      m_side = SideQuestion{};
    }
    m_side->messages.push_back(message);
    m_dialog->addToolMessage(i18n::tr("ai.chat.side-question"));
    startSideQuestion();
    layoutPopup();
    return;
  }
  m_history.push_back(message);
  m_steps = 0;
  requestStep();
}

bool AiController::pasteFromClipboard() {
  if (m_dialog == nullptr) {
    return false;
  }
  auto& clipboard = m_page.clipboard();
  const std::weak_ptr<int> lifetime = m_lifetime;
  if (clipboard.hasImage()) {
    clipboard.requestImage([this, lifetime](std::optional<luciole::ClipboardImage> image) {
      if (lifetime.expired() || m_dialog == nullptr) {
        return;
      }
      if (!image) {
        m_dialog->addToolMessage(i18n::tr("ai.chat.attachment-clipboard-failed"), true);
        layoutPopup();
        return;
      }
      addPendingAttachment(
          luciole::ai::makeImageAttachment("clipboard." + image->extension, image->extension, image->bytes)
      );
    });
    return true;
  }
  if (clipboard.hasFiles()) {
    clipboard.requestFiles([this, lifetime](std::optional<luciole::ClipboardFiles> files) {
      if (lifetime.expired() || m_dialog == nullptr) {
        return;
      }
      if (!files || files->payload.locations.empty()) {
        m_dialog->addToolMessage(i18n::tr("ai.chat.attachment-clipboard-failed"), true);
        layoutPopup();
        return;
      }
      bool loadedAny = false;
      for (const auto& location : files->payload.locations) {
        const auto path = location.nativePath();
        if (!path) {
          continue;
        }
        loadedAny = true;
        addPendingAttachment(luciole::ai::loadAttachmentFromFile(*path));
      }
      if (!loadedAny) {
        m_dialog->addToolMessage(i18n::tr("ai.chat.attachment-clipboard-failed"), true);
        layoutPopup();
      }
    });
    return true;
  }
  return false;
}

void AiController::addAttachmentFromPath(const std::string& path) {
  if (m_dialog == nullptr) {
    return;
  }
  std::filesystem::path requested(path);
  if (requested.is_relative()) {
    requested = std::filesystem::path(m_context.currentDirectory) / requested;
  }
  std::error_code ec;
  auto resolved = std::filesystem::weakly_canonical(requested, ec);
  if (ec || resolved.empty()) {
    resolved = requested.lexically_normal();
  }
  addPendingAttachment(luciole::ai::loadAttachmentFromFile(resolved.string()));
}

void AiController::addPendingAttachment(std::expected<luciole::ai::AiAttachment, std::string> attachment) {
  if (m_dialog == nullptr) {
    return;
  }
  if (!attachment) {
    m_dialog->addToolMessage(attachment.error(), true);
    layoutPopup();
    return;
  }
  if (!m_dialog->addPendingAttachment(*attachment)) {
    m_dialog->addToolMessage(
        i18n::tr("ai.attachment.error.too-many", "limit", static_cast<long>(luciole::ai::kMaxPendingAttachments)), true
    );
  }
  layoutPopup();
}

void AiController::requestStep() {
  if (m_dialog == nullptr) {
    return;
  }
  flushSideHistory();
  if (m_side) {
    // A side question is still being answered: wait for its answer and resume this step afterwards,
    // without cancelling the original task.
    m_pendingResume = PendingResume::RequestStep;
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
  if (m_pending) {
    m_pending.reset();
    m_dialog->setConfirmationVisible(false);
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
  auto actions = luciole::ai::parseAiActions(raw);
  if (!actions) {
    m_history.push_back({.role = "assistant", .content = raw, .attachments = {}});
    m_dialog->addToolMessage(i18n::tr("ai.chat.tool.parse-failed", "detail", actions.error()), true);
    appendToolResult(
        "无法解析你上一条回复：" + actions.error() + "。请只输出系统提示规定格式的 JSON 对象或 JSON 数组。"
    );
    requestStep();
    return;
  }
  m_history.push_back({.role = "assistant", .content = raw, .attachments = {}});
  if (actions->size() == 1 && actions->front().kind == luciole::ai::AiActionKind::Reply) {
    m_dialog->addAssistantMessage(actions->front().content);
    finishTurn();
    return;
  }
  m_queue = std::move(*actions);
  m_queueIndex = 0;
  m_batchResults.clear();
  m_batchAttachments.clear();
  runNextAction();
}

void AiController::abortBatch(const std::string& toolText) {
  appendBatchResult(toolText);
  m_queueIndex = m_queue.size();
  runNextAction();
}

void AiController::finishBatch() {
  const std::string results = std::move(m_batchResults);
  auto attachments = std::move(m_batchAttachments);
  m_batchResults.clear();
  m_batchAttachments.clear();
  m_queue.clear();
  m_queueIndex = 0;
  if (m_dialog == nullptr) {
    return;
  }
  if (results.empty()) {
    finishTurn();
    return;
  }
  appendToolResult(results, attachments);
  requestStep();
}

void AiController::runNextAction() {
  while (m_dialog != nullptr && m_queueIndex < m_queue.size()) {
    const auto action = m_queue[m_queueIndex++];
    switch (action.kind) {
    case luciole::ai::AiActionKind::Reply:
      // parseAiActions rejects Reply inside a batch; handle defensively if it ever appears.
      m_dialog->addAssistantMessage(action.content);
      m_batchResults.clear();
      m_batchAttachments.clear();
      m_queue.clear();
      m_queueIndex = 0;
      finishTurn();
      return;
    case luciole::ai::AiActionKind::ReadFile:
    case luciole::ai::AiActionKind::ReadImage:
    case luciole::ai::AiActionKind::ListDirectory:
      // A failed or rejected step stops the rest of the batch: the model re-plans from the returned result.
      if (!runFileAction(action)) {
        m_queueIndex = m_queue.size();
      }
      break;
    case luciole::ai::AiActionKind::WriteFile:
      if (startWriteFile(action)) {
        return;
      }
      m_queueIndex = m_queue.size();
      break;
    case luciole::ai::AiActionKind::DeleteFile: {
      const auto confined = luciole::ai::confineAiPath(m_context.currentDirectory, action.path);
      if (!confined) {
        m_dialog->addToolMessage(i18n::tr("ai.error.path-outside", "path", action.path), true);
        appendBatchResult("删除文件被拒绝：路径超出当前工作目录：" + action.path);
        m_queueIndex = m_queue.size();
        break;
      }
      std::error_code ec;
      if (!std::filesystem::exists(*confined, ec)) {
        m_dialog->addToolMessage(i18n::tr("ai.chat.tool.delete-failed", "path", *confined, "detail", "missing"), true);
        appendBatchResult("删除文件失败：目标不存在：" + *confined);
        m_queueIndex = m_queue.size();
        break;
      }
      m_pending = PendingConfirmation{.action = action, .resolvedPath = *confined, .runScript = false};
      m_dialog->setConfirmationVisible(true, i18n::tr("ai.chat.confirm-delete", "path", *confined));
      setBusy(false);
      m_dialog->setStatus(AiStatusLevel::Busy);
      layoutPopup();
      return;
    }
    case luciole::ai::AiActionKind::RunScript:
      startScript(action);
      if (m_pending || m_execution) {
        return;
      }
      break;
    }
  }
  finishBatch();
}

bool AiController::runFileAction(const luciole::ai::AiAction& action) {
  const auto confined = luciole::ai::confineAiPath(m_context.currentDirectory, action.path);
  switch (action.kind) {
  case luciole::ai::AiActionKind::ReadFile: {
    if (!confined) {
      m_dialog->addToolMessage(i18n::tr("ai.error.path-outside", "path", action.path), true);
      appendBatchResult("读取文件被拒绝：路径超出当前工作目录：" + action.path);
      return false;
    }
    const auto result = luciole::ai::readAiFile(*confined);
    if (result.ok) {
      m_dialog->addToolMessage(
          i18n::tr("ai.chat.tool.read-ok", "path", *confined, "bytes", static_cast<long>(result.text.size()))
      );
      appendBatchResult("读取文件：" + *confined + "\n状态：成功\n内容：\n" + result.text);
    } else {
      m_dialog->addToolMessage(i18n::tr("ai.chat.tool.read-failed", "path", *confined, "detail", result.text), true);
      appendBatchResult("读取文件：" + *confined + "\n状态：失败\n原因：" + result.text);
    }
    return result.ok;
  }
  case luciole::ai::AiActionKind::ReadImage: {
    if (!confined) {
      m_dialog->addToolMessage(i18n::tr("ai.error.path-outside", "path", action.path), true);
      appendBatchResult("读取图片被拒绝：路径超出当前工作目录：" + action.path);
      return false;
    }
    auto attachment = luciole::ai::loadAttachmentFromFile(*confined);
    if (!attachment) {
      m_dialog->addToolMessage(
          i18n::tr("ai.chat.tool.read-image-failed", "path", *confined, "detail", attachment.error()), true
      );
      appendBatchResult("读取图片：" + *confined + "\n状态：失败\n原因：" + attachment.error());
      return false;
    }
    if (attachment->kind != luciole::ai::AiAttachmentKind::Image) {
      const std::string detail = i18n::tr("ai.attachment.error.unsupported-image", "name", attachment->name);
      m_dialog->addToolMessage(i18n::tr("ai.chat.tool.read-image-failed", "path", *confined, "detail", detail), true);
      appendBatchResult("读取图片：" + *confined + "\n状态：失败\n原因：" + detail);
      return false;
    }
    if (m_batchAttachments.size() >= luciole::ai::kMaxPendingAttachments) {
      const std::string detail =
          i18n::tr("ai.attachment.error.too-many", "limit", static_cast<long>(luciole::ai::kMaxPendingAttachments));
      m_dialog->addToolMessage(i18n::tr("ai.chat.tool.read-image-failed", "path", *confined, "detail", detail), true);
      appendBatchResult("读取图片：" + *confined + "\n状态：失败\n原因：" + detail);
      return false;
    }
    std::error_code ec;
    const auto fileSize = std::filesystem::file_size(*confined, ec);
    const auto bytes = ec ? static_cast<long>(attachment->data.size()) : static_cast<long>(fileSize);
    m_batchAttachments.push_back(std::move(*attachment));
    m_dialog->addToolMessage(i18n::tr("ai.chat.tool.read-image-ok", "path", *confined, "bytes", bytes));
    appendBatchResult(
        "读取图片："
        + *confined
        + "\n状态：成功\n说明：图片已作为视觉附件附在这条工具结果消息中，你可以直接看到图片内容。"
          "\n字节数："
        + std::to_string(bytes)
    );
    return true;
  }
  case luciole::ai::AiActionKind::ListDirectory: {
    if (!confined) {
      m_dialog->addToolMessage(i18n::tr("ai.error.path-outside", "path", action.path), true);
      appendBatchResult("列出目录被拒绝：路径超出当前工作目录：" + action.path);
      return false;
    }
    const auto result = luciole::ai::listAiDirectory(*confined);
    if (result.ok) {
      const auto count = static_cast<long>(result.text.empty() ? 0 : std::ranges::count(result.text, '\n') + 1);
      m_dialog->addToolMessage(i18n::tr("ai.chat.tool.list-ok", "path", *confined, "count", count));
      appendBatchResult("列出目录：" + *confined + "\n状态：成功\n内容：\n" + result.text);
    } else {
      m_dialog->addToolMessage(i18n::tr("ai.chat.tool.list-failed", "path", *confined, "detail", result.text), true);
      appendBatchResult("列出目录：" + *confined + "\n状态：失败\n原因：" + result.text);
    }
    return result.ok;
  }
  default:
    return false;
  }
}

bool AiController::startWriteFile(const luciole::ai::AiAction& action) {
  const auto confined = luciole::ai::confineAiPath(m_context.currentDirectory, action.path);
  if (!confined) {
    m_dialog->addToolMessage(i18n::tr("ai.error.path-outside", "path", action.path), true);
    appendBatchResult("写入文件被拒绝：路径超出当前工作目录：" + action.path);
    return false;
  }
  const std::filesystem::path target(*confined);
  std::error_code ec;
  if (std::filesystem::exists(target, ec)) {
    m_dialog->addToolMessage(i18n::tr("ai.error.overwrite-denied", "path", *confined), true);
    appendBatchResult("写入文件被拒绝：目标已存在，AI 不允许覆盖：" + *confined);
    return false;
  }
  const auto parent = target.parent_path();
  if (!std::filesystem::is_directory(parent, ec)) {
    m_dialog->addToolMessage(
        i18n::tr("ai.chat.tool.write-failed", "path", *confined, "detail", "parent directory missing"), true
    );
    appendBatchResult("写入文件失败：父目录不存在：" + parent.string());
    return false;
  }
  // Every AI write is a single native CreateService job: its CreateReceipt is recorded by
  // OperationHub, so Ctrl+Z reverses the creation through Luciole's own Undo/Redo stack.
  auto job = m_page.jobs().create<luciole::CreateService>(JobScope::Page);
  auto& creator = job->service<luciole::CreateService>();
  const std::weak_ptr<int> lifetime = m_lifetime;
  job->whenIdle([this, lifetime](OperationJob&) {
    if (!lifetime.expired()) {
      m_writeDirty = true;
    }
  });
  m_write = PendingWrite{
      .job = std::move(job),
      .path = *confined,
      .parentPath = parent.string(),
      .filename = target.filename().string(),
      .bytes = action.content.size(),
      .phase = PendingWrite::Phase::Preparing
  };
  m_writeDirty = false;
  if (!creator.prepareText(luciole::Location::fromPath(m_write->parentPath), action.content)) {
    m_write->job->whenIdle({});
    m_write.reset();
    m_dialog->addToolMessage(
        i18n::tr("ai.chat.tool.write-failed", "path", *confined, "detail", "create service busy"), true
    );
    appendBatchResult("写入文件失败：原生创建服务不可用：" + *confined);
    return false;
  }
  setBusy(true, i18n::tr("common.creating"));
  m_dialog->setStatus(AiStatusLevel::Busy);
  layoutPopup();
  return true;
}

void AiController::onFrame() {
  if (!std::exchange(m_writeDirty, false)) {
    return;
  }
  if (!m_write || !m_write->job) {
    return;
  }
  if (m_dialog == nullptr) {
    if (m_write->job->running()) {
      m_write->job->cancel();
    }
    m_write.reset();
    return;
  }
  auto& job = *m_write->job;
  if (job.running()) {
    return;
  }
  auto& creator = job.service<luciole::CreateService>();
  const auto& snapshot = creator.snapshot();
  const auto errorDetail = [&snapshot] {
    return snapshot.error ? luciole::nameErrorText(*snapshot.error, i18n::tr("create.error.destination-gone"))
                          : std::string(i18n::tr("create.error.destination-unavailable"));
  };
  if (m_write->phase == PendingWrite::Phase::Preparing) {
    if (snapshot.status == luciole::CreateStatus::Ready) {
      m_write->phase = PendingWrite::Phase::Creating;
      const std::weak_ptr<int> lifetime = m_lifetime;
      job.whenIdle([this, lifetime](OperationJob&) {
        if (!lifetime.expired()) {
          m_writeDirty = true;
        }
      });
      m_page.jobs().follow(job);
      if (!creator.create(m_write->filename)) {
        const auto detail = errorDetail();
        const auto path = m_write->path;
        const auto bytes = m_write->bytes;
        finishWriteFile(false, detail, path, bytes);
      }
      return;
    }
    if (snapshot.status == luciole::CreateStatus::Error || snapshot.status == luciole::CreateStatus::Cancelled) {
      const auto detail = errorDetail();
      const auto path = m_write->path;
      const auto bytes = m_write->bytes;
      finishWriteFile(false, detail, path, bytes);
    }
    return;
  }
  const bool created =
      snapshot.status == luciole::CreateStatus::Succeeded || snapshot.status == luciole::CreateStatus::Partial;
  const auto detail = snapshot.status == luciole::CreateStatus::Partial ? errorDetail() : std::string{};
  const auto path = m_write->path;
  const auto bytes = m_write->bytes;
  finishWriteFile(created, created ? detail : errorDetail(), path, bytes);
}

void AiController::finishWriteFile(bool ok, const std::string& detail, const std::string& path, std::size_t bytes) {
  m_write.reset();
  m_writeDirty = false;
  if (m_dialog == nullptr) {
    return;
  }
  if (ok) {
    m_dialog->addToolMessage(i18n::tr("ai.chat.tool.write-ok", "path", path, "bytes", static_cast<long>(bytes)));
    std::string status = detail.empty() ? "状态：已纳入原生 Undo 栈（Ctrl+Z 可撤销）"
                                        : "状态：文件已创建，但清理临时目录失败：" + detail;
    appendBatchResult("写入文件：" + path + "\n" + status + "\n字节数：" + std::to_string(bytes));
    m_page.browser().refresh();
  } else {
    m_dialog->addToolMessage(i18n::tr("ai.chat.tool.write-failed", "path", path, "detail", detail), true);
    appendBatchResult("写入文件失败：" + path + "\n原因：" + detail);
    m_queueIndex = m_queue.size();
  }
  runNextAction();
}

void AiController::startScript(const luciole::ai::AiAction& action) {
  const auto assessment = luciole::ai::assessAiScript(action.script, m_context.currentDirectory);
  m_dialog->addScriptMessage(action.script, false);
  std::string lines;
  for (const auto& point : assessment.riskPoints) {
    if (!lines.empty()) {
      lines += '\n';
    }
    lines += "⚠ " + point;
  }
  for (const auto& blocker : assessment.blockers) {
    if (!lines.empty()) {
      lines += '\n';
    }
    lines += "✕ " + blocker;
  }
  if (!lines.empty()) {
    m_dialog->addToolMessage(lines, assessment.level == luciole::ai::ScriptRiskLevel::Blocked);
  }
  if (assessment.level == luciole::ai::ScriptRiskLevel::Blocked) {
    appendBatchResult("脚本被安全策略拒绝，未执行：\n" + lines);
    m_queueIndex = m_queue.size();
    return;
  }
  if (assessment.level == luciole::ai::ScriptRiskLevel::Risky) {
    // Risky scripts need an explicit confirmation that lists the concrete risk points above.
    m_pending = PendingConfirmation{.action = action, .resolvedPath = {}, .runScript = true};
    m_dialog->setConfirmationVisible(true, i18n::tr("ai.chat.confirm-script"));
    setBusy(false);
    m_dialog->setStatus(AiStatusLevel::Busy);
    layoutPopup();
    return;
  }
  executeScript(action, false);
}

void AiController::executeScript(const luciole::ai::AiAction& action, bool userConfirmed) {
  if (m_dialog == nullptr) {
    return;
  }
  const auto config = m_config.config();
  if (!config.enabled) {
    m_dialog->addToolMessage(i18n::tr("ai.error.disabled"), true);
    m_batchResults.clear();
    m_batchAttachments.clear();
    m_queue.clear();
    m_queueIndex = 0;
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
  setBusy(true, i18n::tr("ai.status.running"));
  m_dialog->setStatus(AiStatusLevel::Busy);
  layoutPopup();
  m_execution = luciole::ai::AiExecutor::executeAsync(
      m_context.currentDirectory, action.script.language, action.script.script, userConfirmed,
      [this, lifetime, serial](const luciole::ai::ExecutionResult& result) {
        if (lifetime.expired() || serial != m_generation || m_dialog == nullptr) {
          return;
        }
        m_execution.reset();
        m_dialog->addExecutionMessage(result);
        std::string tool = "脚本执行结果：退出码 " + std::to_string(result.exitCode);
        if (result.cancelled) {
          tool += "（已取消）";
        }
        tool += "\nstdout:\n";
        tool += result.stdoutText.empty() ? "（无输出）" : result.stdoutText;
        tool += "\nstderr:\n";
        tool += result.stderrText.empty() ? "（无输出）" : result.stderrText;
        appendBatchResult(tool);
        m_page.browser().refresh();
        if (result.cancelled || result.exitCode != 0) {
          m_queueIndex = m_queue.size();
        }
        runNextAction();
      }
  );
}

void AiController::trashPath(const std::string& path) {
  if (m_dialog == nullptr) {
    return;
  }
  auto job = m_page.jobs().create<luciole::TrashService>();
  if (!job) {
    m_dialog->addToolMessage(i18n::tr("ai.chat.tool.delete-failed", "path", path, "detail", "job unavailable"), true);
    abortBatch("删除文件失败：无法创建原生删除任务：" + path);
    return;
  }
  std::vector<luciole::Location> sources;
  sources.push_back(luciole::Location::fromPath(path));
  if (!job->service<luciole::TrashService>().prepare(std::move(sources))) {
    m_dialog->addToolMessage(i18n::tr("ai.chat.tool.delete-failed", "path", path, "detail", "trash busy"), true);
    abortBatch("删除文件失败：原生回收站服务不可用：" + path);
    return;
  }
  const std::uint64_t serial = m_generation;
  const std::weak_ptr<int> lifetime = m_lifetime;
  job->whenFinished([this, lifetime, serial, path](OperationJob& done) {
    if (lifetime.expired() || serial != m_generation || m_dialog == nullptr) {
      return;
    }
    const auto& snapshot = done.service<luciole::TrashService>().snapshot();
    const bool ok = snapshot.status == luciole::TrashStatus::Finished
        && !snapshot.results.empty()
        && std::ranges::all_of(snapshot.results, [](const auto& item) {
                      return item.outcome == luciole::TrashOutcome::Trashed;
                    });
    if (ok) {
      m_dialog->addToolMessage(i18n::tr("ai.chat.tool.delete-ok", "path", path));
      appendBatchResult("删除文件：" + path + "\n状态：已移入回收站（Ctrl+Z 可撤销）");
      m_page.browser().refresh();
      runNextAction();
      return;
    }
    m_dialog->addToolMessage(i18n::tr("ai.chat.tool.delete-failed", "path", path, "detail", "trash failed"), true);
    appendBatchResult("删除文件：" + path + "\n状态：失败\n原因：未能移入回收站");
    m_queueIndex = m_queue.size();
    runNextAction();
  });
  setBusy(true, i18n::tr("ai.chat.status.deleting"));
  m_dialog->setStatus(AiStatusLevel::Busy);
  layoutPopup();
}

void AiController::confirmPending() {
  if (m_dialog == nullptr || m_busy || m_execution || !m_pending) {
    return;
  }
  const auto pending = std::move(*m_pending);
  m_pending.reset();
  m_dialog->setConfirmationVisible(false);
  if (pending.runScript) {
    executeScript(pending.action, true);
  } else {
    trashPath(pending.resolvedPath);
  }
}

void AiController::cancelPending() {
  if (m_dialog == nullptr || !m_pending) {
    return;
  }
  const auto pending = std::move(*m_pending);
  m_pending.reset();
  m_dialog->setConfirmationVisible(false);
  if (pending.runScript) {
    m_dialog->addToolMessage(i18n::tr("ai.chat.tool.script-cancelled"));
    abortBatch("用户取消了脚本执行，未运行脚本。");
  } else {
    m_dialog->addToolMessage(i18n::tr("ai.chat.tool.delete-cancelled", "path", pending.resolvedPath));
    abortBatch("用户取消了删除：" + pending.resolvedPath);
  }
}
