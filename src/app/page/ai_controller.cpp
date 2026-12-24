#include "app/page/ai_controller.h"

#include "ai/ai_context.h"
#include "ai/ai_prompt.h"
#include "ai/ai_safety_checker.h"
#include "ai/ai_session.h"
#include "app/operation_hub.h"
#include "app/page/active_popup.h"
#include "app/page/dialog_dropdown.h"
#include "app/page/page_context.h"
#include "browser/browser_controller.h"
#include "clipboard/text_clipboard.h"
#include "fs/location.h"
#include "i18n/i18n.h"
#include "operations/create_service.h"
#include "operations/rename_service.h"
#include "operations/transfer_service.h"
#include "operations/trash_service.h"
#include "render/scene/input_dispatcher.h"
#include "ui/browser/file_error_text.h"
#include "ui/controls/input.h"
#include "ui/dialogs/ai_panel_dialog.h"
#include "wayland/popup_surface.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <expected>
#include <filesystem>
#include <glib.h>
#include <set>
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

  std::int64_t nowSeconds() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
  }

  // Per-request dynamic context goes at the very end of the message list. Keeping the static system
  // prompt and the retained conversation prefix untouched lets OpenAI-compatible backends reuse their
  // cached KV prefix across turns (and even across folders), reducing billing and time to first token.
  void appendDynamicContext(std::vector<luciole::ai::AiMessage>& messages, const std::string& suffix) {
    if (suffix.empty()) {
      return;
    }
    if (!messages.empty() && messages.back().role == "user" && messages.back().toolCalls.empty()) {
      messages.back().content += "\n\n";
      messages.back().content += suffix;
      return;
    }
    messages.push_back({.role = "user", .content = suffix, .attachments = {}});
  }

  // Text shown for a side-question answer: its Reply content when the model obeyed the side
  // instruction. Tool actions returned by a side answer are never executed and never shown as raw JSON.
  std::string extractSideReplyText(const std::string& raw) {
    const auto actions = luciole::ai::parseAiActions(raw);
    if (!actions) {
      return i18n::tr("ai.chat.side-question-unanswered");
    }
    std::string text;
    for (const auto& action : *actions) {
      if (action.kind != luciole::ai::AiActionKind::Reply) {
        continue;
      }
      if (!text.empty()) {
        text += "\n\n";
      }
      text += action.content;
    }
    if (text.empty()) {
      return i18n::tr("ai.chat.side-question-unanswered");
    }
    return text;
  }

  // Converts one native tool call into a regular AI action so both modes share the execution pipeline.
  std::expected<luciole::ai::AiAction, std::string> toolActionFromCall(const luciole::ai::AiToolCall& call) {
    static const std::set<std::string> allowed = {
        "read_file", "read_image", "write_file", "edit_file",    "list_directory", "delete_file", "move",
        "copy",      "rename",     "mkdir",      "search_files", "web_search",     "run_script",
    };
    if (!allowed.contains(call.name)) {
      return std::unexpected("unknown tool: " + call.name);
    }
    const std::string args = trimCopy(call.arguments);
    if (!args.empty() && args.front() != '{') {
      return std::unexpected("arguments must be a JSON object");
    }
    std::string combined = R"({"type":")";
    combined += call.name;
    combined += '"';
    if (args.empty()) {
      combined += '}';
    } else {
      combined += ',';
      combined += args.substr(1);
    }
    auto parsed = luciole::ai::parseAiActions(combined);
    if (!parsed) {
      return std::unexpected(parsed.error());
    }
    if (parsed->size() != 1 || parsed->front().kind == luciole::ai::AiActionKind::Reply) {
      return std::unexpected("not a tool action");
    }
    return parsed->front();
  }

  // Short human-readable label for one planned action, shown in the batch plan bubble.
  std::string describeAction(const luciole::ai::AiAction& action) {
    using luciole::ai::AiActionKind;
    const std::string path = action.path.empty() ? std::string(".") : action.path;
    switch (action.kind) {
    case AiActionKind::Reply:
      return action.content;
    case AiActionKind::ReadFile:
      return i18n::tr("ai.plan.read", "path", path);
    case AiActionKind::ReadImage:
      return i18n::tr("ai.plan.read-image", "path", path);
    case AiActionKind::ListDirectory:
      return i18n::tr("ai.plan.list", "path", path);
    case AiActionKind::SearchFiles:
      return i18n::tr("ai.plan.search", "path", path);
    case AiActionKind::WebSearch:
      return i18n::tr("ai.plan.web-search", "query", action.query);
    case AiActionKind::WriteFile:
      return i18n::tr("ai.plan.write", "path", path);
    case AiActionKind::EditFile:
      return i18n::tr("ai.plan.edit", "path", path);
    case AiActionKind::MakeDirectory:
      return i18n::tr("ai.plan.mkdir", "path", path);
    case AiActionKind::MovePath:
      return i18n::tr("ai.plan.move", "path", path, "destination", action.destination);
    case AiActionKind::CopyPath:
      return i18n::tr("ai.plan.copy", "path", path, "destination", action.destination);
    case AiActionKind::RenamePath:
      return i18n::tr("ai.plan.rename", "path", path, "destination", action.destination);
    case AiActionKind::DeleteFile:
      return i18n::tr("ai.plan.delete", "path", path);
    case AiActionKind::RunScript:
      return i18n::tr("ai.plan.script", "language", action.script.language);
    }
    return {};
  }

} // namespace

AiController::AiController(PageContext& page) : m_page(page) {
  m_knowledge.rebuild(m_config.config().knowledgeDirs);
  m_config.setChangedCallback([this] { onConfigChanged(); });
}

AiController::~AiController() {
  m_config.setChangedCallback({});
  resetSideQuestion();
  ++m_generation;
  if (m_request) {
    m_request->cancel();
  }
  if (m_webSearchCancel) {
    m_webSearchCancel->cancel();
  }
  if (m_execution) {
    m_execution->cancel();
  }
  if (m_write && m_write->job && m_write->job->running()) {
    m_write->job->cancel();
  }
  if (m_rename && m_rename->job && m_rename->job->running()) {
    m_rename->job->cancel();
  }
  if (m_transfer && m_transfer->job && m_transfer->job->running()) {
    m_transfer->job->cancel();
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
  m_knowledge.rebuild(m_config.config().knowledgeDirs);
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
  m_retryable = false;
  if (m_dialog != nullptr) {
    m_dialog->setRetryVisible(false);
    m_dialog->setContinueVisible(false);
    m_dialog->setTurnActionsVisible(!m_history.empty());
  }
  syncSessionFromHistory();
  saveSessions();
  updateSessionList();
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
  std::string systemPrompt = luciole::ai::buildAiSystemPrompt(config);
  appendDynamicContext(messages, luciole::ai::buildAiRequestContextSuffix(m_context));
  appendDynamicContext(
      messages,
      "用户在你执行任务的过程中插入了一个新问题。请只针对这个新问题输出单个 "
      "{\"type\":\"reply\",\"content\":\"...\"} JSON 对象，不要调用任何工具，也不要重复之前的操作；"
      "之前未完成的任务会在回答之后继续，不要主动中断或放弃它。"
  );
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
  if (m_nativeBatch) {
    appendNativeResult(text);
    return;
  }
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
  if (m_rename && m_rename->job && m_rename->job->running()) {
    m_rename->job->cancel();
  }
  m_rename.reset();
  m_renameDirty = false;
  if (m_transfer && m_transfer->job && m_transfer->job->running()) {
    m_transfer->job->cancel();
  }
  m_transfer.reset();
  m_transferDirty = false;
  m_pending.reset();
  m_queue.clear();
  m_queueToolCallIds.clear();
  m_nativeCallIds.clear();
  m_nativeResults.clear();
  m_nativeBatch = false;
  m_currentToolCallId.clear();
  m_streamActive = false;
  m_streamVisible = false;
  m_streamRaw.clear();
  m_retryable = false;
  m_queueIndex = 0;
  m_batchResults.clear();
  m_batchAttachments.clear();
  if (m_dialog != nullptr) {
    m_dialog->endStreaming();
    m_dialog->setConfirmationVisible(false);
    m_dialog->setRetryVisible(false);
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
  if (m_rename && m_rename->job && m_rename->job->running()) {
    m_rename->job->cancel();
  }
  m_rename.reset();
  m_renameDirty = false;
  if (m_transfer && m_transfer->job && m_transfer->job->running()) {
    m_transfer->job->cancel();
  }
  m_transfer.reset();
  m_transferDirty = false;
  resetSideQuestion();
  m_queue.clear();
  m_queueToolCallIds.clear();
  m_nativeCallIds.clear();
  m_nativeResults.clear();
  m_nativeBatch = false;
  m_currentToolCallId.clear();
  m_streamActive = false;
  m_streamVisible = false;
  m_streamRaw.clear();
  m_retryable = false;
  m_queueIndex = 0;
  m_batchResults.clear();
  m_batchAttachments.clear();
  m_pending.reset();
  m_steps = 0;
  m_busy = false;
  m_usage = {};
  // Restore the most recent session for this directory (or start a fresh one).
  m_sessions = luciole::ai::loadAiSessionsForDirectory(cwd, luciole::ai::aiSessionsDirectory());
  m_sessionDirectory = cwd;
  // Older sessions may have been titled with the injected translate prompt; re-derive visible titles.
  for (auto& session : m_sessions) {
    for (const auto& message : session.messages) {
      if (message.role == "user" && !message.content.starts_with("[工具结果]")) {
        const std::string title = luciole::ai::aiSessionTitle(luciole::ai::aiUserVisibleText(message));
        if (!title.empty()) {
          session.title = title;
          break;
        }
      }
    }
  }
  if (m_sessions.empty()) {
    luciole::ai::AiSession session;
    session.id = luciole::ai::newAiSessionId();
    session.updatedAt = nowSeconds();
    m_sessions.push_back(std::move(session));
  }
  m_sessionId = m_sessions.front().id;
  m_history = m_sessions.front().messages;

  auto root = std::make_unique<AiPanelDialog>(
      [this](const std::string& value, const std::vector<luciole::ai::AiAttachment>& attachments) {
        send(value, attachments);
      },
      [this] { stop(); }, [this] { confirmPending(); }, [this] { cancelPending(); },
      [this] {
        syncSessionFromHistory();
        saveSessions();
        m_page.dismissPopup();
      },
      [this](const std::string& name) { selectProfile(name); }, [this] { return pasteFromClipboard(); },
      [this](const std::string& path) { addAttachmentFromPath(path); },
      [this](const std::string& id) { selectSession(id); }, [this] { newSession(); }, [this] { exportSession(); },
      [this] { retryLastRequest(); }, [this] { translate(); }, [this] { deleteSession(); }
  );
  auto* dialog = root.get();
  dialog->setContinueHandler([this] { continueRequest(); });
  dialog->setTurnActions([this] { regenerateLastReply(); }, [this] { editLastUserMessage(); });
  dialog->setContext(m_context.currentDirectory, m_context.selectedFiles);
  dialog->setProfiles(m_config.config().profileList(), m_config.config().activeProfileName());
  if (!trimCopy(instruction).empty()) {
    dialog->setInstruction(instruction, true);
  }
  root->setPopupContext(&m_page.dialogDropdown());
  m_page.showDialog(std::move(root), DialogWidth::Large, PopupDismiss::Explicit);
  if (!m_page.popupSurface()) {
    return;
  }
  m_dialog = dialog;
  updateSessionList();
  replaySession();
  if (m_history.empty()) {
    m_dialog->addToolMessage(i18n::tr("ai.chat.welcome"));
  }
  updateUsageText();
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
    if (m_rename && m_rename->job && m_rename->job->running()) {
      m_rename->job->cancel();
    }
    if (m_transfer && m_transfer->job && m_transfer->job->running()) {
      m_transfer->job->cancel();
    }
    syncSessionFromHistory();
    saveSessions();
    if (m_dialog != nullptr) {
      m_dialog->endStreaming();
    }
    m_dialog = nullptr;
    m_request.reset();
    m_execution.reset();
    m_write.reset();
    m_writeDirty = false;
    m_rename.reset();
    m_renameDirty = false;
    m_transfer.reset();
    m_transferDirty = false;
    resetSideQuestion();
    m_pending.reset();
    m_queue.clear();
    m_queueToolCallIds.clear();
    m_nativeCallIds.clear();
    m_nativeResults.clear();
    m_nativeBatch = false;
    m_currentToolCallId.clear();
    m_streamActive = false;
    m_streamVisible = false;
    m_streamRaw.clear();
    m_retryable = false;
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

void AiController::refreshContext() {
  const auto location = m_page.locationBrowser().model().snapshot().location;
  if (!location || location->isTrash() || !location->nativePath()) {
    return;
  }
  const std::string directory = *location->nativePath();
  auto& model = m_page.browser().model();
  std::vector<std::string> selected;
  for (const auto id : model.selectedIds()) {
    if (const auto* entry = model.entry(id)) {
      selected.push_back(entry->name);
    }
  }
  if (m_context.currentDirectory == directory && m_context.selectedFiles == selected) {
    return;
  }
  m_context.currentDirectory = directory;
  m_context.selectedFiles = std::move(selected);
  if (m_dialog != nullptr) {
    m_dialog->setContext(m_context.currentDirectory, m_context.selectedFiles);
  }
}

void AiController::updateUsageText() {
  if (m_dialog == nullptr) {
    return;
  }
  if (!m_usage.valid) {
    m_dialog->setUsageText({});
    return;
  }
  std::string text = i18n::tr(
      "ai.chat.usage", "prompt", m_usage.promptTokens, "completion", m_usage.completionTokens, "total",
      m_usage.totalTokens
  );
  if (m_usage.cachedTokens > 0) {
    text += " · " + i18n::tr("ai.chat.usage-cached", "cached", m_usage.cachedTokens);
  }
  m_dialog->setUsageText(std::move(text));
}

void AiController::saveSessions() {
  if (m_sessionDirectory.empty() || m_sessions.empty()) {
    return;
  }
  (void)luciole::ai::saveAiSessionsForDirectory(m_sessionDirectory, m_sessions, luciole::ai::aiSessionsDirectory());
}

void AiController::syncSessionFromHistory() {
  if (m_sessionId.empty()) {
    return;
  }
  auto found = std::ranges::find(m_sessions, m_sessionId, &luciole::ai::AiSession::id);
  if (found == m_sessions.end()) {
    return;
  }
  found->messages = m_history;
  found->updatedAt = nowSeconds();
  // Titles always follow the user's visible text (never the injected translate prompt), so older sessions
  // whose title was saved from the raw prompt are corrected on the next sync.
  for (const auto& message : m_history) {
    if (message.role == "user" && !message.content.starts_with("[工具结果]")) {
      const std::string title = luciole::ai::aiSessionTitle(luciole::ai::aiUserVisibleText(message));
      if (!title.empty()) {
        found->title = title;
        break;
      }
    }
  }
  std::ranges::stable_sort(m_sessions, [](const luciole::ai::AiSession& left, const luciole::ai::AiSession& right) {
    return left.updatedAt > right.updatedAt;
  });
}

void AiController::updateSessionList() {
  if (m_dialog == nullptr) {
    return;
  }
  std::vector<std::pair<std::string, std::string>> items;
  items.reserve(m_sessions.size());
  for (const auto& session : m_sessions) {
    items.emplace_back(session.id, session.title.empty() ? i18n::tr("ai.session.untitled") : session.title);
  }
  m_dialog->setSessions(items, m_sessionId);
}

void AiController::replaySession() {
  if (m_dialog == nullptr) {
    return;
  }
  m_dialog->setContinueVisible(false);
  m_dialog->setTurnActionsVisible(false);
  m_dialog->clearMessages();
  for (const auto& message : m_history) {
    if (message.role == "user") {
      if (message.content.starts_with("[工具结果]")) {
        std::string text = message.content.substr(std::string("[工具结果]").size());
        while (!text.empty() && (text.front() == '\n' || text.front() == ' ')) {
          text.erase(text.begin());
        }
        if (text.size() > 4000) {
          text.resize(4000);
          text += "\n…";
        }
        m_dialog->addToolMessage(text);
      } else {
        m_dialog->addUserMessage(luciole::ai::aiUserVisibleText(message), message.attachments);
      }
    } else if (message.role == "assistant") {
      if (!message.toolCalls.empty()) {
        std::string summary;
        for (const auto& call : message.toolCalls) {
          if (!summary.empty()) {
            summary += ", ";
          }
          summary += call.name;
        }
        m_dialog->addToolMessage(i18n::tr("ai.session.tool-calls", "tools", summary));
        if (!message.content.empty()) {
          m_dialog->addAssistantMessage(message.content);
        }
      } else {
        const auto actions = luciole::ai::parseAiActions(message.content);
        if (actions && actions->size() == 1 && actions->front().kind == luciole::ai::AiActionKind::Reply) {
          m_dialog->addAssistantMessage(actions->front().content);
        } else {
          std::string text = message.content;
          if (text.size() > 4000) {
            text.resize(4000);
            text += "\n…";
          }
          m_dialog->addAssistantMessage(text);
        }
      }
    } else if (message.role == "tool") {
      std::string text = message.content;
      if (text.size() > 4000) {
        text.resize(4000);
        text += "\n…";
      }
      m_dialog->addToolMessage(text);
    }
  }
  layoutPopup();
}

void AiController::selectSession(const std::string& id) {
  if (m_dialog == nullptr || id.empty() || id == m_sessionId) {
    updateSessionList();
    return;
  }
  if (m_busy || m_request || m_execution || m_write || m_rename || m_transfer || m_pending || !m_queue.empty()) {
    stop();
  }
  syncSessionFromHistory();
  saveSessions();
  auto found = std::ranges::find(m_sessions, id, &luciole::ai::AiSession::id);
  if (found == m_sessions.end()) {
    updateSessionList();
    return;
  }
  m_sessionId = found->id;
  m_history = found->messages;
  const std::string title = found->title.empty() ? i18n::tr("ai.session.untitled") : found->title;
  m_usage = {};
  m_steps = 0;
  m_retryable = false;
  m_dialog->setRetryVisible(false);
  replaySession();
  if (m_history.empty()) {
    m_dialog->addToolMessage(i18n::tr("ai.chat.welcome"));
  }
  m_dialog->addToolMessage(i18n::tr("ai.session.switched", "title", title));
  updateUsageText();
  updateSessionList();
  layoutPopup();
}

void AiController::newSession() {
  if (m_dialog == nullptr) {
    return;
  }
  if (m_busy || m_request || m_execution || m_write || m_rename || m_transfer || m_pending || !m_queue.empty()) {
    stop();
  }
  syncSessionFromHistory();
  luciole::ai::AiSession session;
  session.id = luciole::ai::newAiSessionId();
  session.updatedAt = nowSeconds();
  m_sessions.insert(m_sessions.begin(), std::move(session));
  m_sessionId = m_sessions.front().id;
  m_history.clear();
  saveSessions();
  m_usage = {};
  m_steps = 0;
  m_retryable = false;
  m_dialog->setRetryVisible(false);
  m_dialog->setContinueVisible(false);
  m_dialog->setTurnActionsVisible(false);
  m_dialog->clearMessages();
  m_dialog->addToolMessage(i18n::tr("ai.chat.welcome"));
  m_dialog->addToolMessage(i18n::tr("ai.session.created"));
  updateUsageText();
  updateSessionList();
  layoutPopup();
}

void AiController::translate() {
  if (m_dialog == nullptr) {
    return;
  }
  const Input* input = m_dialog->instructionInput();
  const std::string text = input != nullptr ? trimCopy(input->value()) : std::string();
  const auto attachments = m_dialog->pendingAttachments();
  if (text.empty() && attachments.empty()) {
    m_dialog->addToolMessage(i18n::tr("ai.chat.translate-empty"), true);
    layoutPopup();
    return;
  }
  const auto config = m_config.config();
  if (!config.enabled) {
    m_dialog->addToolMessage(i18n::tr("ai.error.disabled"), true);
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
  // Translation is a dedicated one-shot request: no agent conduct rules, no tool schemas, no history,
  // no knowledge excerpts and no JSON action parsing. Any input is translated, never executed.
  if (m_request) {
    m_request->cancel();
    m_request.reset();
  }
  const std::uint64_t serial = ++m_generation;
  const std::weak_ptr<int> lifetime = m_lifetime;
  m_dialog->setInstruction(std::string_view{}, false);
  m_dialog->clearPendingAttachments();
  m_dialog->addUserMessage(text, attachments);
  m_streamActive = true;
  m_streamVisible = false;
  m_streamRaw.clear();
  setBusy(true, i18n::tr("ai.chat.status.thinking"));
  m_dialog->setStatus(AiStatusLevel::Busy);
  layoutPopup();
  const luciole::ai::AiMessage message{
      .role = "user",
      .content = luciole::ai::buildAiTranslatePrompt(text),
      .displayContent = {},
      .attachments = attachments
  };
  m_request = luciole::ai::AiClient::chatStreamAsync(
      config, std::string(luciole::ai::buildAiTranslateSystemPrompt()), {message},
      [this, lifetime, serial](std::string_view delta) {
        if (lifetime.expired() || serial != m_generation || m_dialog == nullptr) {
          return;
        }
        if (!m_streamVisible) {
          m_streamVisible = true;
          m_dialog->beginStreaming();
        }
        m_dialog->appendStreamDelta(delta);
      },
      [this, lifetime, serial](std::expected<luciole::ai::AiChatResult, std::string> result) {
        if (lifetime.expired() || serial != m_generation || m_dialog == nullptr) {
          return;
        }
        m_request.reset();
        m_streamActive = false;
        m_streamVisible = false;
        m_streamRaw.clear();
        m_dialog->endStreaming();
        if (!result) {
          setBusy(false);
          if (result.error() == i18n::tr("ai.error.cancelled")) {
            m_dialog->setStatus(AiStatusLevel::Ready);
          } else {
            m_dialog->addToolMessage(i18n::tr("ai.chat.tool.request-failed", "detail", result.error()), true);
            m_dialog->setStatus(AiStatusLevel::Error);
          }
          layoutPopup();
          return;
        }
        if (result->usage.valid) {
          m_usage.promptTokens += result->usage.promptTokens;
          m_usage.completionTokens += result->usage.completionTokens;
          m_usage.totalTokens += result->usage.totalTokens;
          m_usage.cachedTokens += result->usage.cachedTokens;
          m_usage.valid = true;
          updateUsageText();
        }
        m_dialog->addAssistantMessage(result->content);
        setBusy(false);
        m_dialog->setStatus(AiStatusLevel::Ready);
        layoutPopup();
      }
  );
}

void AiController::exportSession() {
  if (m_dialog == nullptr) {
    return;
  }
  syncSessionFromHistory();
  auto found = std::ranges::find(m_sessions, m_sessionId, &luciole::ai::AiSession::id);
  if (found == m_sessions.end()) {
    m_dialog->addToolMessage(i18n::tr("ai.session.export-failed", "detail", i18n::tr("ai.session.missing")), true);
    layoutPopup();
    return;
  }
  const std::string markdown = luciole::ai::aiSessionToMarkdown(*found);
  const std::filesystem::path directory = !m_context.currentDirectory.empty()
      ? std::filesystem::path(m_context.currentDirectory)
      : std::filesystem::path(m_sessionDirectory);
  const std::string base = "luciole-ai-session-" + m_sessionId.substr(0, 8);
  std::filesystem::path target = directory / (base + ".md");
  std::error_code ec;
  for (int index = 1; index < 1000 && std::filesystem::exists(target, ec); ++index) {
    target = directory / (base + "-" + std::to_string(index) + ".md");
  }
  GError* error = nullptr;
  const gboolean ok =
      g_file_set_contents(target.c_str(), markdown.data(), static_cast<gssize>(markdown.size()), &error);
  if (!ok) {
    const std::string detail = error != nullptr ? error->message : std::string("write failed");
    if (error != nullptr) {
      g_error_free(error);
    }
    m_dialog->addToolMessage(i18n::tr("ai.session.export-failed", "detail", detail), true);
  } else {
    m_dialog->addToolMessage(i18n::tr("ai.session.exported", "path", target.string()));
    m_page.browser().refresh();
  }
  layoutPopup();
}

void AiController::deleteSession() {
  if (m_dialog == nullptr || m_sessionId.empty()) {
    return;
  }
  // Deletion follows the displayed list order: the session after the removed one becomes active, or the
  // previous one when the last session is removed. Capture it before stop() can re-sync and reorder.
  const std::string neighbourId = luciole::ai::aiSessionNeighbourId(m_sessions, m_sessionId);
  if (m_busy || m_request || m_execution || m_write || m_rename || m_transfer || m_pending || !m_queue.empty()) {
    stop();
  }
  const std::string removedId = m_sessionId;
  std::erase_if(m_sessions, [&removedId](const luciole::ai::AiSession& session) { return session.id == removedId; });
  if (m_sessions.empty()) {
    // Deleting the last conversation starts a fresh empty one instead of refusing the deletion.
    luciole::ai::AiSession fresh;
    fresh.id = luciole::ai::newAiSessionId();
    fresh.updatedAt = nowSeconds();
    m_sessions.push_back(std::move(fresh));
    m_sessionId = m_sessions.front().id;
    m_history.clear();
  } else {
    auto next = std::ranges::find(m_sessions, neighbourId, &luciole::ai::AiSession::id);
    if (next == m_sessions.end()) {
      next = m_sessions.begin();
    }
    m_sessionId = next->id;
    m_history = next->messages;
  }
  m_usage = {};
  m_steps = 0;
  m_retryable = false;
  m_dialog->setRetryVisible(false);
  m_dialog->setContinueVisible(false);
  m_dialog->setTurnActionsVisible(false);
  replaySession();
  if (m_history.empty()) {
    m_dialog->addToolMessage(i18n::tr("ai.chat.welcome"));
  }
  m_dialog->addToolMessage(i18n::tr("ai.session.deleted"));
  updateUsageText();
  updateSessionList();
  saveSessions();
  layoutPopup();
}

void AiController::retryLastRequest() {
  if (m_dialog == nullptr || m_busy || !m_retryable) {
    return;
  }
  if (m_steps > 0) {
    --m_steps;
  }
  m_retryable = false;
  m_dialog->setRetryVisible(false);
  m_dialog->addToolMessage(i18n::tr("ai.chat.retrying"));
  requestStep();
}

void AiController::continueRequest() {
  if (m_dialog == nullptr
      || m_busy
      || m_request
      || m_execution
      || m_write
      || m_rename
      || m_transfer
      || m_pending
      || !m_queue.empty()) {
    return;
  }
  m_dialog->setContinueVisible(false);
  m_steps = 0;
  m_dialog->addToolMessage(i18n::tr("ai.chat.continuing"));
  requestStep();
}

void AiController::regenerateLastReply() {
  if (m_dialog == nullptr || m_busy || m_request || m_history.empty() || m_history.back().role != "assistant") {
    return;
  }
  m_history.pop_back();
  m_dialog->setTurnActionsVisible(false);
  m_dialog->setContinueVisible(false);
  m_dialog->setTurnActionsVisible(false);
  m_dialog->clearMessages();
  replaySession();
  m_dialog->addToolMessage(i18n::tr("ai.chat.regenerating"));
  requestStep();
}

void AiController::editLastUserMessage() {
  if (m_dialog == nullptr || m_busy || m_request || m_history.empty()) {
    return;
  }
  std::optional<std::size_t> target;
  for (std::size_t i = m_history.size(); i > 0; --i) {
    const auto& message = m_history[i - 1];
    if (message.role == "user" && !message.content.starts_with("[工具结果]")) {
      target = i - 1;
      break;
    }
  }
  if (!target) {
    return;
  }
  const std::string text = luciole::ai::aiUserVisibleText(m_history[*target]);
  m_history.resize(*target);
  m_dialog->setTurnActionsVisible(false);
  m_dialog->setContinueVisible(false);
  m_dialog->setTurnActionsVisible(false);
  m_dialog->clearMessages();
  replaySession();
  m_dialog->setInstruction(text, false);
  m_dialog->addToolMessage(i18n::tr("ai.chat.edit-hint"));
  syncSessionFromHistory();
  saveSessions();
  updateSessionList();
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
  if (m_webSearchCancel) {
    m_webSearchCancel->cancel();
    m_webSearchCancel.reset();
  }
  clearInterruptedWork();
  setBusy(false);
  m_dialog->setStatus(m_config.config().enabled ? AiStatusLevel::Ready : AiStatusLevel::Error);
  m_dialog->addToolMessage(i18n::tr("ai.chat.tool.cancelled"));
  syncSessionFromHistory();
  saveSessions();
  updateSessionList();
  layoutPopup();
}

void AiController::send(
    const std::string& text, const std::vector<luciole::ai::AiAttachment>& attachments, const std::string& displayText
) {
  if (m_dialog == nullptr) {
    return;
  }
  const auto config = m_config.config();
  if (!config.enabled) {
    m_dialog->addToolMessage(i18n::tr("ai.error.disabled"), true);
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
  refreshContext();
  m_retryable = false;
  m_dialog->setRetryVisible(false);
  m_dialog->setTurnActionsVisible(false);
  m_dialog->addUserMessage(displayText.empty() ? cleaned : displayText, attachments);
  const luciole::ai::AiMessage message{
      .role = "user",
      .content = cleaned.empty() ? i18n::tr("ai.chat.attachment-only-prompt") : cleaned,
      .displayContent = displayText,
      .attachments = attachments
  };

  // The model is generating a reply: cancel only that in-flight HTTP request and ask again with the
  // new question appended. Task history, batches and pending work stay untouched so nothing is lost.
  if (m_request) {
    m_request->cancel();
    m_request.reset();
    ++m_generation;
    m_streamActive = false;
    m_streamVisible = false;
    m_streamRaw.clear();
    m_dialog->endStreaming();
    m_dialog->addToolMessage(i18n::tr("ai.chat.merged"));
    m_history.push_back(message);
    syncSessionFromHistory();
    saveSessions();
    updateSessionList();
    m_steps = 0;
    requestStep();
    return;
  }
  // A tool action, file write or confirmation is in progress: never cancel or discard it. Answer the
  // new question on the side while the task keeps running; the answer is merged into the history and
  // the task resumes automatically afterwards until it finishes or the user presses Stop.
  if (m_side || m_execution || m_write || m_rename || m_transfer || m_pending || !m_queue.empty() || m_busy) {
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
  syncSessionFromHistory();
  saveSessions();
  updateSessionList();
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

luciole::FileDropTarget AiController::dropTargetAt(float x, float y) {
  if (m_dialog == nullptr || !m_dialog->containsScenePoint(x, y)) {
    return {};
  }
  const std::weak_ptr<int> lifetime = m_lifetime;
  return {
      .receive =
          [this, lifetime](
              const luciole::FilePayload& payload, const luciole::DropOptions&, const luciole::DropCompletion& finish
          ) {
            if (lifetime.expired() || m_dialog == nullptr) {
              finish(false);
              return;
            }
            bool loadedAny = false;
            for (const auto& location : payload.locations) {
              const auto path = location.nativePath();
              if (!path) {
                continue;
              }
              loadedAny = true;
              addPendingAttachment(luciole::ai::loadAttachmentFromFile(*path));
            }
            finish(loadedAny);
          },
      .preferred = luciole::DragAction::Copy,
      .copyOnly = true,
  };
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
    m_dialog->setContinueVisible(true);
    layoutPopup();
    return;
  }
  refreshContext();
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
  m_retryable = false;
  m_dialog->setRetryVisible(false);
  const std::uint64_t serial = m_generation;
  const std::weak_ptr<int> lifetime = m_lifetime;
  setBusy(true, i18n::tr("ai.chat.status.thinking"));
  m_dialog->setStatus(AiStatusLevel::Busy);
  layoutPopup();
  const bool nativeTools = config.toolMode == "native";
  std::string systemPrompt = luciole::ai::buildAiSystemPrompt(config, nativeTools);
  std::string knowledgeExcerpts;
  const luciole::ai::AiMessage* lastUser = nullptr;
  for (const auto& message : m_history) {
    if (message.role == "user" && !message.content.starts_with("[工具结果]")) {
      lastUser = &message;
    }
  }
  if (lastUser != nullptr) {
    knowledgeExcerpts = m_knowledge.contextFor(luciole::ai::aiUserVisibleText(*lastUser));
  }
  std::size_t trimmedCount = 0;
  auto messages = luciole::ai::buildBudgetedHistory(
      m_history, static_cast<std::size_t>(config.contextBudgetTokens), systemPrompt, &trimmedCount
  );
  appendDynamicContext(messages, luciole::ai::buildAiRequestContextSuffix(m_context, knowledgeExcerpts, trimmedCount));
  const auto onFailure = [this](const std::string& error) {
    if (m_dialog == nullptr) {
      return;
    }
    setBusy(false);
    if (error != i18n::tr("ai.error.cancelled")) {
      m_dialog->addToolMessage(i18n::tr("ai.chat.tool.request-failed", "detail", error), true);
      m_dialog->setStatus(AiStatusLevel::Error);
      m_retryable = true;
      m_dialog->setRetryVisible(true);
    }
    layoutPopup();
  };
  const auto accumulateUsage = [this](const luciole::ai::AiUsage& usage) {
    if (!usage.valid) {
      return;
    }
    m_usage.promptTokens += usage.promptTokens;
    m_usage.completionTokens += usage.completionTokens;
    m_usage.totalTokens += usage.totalTokens;
    m_usage.cachedTokens += usage.cachedTokens;
    m_usage.valid = true;
    updateUsageText();
  };
  if (nativeTools) {
    m_request = luciole::ai::AiClient::chatToolsAsync(
        config, std::move(systemPrompt), std::move(messages),
        [this, lifetime, serial, onFailure,
         accumulateUsage](std::expected<luciole::ai::AiChatResult, std::string> result) {
          if (lifetime.expired() || serial != m_generation || m_dialog == nullptr) {
            return;
          }
          m_request.reset();
          if (!result) {
            onFailure(result.error());
            return;
          }
          accumulateUsage(result->usage);
          handleResult(*result);
        }
    );
    return;
  }
  m_streamActive = true;
  m_streamVisible = false;
  m_streamRaw.clear();
  m_request = luciole::ai::AiClient::chatStreamAsync(
      config, std::move(systemPrompt), std::move(messages),
      [this, lifetime, serial](std::string_view delta) {
        if (lifetime.expired() || serial != m_generation || m_dialog == nullptr) {
          return;
        }
        m_streamRaw.append(delta);
        if (!m_streamVisible) {
          const std::string probe = trimCopy(m_streamRaw);
          if (probe.empty() || probe.front() == '{' || probe.front() == '[') {
            return;
          }
          m_streamVisible = true;
          m_dialog->beginStreaming();
        }
        m_dialog->appendStreamDelta(delta);
      },
      [this, lifetime, serial, onFailure,
       accumulateUsage](std::expected<luciole::ai::AiChatResult, std::string> result) {
        if (lifetime.expired() || serial != m_generation || m_dialog == nullptr) {
          return;
        }
        m_request.reset();
        m_streamActive = false;
        m_streamVisible = false;
        m_streamRaw.clear();
        m_dialog->endStreaming();
        if (!result) {
          onFailure(result.error());
          return;
        }
        accumulateUsage(result->usage);
        if (result->content.empty() && !result->toolCalls.empty()) {
          handleResult(*result);
          return;
        }
        handleResponse(result->content);
      }
  );
}

void AiController::handleResult(const luciole::ai::AiChatResult& result) {
  if (m_dialog == nullptr) {
    return;
  }
  if (result.toolCalls.empty()) {
    handleResponse(result.content);
    return;
  }
  m_history.push_back(
      {.role = "assistant",
       .content = result.content,
       .attachments = {},
       .toolCalls = result.toolCalls,
       .toolCallId = {}}
  );
  m_queue.clear();
  m_queueToolCallIds.clear();
  m_nativeCallIds.clear();
  m_nativeResults.clear();
  m_batchResults.clear();
  m_batchAttachments.clear();
  m_nativeBatch = true;
  for (const auto& call : result.toolCalls) {
    m_nativeCallIds.push_back(call.id);
    const auto action = toolActionFromCall(call);
    if (!action) {
      m_nativeResults.emplace_back(call.id, "工具调用无效：" + action.error());
      continue;
    }
    m_queue.push_back(*action);
    m_queueToolCallIds.push_back(call.id);
  }
  if (m_queue.empty()) {
    finishNativeBatch();
    return;
  }
  showPlan();
  m_queueIndex = 0;
  runNextAction();
}

void AiController::finishNativeBatch() {
  const auto results = std::move(m_nativeResults);
  const auto ids = std::move(m_nativeCallIds);
  m_nativeResults.clear();
  m_nativeCallIds.clear();
  m_queue.clear();
  m_queueToolCallIds.clear();
  m_queueIndex = 0;
  m_nativeBatch = false;
  m_currentToolCallId.clear();
  m_batchResults.clear();
  m_batchAttachments.clear();
  if (m_dialog == nullptr) {
    return;
  }
  if (ids.empty()) {
    requestStep();
    return;
  }
  for (const auto& id : ids) {
    std::string text;
    for (const auto& [resultId, value] : results) {
      if (resultId == id) {
        text = value;
        break;
      }
    }
    if (text.empty()) {
      text = "未执行（批次已中止）";
    }
    if (text.size() > kMaxToolResultChars) {
      text.resize(kMaxToolResultChars);
      text += "\n…（工具结果过长，已截断）";
    }
    m_history.push_back(
        {.role = "tool", .content = std::move(text), .attachments = {}, .toolCalls = {}, .toolCallId = id}
    );
  }
  requestStep();
}

void AiController::appendNativeResult(const std::string& text) {
  if (m_currentToolCallId.empty()) {
    if (!m_batchResults.empty()) {
      m_batchResults += "\n\n";
    }
    m_batchResults += text;
    return;
  }
  for (auto& entry : m_nativeResults) {
    if (entry.first == m_currentToolCallId) {
      if (!entry.second.empty()) {
        entry.second += '\n';
      }
      entry.second += text;
      return;
    }
  }
  m_nativeResults.emplace_back(m_currentToolCallId, text);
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
  m_queueToolCallIds.assign(m_queue.size(), {});
  m_nativeBatch = false;
  showPlan();
  m_queueIndex = 0;
  m_batchResults.clear();
  m_batchAttachments.clear();
  runNextAction();
}

void AiController::showPlan() {
  if (m_dialog == nullptr || m_queue.size() <= 1) {
    return;
  }
  std::vector<std::string> steps;
  steps.reserve(m_queue.size());
  for (const auto& action : m_queue) {
    steps.push_back(describeAction(action));
  }
  m_dialog->addPlanMessage(steps);
}

void AiController::abortBatch(const std::string& toolText) {
  appendBatchResult(toolText);
  m_queueIndex = m_queue.size();
  runNextAction();
}

void AiController::finishBatch() {
  if (m_nativeBatch) {
    finishNativeBatch();
    return;
  }
  const std::string results = std::move(m_batchResults);
  auto attachments = std::move(m_batchAttachments);
  m_batchResults.clear();
  m_batchAttachments.clear();
  m_queue.clear();
  m_queueToolCallIds.clear();
  m_queueIndex = 0;
  m_currentToolCallId.clear();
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
    const std::size_t actionIndex = m_queueIndex++;
    const auto action = m_queue[actionIndex];
    m_currentToolCallId =
        m_nativeBatch && actionIndex < m_queueToolCallIds.size() ? m_queueToolCallIds[actionIndex] : std::string();
    switch (action.kind) {
    case luciole::ai::AiActionKind::Reply:
      // parseAiActions rejects Reply inside a batch; handle defensively if it ever appears.
      m_dialog->addAssistantMessage(action.content);
      m_batchResults.clear();
      m_batchAttachments.clear();
      m_queue.clear();
      m_queueToolCallIds.clear();
      m_queueIndex = 0;
      m_nativeBatch = false;
      finishTurn();
      return;
    case luciole::ai::AiActionKind::ReadFile:
    case luciole::ai::AiActionKind::ReadImage:
    case luciole::ai::AiActionKind::ListDirectory:
    case luciole::ai::AiActionKind::SearchFiles:
      // A failed or rejected step stops the rest of the batch: the model re-plans from the returned result.
      if (!runFileAction(action)) {
        m_queueIndex = m_queue.size();
      }
      break;
    case luciole::ai::AiActionKind::WebSearch:
      if (startWebSearch(action)) {
        return;
      }
      m_queueIndex = m_queue.size();
      break;
    case luciole::ai::AiActionKind::WriteFile:
    case luciole::ai::AiActionKind::EditFile:
    case luciole::ai::AiActionKind::MakeDirectory:
      if (startWriteFile(action)) {
        return;
      }
      m_queueIndex = m_queue.size();
      break;
    case luciole::ai::AiActionKind::MovePath:
    case luciole::ai::AiActionKind::CopyPath:
      startTransfer(action, action.kind == luciole::ai::AiActionKind::CopyPath);
      if (m_transfer) {
        return;
      }
      m_queueIndex = m_queue.size();
      break;
    case luciole::ai::AiActionKind::RenamePath:
      startRename(action);
      if (m_rename) {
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
    const auto result = luciole::ai::readAiFile(*confined, 256 * 1024, action.offset, action.limit);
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
    const std::size_t offset = action.offset > 0 ? static_cast<std::size_t>(action.offset) : 0;
    const std::size_t limit = action.limit > 0 ? std::clamp<std::size_t>(action.limit, 1, 200) : 200;
    const auto result = luciole::ai::listAiDirectory(*confined, limit, offset);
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
  case luciole::ai::AiActionKind::SearchFiles: {
    const std::string requested = action.path.empty() ? std::string(".") : action.path;
    const auto confined = luciole::ai::confineAiPath(m_context.currentDirectory, requested);
    if (!confined) {
      m_dialog->addToolMessage(i18n::tr("ai.error.path-outside", "path", requested), true);
      appendBatchResult("搜索文件被拒绝：路径超出当前工作目录：" + requested);
      return false;
    }
    const std::size_t maxResults = action.limit > 0 ? static_cast<std::size_t>(action.limit) : 50;
    const auto result = luciole::ai::searchAiFiles(*confined, action.pattern, action.query, maxResults, action.regex);
    if (result.ok) {
      const auto count = static_cast<long>(result.text.empty() ? 0 : std::ranges::count(result.text, '\n') + 1);
      m_dialog->addToolMessage(i18n::tr("ai.chat.tool.search-ok", "path", *confined, "count", count));
      appendBatchResult("搜索文件：" + *confined + "\n状态：成功\n结果：\n" + result.text);
    } else {
      m_dialog->addToolMessage(i18n::tr("ai.chat.tool.search-failed", "path", *confined, "detail", result.text), true);
      appendBatchResult("搜索文件：" + *confined + "\n状态：失败\n原因：" + result.text);
    }
    return result.ok;
  }
  default:
    return false;
  }
}

bool AiController::startWebSearch(const luciole::ai::AiAction& action) {
  if (m_dialog == nullptr) {
    return false;
  }
  m_dialog->addToolMessage(i18n::tr("ai.chat.web-searching", "query", action.query));
  const std::weak_ptr<int> lifetime = m_lifetime;
  m_webSearchCancel = luciole::ai::AiClient::webSearchAsync(
      action.query,
      [this, lifetime, query = action.query](std::expected<std::vector<luciole::ai::AiWebResult>, std::string> result) {
        if (lifetime.expired() || m_dialog == nullptr) {
          return;
        }
        m_webSearchCancel.reset();
        if (!result) {
          m_dialog->addToolMessage(i18n::tr("ai.chat.tool.web-search-failed", "detail", result.error()), true);
          appendBatchResult("联网搜索失败：" + query + "\n原因：" + result.error());
          m_queueIndex = m_queue.size();
          runNextAction();
          return;
        }
        if (result->empty()) {
          m_dialog->addToolMessage(i18n::tr("ai.chat.tool.web-search-empty", "query", query), true);
          appendBatchResult("联网搜索：" + query + "\n状态：无结果");
          m_queueIndex = m_queue.size();
          runNextAction();
          return;
        }
        std::string text;
        for (std::size_t index = 0; index < result->size(); ++index) {
          text += std::to_string(index + 1) + ". " + (*result)[index].title + "\n   " + (*result)[index].url;
          if (!(*result)[index].snippet.empty()) {
            text += "\n   " + (*result)[index].snippet;
          }
          text += '\n';
        }
        m_dialog->addToolMessage(
            i18n::tr("ai.chat.tool.web-search-ok", "query", query, "count", static_cast<long>(result->size()))
        );
        appendBatchResult("联网搜索：" + query + "\n状态：成功\n结果：\n" + text);
        runNextAction();
      },
      m_config.config().webSearchProvider
  );
  return true;
}

bool AiController::startWriteFile(const luciole::ai::AiAction& action) {
  const auto confined = luciole::ai::confineAiPath(m_context.currentDirectory, action.path);
  PendingWrite::Mode mode = PendingWrite::Mode::Write;
  std::string verb = "写入文件";
  if (action.kind == luciole::ai::AiActionKind::EditFile) {
    mode = PendingWrite::Mode::Edit;
    verb = "编辑文件";
  } else if (action.kind == luciole::ai::AiActionKind::MakeDirectory) {
    mode = PendingWrite::Mode::Mkdir;
    verb = "创建目录";
  }
  const auto fail = [&](const std::string& message, const std::string& toolKey, const std::string& detail) {
    m_dialog->addToolMessage(i18n::tr(toolKey, "path", action.path, "detail", detail), true);
    appendBatchResult(verb + "失败：" + message + "：" + action.path);
    return false;
  };
  if (!confined) {
    m_dialog->addToolMessage(i18n::tr("ai.error.path-outside", "path", action.path), true);
    appendBatchResult(verb + "被拒绝：路径超出当前工作目录：" + action.path);
    return false;
  }
  const std::filesystem::path target(*confined);
  std::error_code ec;
  const bool exists = std::filesystem::exists(target, ec);
  if (mode == PendingWrite::Mode::Mkdir) {
    if (exists) {
      return fail("目标已存在", "ai.chat.tool.mkdir-failed", "already exists");
    }
  } else if (mode == PendingWrite::Mode::Edit) {
    if (!exists) {
      return fail("目标不存在", "ai.chat.tool.edit-failed", "missing");
    }
    if (!std::filesystem::is_regular_file(target, ec)) {
      return fail("目标不是普通文件", "ai.chat.tool.edit-failed", "not a regular file");
    }
  } else if (exists) {
    m_dialog->addToolMessage(i18n::tr("ai.error.overwrite-denied", "path", *confined), true);
    appendBatchResult("写入文件被拒绝：目标已存在，AI 不允许覆盖：" + *confined);
    return false;
  }
  const auto parent = target.parent_path();
  if (!std::filesystem::is_directory(parent, ec)) {
    const std::string toolKey = mode == PendingWrite::Mode::Mkdir
        ? "ai.chat.tool.mkdir-failed"
        : (mode == PendingWrite::Mode::Edit ? "ai.chat.tool.edit-failed" : "ai.chat.tool.write-failed");
    m_dialog->addToolMessage(i18n::tr(toolKey, "path", *confined, "detail", "parent directory missing"), true);
    appendBatchResult(verb + "失败：父目录不存在：" + parent.string());
    return false;
  }
  // Every AI write/edit/mkdir is a single native CreateService job: its receipt is recorded by
  // OperationHub, so Ctrl+Z reverses the change through Luciole's own Undo/Redo stack.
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
      .phase = PendingWrite::Phase::Preparing,
      .mode = mode
  };
  m_writeDirty = false;
  bool prepared = false;
  if (mode == PendingWrite::Mode::Mkdir) {
    prepared = creator.prepare(luciole::Location::fromPath(m_write->parentPath), luciole::CreateKind::Folder);
  } else {
    prepared = creator.prepareText(
        luciole::Location::fromPath(m_write->parentPath), action.content, mode == PendingWrite::Mode::Edit
    );
  }
  if (!prepared) {
    m_write->job->whenIdle({});
    m_write.reset();
    const std::string toolKey = mode == PendingWrite::Mode::Mkdir
        ? "ai.chat.tool.mkdir-failed"
        : (mode == PendingWrite::Mode::Edit ? "ai.chat.tool.edit-failed" : "ai.chat.tool.write-failed");
    m_dialog->addToolMessage(i18n::tr(toolKey, "path", *confined, "detail", "create service busy"), true);
    appendBatchResult(verb + "失败：原生创建服务不可用：" + *confined);
    return false;
  }
  setBusy(true, i18n::tr("common.creating"));
  m_dialog->setStatus(AiStatusLevel::Busy);
  layoutPopup();
  return true;
}

void AiController::onFrame() {
  // Keep the panel's context in sync while it stays open: directory navigation and selection changes
  // happen after open(), before the next send()/requestStep().
  refreshContext();
  if (std::exchange(m_writeDirty, false)) {
    if (!m_write || !m_write->job) {
      // Nothing pending.
    } else if (m_dialog == nullptr) {
      if (m_write->job->running()) {
        m_write->job->cancel();
      }
      m_write.reset();
    } else {
      auto& job = *m_write->job;
      if (!job.running()) {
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
          } else if (
              snapshot.status == luciole::CreateStatus::Error || snapshot.status == luciole::CreateStatus::Cancelled
          ) {
            const auto detail = errorDetail();
            const auto path = m_write->path;
            const auto bytes = m_write->bytes;
            finishWriteFile(false, detail, path, bytes);
          }
        } else {
          const bool created =
              snapshot.status == luciole::CreateStatus::Succeeded || snapshot.status == luciole::CreateStatus::Partial;
          const auto detail = snapshot.status == luciole::CreateStatus::Partial ? errorDetail() : std::string{};
          const auto path = m_write->path;
          const auto bytes = m_write->bytes;
          finishWriteFile(created, created ? detail : errorDetail(), path, bytes);
        }
      }
    }
  }
  if (std::exchange(m_renameDirty, false)) {
    if (!m_rename || !m_rename->job) {
      // Nothing pending.
    } else if (m_dialog == nullptr) {
      if (m_rename->job->running()) {
        m_rename->job->cancel();
      }
      m_rename.reset();
    } else {
      auto& job = *m_rename->job;
      auto& service = job.service<luciole::RenameService>();
      const auto& snapshot = service.snapshot();
      const auto detail = [&snapshot] {
        return snapshot.error ? luciole::nameErrorText(*snapshot.error, i18n::tr("rename.error.item-changed"))
                              : std::string(i18n::tr("rename.error.item-unavailable"));
      };
      if (!job.running()) {
        if (!m_rename->submitted) {
          if (service.canRename()) {
            m_rename->submitted = true;
            const std::weak_ptr<int> lifetime = m_lifetime;
            job.whenIdle([this, lifetime](OperationJob&) {
              if (!lifetime.expired()) {
                m_renameDirty = true;
              }
            });
            m_page.jobs().follow(job);
            if (!service.rename(m_rename->newName)) {
              const auto message = detail();
              const auto path = m_rename->path;
              m_rename.reset();
              m_dialog->addToolMessage(i18n::tr("ai.chat.tool.rename-failed", "path", path, "detail", message), true);
              appendBatchResult("重命名失败：" + path + "\n原因：" + message);
              m_queueIndex = m_queue.size();
              runNextAction();
            }
          } else if (
              snapshot.status == luciole::RenameStatus::Error || snapshot.status == luciole::RenameStatus::Cancelled
          ) {
            const auto message = detail();
            const auto path = m_rename->path;
            m_rename.reset();
            m_dialog->addToolMessage(i18n::tr("ai.chat.tool.rename-failed", "path", path, "detail", message), true);
            appendBatchResult("重命名失败：" + path + "\n原因：" + message);
            m_queueIndex = m_queue.size();
            runNextAction();
          }
        } else if (snapshot.status == luciole::RenameStatus::Succeeded) {
          const auto path = m_rename->path;
          const auto target = m_rename->destination;
          m_rename.reset();
          m_dialog->addToolMessage(i18n::tr("ai.chat.tool.rename-ok", "path", path, "destination", target));
          appendBatchResult("重命名：" + path + " → " + target + "\n状态：已纳入原生 Undo 栈（Ctrl+Z 可撤销）");
          m_page.browser().refresh();
          runNextAction();
        } else if (
            snapshot.status == luciole::RenameStatus::Error || snapshot.status == luciole::RenameStatus::Cancelled
        ) {
          const auto message = detail();
          const auto path = m_rename->path;
          m_rename.reset();
          m_dialog->addToolMessage(i18n::tr("ai.chat.tool.rename-failed", "path", path, "detail", message), true);
          appendBatchResult("重命名失败：" + path + "\n原因：" + message);
          m_queueIndex = m_queue.size();
          runNextAction();
        }
      }
    }
  }
  if (std::exchange(m_transferDirty, false)) {
    if (!m_transfer || !m_transfer->job) {
      // Nothing pending.
    } else if (m_dialog == nullptr) {
      if (m_transfer->job->running()) {
        m_transfer->job->cancel();
      }
      m_transfer.reset();
    } else if (!m_transfer->job->running()) {
      auto& service = m_transfer->job->service<luciole::TransferService>();
      if (const auto conflict = service.conflict(); conflict.has_value()) {
        (void)service.resolve(conflict->id, luciole::TransferConflictChoice::Cancel);
        const auto source = m_transfer->source;
        const auto target = m_transfer->target;
        const bool copy = m_transfer->copy;
        m_transfer.reset();
        const std::string message = "目标已存在，AI 不允许覆盖";
        m_dialog->addToolMessage(
            i18n::tr(copy ? "ai.chat.tool.copy-failed" : "ai.chat.tool.move-failed", "path", source, "detail", message),
            true
        );
        appendBatchResult(
            (copy ? "复制" : "移动") + std::string("失败：") + source + " → " + target + "\n原因：" + message
        );
        m_queueIndex = m_queue.size();
        runNextAction();
      } else {
        const auto& results = service.results();
        const bool copy = m_transfer->copy;
        const auto wanted = copy ? luciole::TransferOutcome::Copied : luciole::TransferOutcome::Moved;
        const bool ok = !results.empty() && results.front().outcome == wanted;
        const std::string detail =
            results.empty() || !results.front().error ? std::string{} : results.front().error->message;
        const auto source = m_transfer->source;
        const auto target = m_transfer->target;
        finishTransfer(ok, ok ? std::string{} : (detail.empty() ? "native transfer failed" : detail), source, target);
      }
    }
  }
}

void AiController::finishWriteFile(bool ok, const std::string& detail, const std::string& path, std::size_t bytes) {
  const auto mode = m_write ? m_write->mode : PendingWrite::Mode::Write;
  m_write.reset();
  m_writeDirty = false;
  if (m_dialog == nullptr) {
    return;
  }
  if (ok) {
    if (mode == PendingWrite::Mode::Mkdir) {
      m_dialog->addToolMessage(i18n::tr("ai.chat.tool.mkdir-ok", "path", path));
      appendBatchResult("创建目录：" + path + "\n状态：已纳入原生 Undo 栈（Ctrl+Z 可撤销）");
    } else if (mode == PendingWrite::Mode::Edit) {
      m_dialog->addToolMessage(i18n::tr("ai.chat.tool.edit-ok", "path", path, "bytes", static_cast<long>(bytes)));
      const std::string status = detail.empty() ? "状态：已纳入原生 Undo 栈（Ctrl+Z 可撤销）"
                                                : "状态：文件已更新，但清理临时目录失败：" + detail;
      appendBatchResult("编辑文件：" + path + "\n" + status + "\n字节数：" + std::to_string(bytes));
    } else {
      m_dialog->addToolMessage(i18n::tr("ai.chat.tool.write-ok", "path", path, "bytes", static_cast<long>(bytes)));
      const std::string status = detail.empty() ? "状态：已纳入原生 Undo 栈（Ctrl+Z 可撤销）"
                                                : "状态：文件已创建，但清理临时目录失败：" + detail;
      appendBatchResult("写入文件：" + path + "\n" + status + "\n字节数：" + std::to_string(bytes));
    }
    std::error_code revealEc;
    const std::filesystem::path base(m_context.currentDirectory);
    const std::filesystem::path resolved = std::filesystem::weakly_canonical(base / path, revealEc);
    if (!revealEc && resolved.string().starts_with(base.string())) {
      m_page.revealOnReload({luciole::Location::fromPath(resolved.string())});
    }
    m_page.browser().refresh();
  } else {
    const std::string toolKey = mode == PendingWrite::Mode::Mkdir
        ? "ai.chat.tool.mkdir-failed"
        : (mode == PendingWrite::Mode::Edit ? "ai.chat.tool.edit-failed" : "ai.chat.tool.write-failed");
    const std::string verb =
        mode == PendingWrite::Mode::Mkdir ? "创建目录" : (mode == PendingWrite::Mode::Edit ? "编辑文件" : "写入文件");
    m_dialog->addToolMessage(i18n::tr(toolKey, "path", path, "detail", detail), true);
    appendBatchResult(verb + "失败：" + path + "\n原因：" + detail);
    m_queueIndex = m_queue.size();
  }
  runNextAction();
}

void AiController::startRename(const luciole::ai::AiAction& action) {
  const auto source = luciole::ai::confineAiPath(m_context.currentDirectory, action.path);
  if (!source) {
    m_dialog->addToolMessage(i18n::tr("ai.error.path-outside", "path", action.path), true);
    appendBatchResult("重命名被拒绝：路径超出当前工作目录：" + action.path);
    return;
  }
  const std::string name = action.destination;
  if (name.empty() || name == "." || name == ".." || name.contains('/')) {
    m_dialog->addToolMessage(i18n::tr("ai.error.invalid-name", "name", name), true);
    appendBatchResult("重命名被拒绝：无效的新名字：" + name);
    return;
  }
  std::error_code ec;
  if (!std::filesystem::exists(*source, ec)) {
    m_dialog->addToolMessage(i18n::tr("ai.chat.tool.rename-failed", "path", *source, "detail", "missing"), true);
    appendBatchResult("重命名失败：源不存在：" + *source);
    return;
  }
  const std::filesystem::path target = std::filesystem::path(*source).parent_path() / name;
  if (std::filesystem::exists(target, ec)) {
    m_dialog->addToolMessage(i18n::tr("ai.error.already-exists", "path", target.string()), true);
    appendBatchResult("重命名失败：目标已存在：" + target.string());
    return;
  }
  auto job = m_page.jobs().create<luciole::RenameService>(JobScope::Page);
  if (!job) {
    m_dialog->addToolMessage(
        i18n::tr("ai.chat.tool.rename-failed", "path", *source, "detail", "job unavailable"), true
    );
    appendBatchResult("重命名失败：无法创建原生重命名任务：" + *source);
    return;
  }
  const std::weak_ptr<int> lifetime = m_lifetime;
  job->whenIdle([this, lifetime](OperationJob&) {
    if (!lifetime.expired()) {
      m_renameDirty = true;
    }
  });
  m_rename = PendingRename{
      .job = std::move(job), .path = *source, .newName = name, .destination = target.string(), .submitted = false
  };
  m_renameDirty = false;
  if (!m_rename->job->service<luciole::RenameService>().prepare(luciole::Location::fromPath(*source))) {
    m_rename->job->whenIdle({});
    m_rename.reset();
    m_dialog->addToolMessage(
        i18n::tr("ai.chat.tool.rename-failed", "path", *source, "detail", "rename service busy"), true
    );
    appendBatchResult("重命名失败：原生重命名服务不可用：" + *source);
    return;
  }
  setBusy(true, i18n::tr("ai.status.renaming"));
  m_dialog->setStatus(AiStatusLevel::Busy);
  layoutPopup();
}

void AiController::startTransfer(const luciole::ai::AiAction& action, bool copy) {
  const std::string verb = copy ? "复制" : "移动";
  const auto source = luciole::ai::confineAiPath(m_context.currentDirectory, action.path);
  if (!source) {
    m_dialog->addToolMessage(i18n::tr("ai.error.path-outside", "path", action.path), true);
    appendBatchResult(verb + "被拒绝：源路径超出当前工作目录：" + action.path);
    return;
  }
  const auto destination = luciole::ai::confineAiPath(m_context.currentDirectory, action.destination);
  if (!destination) {
    m_dialog->addToolMessage(i18n::tr("ai.error.path-outside", "path", action.destination), true);
    appendBatchResult(verb + "被拒绝：目标路径超出当前工作目录：" + action.destination);
    return;
  }
  const std::string failedKey = copy ? "ai.chat.tool.copy-failed" : "ai.chat.tool.move-failed";
  std::error_code ec;
  if (!std::filesystem::exists(*source, ec)) {
    m_dialog->addToolMessage(i18n::tr(failedKey, "path", *source, "detail", "missing"), true);
    appendBatchResult(verb + "失败：源不存在：" + *source);
    return;
  }
  if (!std::filesystem::is_directory(*destination, ec)) {
    m_dialog->addToolMessage(i18n::tr(failedKey, "path", *source, "detail", "destination is not a directory"), true);
    appendBatchResult(verb + "失败：目标不是目录：" + *destination);
    return;
  }
  const std::filesystem::path target = std::filesystem::path(*destination) / std::filesystem::path(*source).filename();
  if (std::filesystem::exists(target, ec)) {
    m_dialog->addToolMessage(i18n::tr("ai.error.already-exists", "path", target.string()), true);
    appendBatchResult(verb + "失败：目标已存在，AI 不允许覆盖：" + target.string());
    return;
  }
  auto job = m_page.jobs().create<luciole::TransferService>(JobScope::Page);
  if (!job) {
    m_dialog->addToolMessage(i18n::tr(failedKey, "path", *source, "detail", "job unavailable"), true);
    appendBatchResult(verb + "失败：无法创建原生传输任务：" + *source);
    return;
  }
  const std::weak_ptr<int> lifetime = m_lifetime;
  job->whenFinished([this, lifetime](OperationJob&) {
    if (!lifetime.expired()) {
      m_transferDirty = true;
    }
  });
  luciole::TransferRequest request{
      .sources = {luciole::Location::fromPath(*source)},
      .destination = luciole::Location::fromPath(*destination),
      .action = copy ? luciole::TransferAction::Copy : luciole::TransferAction::Move,
  };
  if (!job->service<luciole::TransferService>().start(std::move(request))) {
    job->whenFinished({});
    m_dialog->addToolMessage(i18n::tr(failedKey, "path", *source, "detail", "transfer service busy"), true);
    appendBatchResult(verb + "失败：原生传输服务不可用：" + *source);
    return;
  }
  m_transfer = PendingTransfer{.job = std::move(job), .source = *source, .target = target.string(), .copy = copy};
  m_transferDirty = false;
  setBusy(true, i18n::tr(copy ? "ai.status.copying" : "ai.status.moving"));
  m_dialog->setStatus(AiStatusLevel::Busy);
  layoutPopup();
}

void AiController::finishTransfer(
    bool ok, const std::string& detail, const std::string& source, const std::string& target
) {
  const bool copy = m_transfer && m_transfer->copy;
  m_transfer.reset();
  m_transferDirty = false;
  if (m_dialog == nullptr) {
    return;
  }
  const std::string verb = copy ? "复制" : "移动";
  if (ok) {
    m_dialog->addToolMessage(
        i18n::tr(copy ? "ai.chat.tool.copy-ok" : "ai.chat.tool.move-ok", "path", source, "destination", target)
    );
    appendBatchResult(verb + "：" + source + " → " + target + "\n状态：已纳入原生 Undo 栈（Ctrl+Z 可撤销）");
    m_page.browser().refresh();
  } else {
    m_dialog->addToolMessage(
        i18n::tr(copy ? "ai.chat.tool.copy-failed" : "ai.chat.tool.move-failed", "path", source, "detail", detail), true
    );
    appendBatchResult(verb + "失败：" + source + " → " + target + "\n原因：" + detail);
    m_queueIndex = m_queue.size();
  }
  runNextAction();
}

void AiController::startScript(const luciole::ai::AiAction& action) {
  const auto& safety = m_config.config().safety;
  const auto assessment = luciole::ai::assessAiScript(action.script, m_context.currentDirectory, safety);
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
  if (assessment.level == luciole::ai::ScriptRiskLevel::Risky && safety.requireConfirmation) {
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
      },
      config.safety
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
