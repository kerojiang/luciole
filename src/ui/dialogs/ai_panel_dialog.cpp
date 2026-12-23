#include "ui/dialogs/ai_panel_dialog.h"

#include "ai/ai_config.h"
#include "core/input/key_modifiers.h"
#include "core/input/key_symbols.h"
#include "i18n/i18n.h"
#include "ui/builders.h"
#include "ui/controls/box.h"
#include "ui/controls/input.h"
#include "ui/controls/label.h"
#include "ui/controls/scroll_view.h"
#include "ui/controls/select.h"
#include "ui/controls/selectable_label.h"
#include "ui/controls/spinner.h"
#include "ui/dialogs/ai_markdown.h"
#include "ui/dialogs/dialog_chrome.h"
#include "ui/palette.h"
#include "ui/style.h"

#include <algorithm>
#include <cstddef>
#include <glib.h>
#include <string>
#include <utility>

using luciole::ui::AiMarkdownBlockKind;
using luciole::ui::inlineMarkdownToMarkup;
using luciole::ui::parseAiMarkdown;

namespace {
  std::string trimmed(std::string_view text) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
      text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) {
      text.remove_suffix(1);
    }
    return std::string(text);
  }

  ColorSpec statusDotColor(luciole::ai::AiStatusLevel level) {
    switch (level) {
    case luciole::ai::AiStatusLevel::Ready:
      return ColorSpec{.role = std::nullopt, .fixed = rgba(0.30F, 0.78F, 0.45F)};
    case luciole::ai::AiStatusLevel::Busy:
      return ColorSpec{.role = std::nullopt, .fixed = rgba(0.95F, 0.72F, 0.25F)};
    case luciole::ai::AiStatusLevel::Error:
      return ColorSpec{.role = std::nullopt, .fixed = rgba(0.90F, 0.32F, 0.34F)};
    }
    return ColorSpec{.role = std::nullopt, .fixed = rgba(0.30F, 0.78F, 0.45F)};
  }

  // Width available to text inside a bubble/card, so labels wrap at a fixed budget during the
  // measure pass. Without an explicit budget a long reply is measured on one line, the bubble
  // height is under-estimated, and the wrapped text is clipped below the visible extent.
  float innerWidth(float outerWidth, float horizontalPadding = Style::spaceSm) {
    return std::max(32.0F, outerWidth - 2.0F * horizontalPadding);
  }

  // Default chat avatar: a circular badge with a glyph centred inside.
  std::unique_ptr<Flex> makeAvatar(std::string_view glyph, ColorRole fillRole, ColorRole iconRole) {
    constexpr float kAvatarSize = 30.0F;
    return ui::column(
        {.align = FlexAlign::Center,
         .justify = FlexJustify::Center,
         .fill = colorSpecFromRole(fillRole),
         .radius = kAvatarSize / 2.0F,
         .width = kAvatarSize,
         .height = kAvatarSize},
        ui::glyph({.glyph = std::string(glyph), .glyphSize = 16.0F, .color = colorSpecFromRole(iconRole)})
    );
  }

  std::unique_ptr<SelectableLabel> makeSelectableText(
      std::string text, float fontSize, FontWeight fontWeight, ColorSpec color, float maxWidth, bool markup,
      std::function<void()> onCopied
  ) {
    return ui::selectableLabel(
        {.label =
             {.text = std::move(text),
              .fontSize = fontSize,
              .fontWeight = fontWeight,
              .color = color,
              .maxWidth = maxWidth,
              .maxLines = 0,
              .configure = [markup](Label& label) { label.setUseMarkup(markup); }},
         .configure = [onCopied = std::move(onCopied)](SelectableLabel& control) {
           control.setAutoCopyOnSelect(true);
           control.setOnCopied(onCopied);
         }}
    );
  }

  std::unique_ptr<Flex>
  makeCodeCard(const std::string& code, float labelMaxWidth, const std::function<void()>& onCopied) {
    return ui::column(
        {.align = FlexAlign::Stretch,
         .fill = colorSpecFromRole(ColorRole::SurfaceContainerLow),
         .styleRadius = Style::radiusMd,
         .configure =
             [](Flex& box) {
               box.setCardStyle();
               box.setPadding(Style::spaceSm);
             }},
        ui::selectableLabel(
            {.label =
                 {.text = code,
                  .fontSize = Style::fontSizeCaption,
                  .fontFamily = "monospace",
                  .maxWidth = labelMaxWidth,
                  .maxLines = 0},
             .configure = [onCopied](SelectableLabel& control) {
               control.setAutoCopyOnSelect(true);
               control.setOnCopied(onCopied);
             }}
        )
    );
  }

  // Renders assistant Markdown (headings, lists, quotes, code blocks, tables, inline emphasis) into widgets.
  void
  addMarkdownBlocks(Flex* parent, const std::string& markdown, float maxWidth, const std::function<void()>& onCopied) {
    const auto blocks = parseAiMarkdown(markdown);
    if (blocks.empty()) {
      parent->addChild(makeSelectableText(
          markdown, Style::fontSizeBody, FontWeight::Normal, colorSpecFromRole(ColorRole::OnSurface), maxWidth, false,
          onCopied
      ));
      return;
    }
    for (const auto& block : blocks) {
      switch (block.kind) {
      case AiMarkdownBlockKind::Heading: {
        const float fontSize = block.level <= 1 ? 18.0F : (block.level == 2 ? Style::fontSizeTitle : 15.0F);
        parent->addChild(makeSelectableText(
            inlineMarkdownToMarkup(block.text), fontSize, FontWeight::SemiBold, colorSpecFromRole(ColorRole::OnSurface),
            maxWidth, true, onCopied
        ));
        break;
      }
      case AiMarkdownBlockKind::Paragraph:
      case AiMarkdownBlockKind::List:
        parent->addChild(makeSelectableText(
            inlineMarkdownToMarkup(block.text), Style::fontSizeBody, FontWeight::Normal,
            colorSpecFromRole(ColorRole::OnSurface), maxWidth, true, onCopied
        ));
        break;
      case AiMarkdownBlockKind::Quote: {
        std::string markup;
        std::size_t start = 0;
        while (start <= block.text.size()) {
          const auto newline = block.text.find('\n', start);
          const std::string_view line = newline == std::string::npos
              ? std::string_view(block.text).substr(start)
              : std::string_view(block.text).substr(start, newline - start);
          if (!markup.empty()) {
            markup.push_back('\n');
          }
          markup += "▎ ";
          markup += inlineMarkdownToMarkup(line);
          if (newline == std::string::npos) {
            break;
          }
          start = newline + 1;
        }
        parent->addChild(makeSelectableText(
            std::move(markup), Style::fontSizeBody, FontWeight::Normal, colorSpecFromRole(ColorRole::OnSurfaceVariant),
            maxWidth, true, onCopied
        ));
        break;
      }
      case AiMarkdownBlockKind::Code:
        parent->addChild(makeCodeCard(block.text, innerWidth(maxWidth), onCopied));
        break;
      case AiMarkdownBlockKind::Separator:
        parent->addChild(ui::separator({}));
        break;
      }
    }
  }
} // namespace

AiPanelDialog::AiPanelDialog(
    std::function<void(const std::string&, const std::vector<luciole::ai::AiAttachment>&)> send,
    std::function<void()> stop, std::function<void()> confirmExecute, std::function<void()> cancelExecute,
    std::function<void()> close, std::function<void(const std::string&)> selectProfile,
    std::function<bool()> pasteClipboard, std::function<void(const std::string&)> addFilePath
)
    : m_onSend(std::move(send)), m_onStop(std::move(stop)), m_onConfirmExecute(std::move(confirmExecute)),
      m_onCancelExecute(std::move(cancelExecute)), m_onClose(std::move(close)),
      m_onSelectProfile(std::move(selectProfile)), m_onPasteClipboard(std::move(pasteClipboard)),
      m_onAddFilePath(std::move(addFilePath)) {
  setDirection(FlexDirection::Vertical);
  setAlign(FlexAlign::Stretch);
  luciole::applyDialogStyle(*this);
  const auto literal = [](Label& label) { label.setUseMarkup(false); };
  const auto captionColor = colorSpecFromRole(ColorRole::OnSurfaceVariant);

  auto profileSelect = std::make_unique<Select>();
  m_profileSelect = profileSelect.get();
  profileSelect->setFontSize(Style::fontSizeCaption);
  profileSelect->setControlHeight(28.0F);
  profileSelect->setGlyphSize(12.0F);
  profileSelect->setMinWidth(240.0F);
  profileSelect->setMaxWidth(380.0F);
  profileSelect->setOnSelectionChanged([this](std::size_t index, std::string_view) {
    if (index < m_profileNames.size() && m_onSelectProfile) {
      m_onSelectProfile(m_profileNames[index]);
    }
  });

  addChild(
      ui::column(
          {.align = FlexAlign::Stretch, .gap = Style::spaceSm},
          ui::row(
              {.align = FlexAlign::Center, .gap = Style::spaceSm},
              ui::glyph({.glyph = "sparkles", .color = colorSpecFromRole(ColorRole::Primary)}),
              ui::label(
                  {.text = i18n::tr("ai.dialog.title"),
                   .fontSize = Style::fontSizeTitle,
                   .fontWeight = FontWeight::SemiBold,
                   .maxLines = 1,
                   .configure = literal}
              ),
              ui::box(
                  {.out = &m_statusDot,
                   .fill = statusDotColor(luciole::ai::AiStatusLevel::Ready),
                   .radius = 5.0F,
                   .width = 10.0F,
                   .height = 10.0F}
              ),
              std::move(profileSelect), ui::spacer(),
              ui::label(
                  {.out = &m_copyNotice,
                   .text = i18n::tr("ai.chat.copied"),
                   .fontSize = Style::fontSizeCaption,
                   .color = colorSpecFromRole(ColorRole::Primary),
                   .maxLines = 1,
                   .visible = false,
                   .participatesInLayout = false,
                   .configure = literal}
              ),
              ui::button(
                  {.glyph = "x",
                   .glyphSize = Style::baseGlyphSize,
                   .controlHeight = 24.0F,
                   .variant = ButtonVariant::Ghost,
                   .tooltip = i18n::tr("common.close"),
                   .followsCloseButtons = true,
                   .padding = Style::spaceXs,
                   .width = 24.0F,
                   .onClick =
                       [this] {
                         if (m_onClose) {
                           m_onClose();
                         }
                       },
                   .configure = [](
                                    Button& button
                                ) { button.inputArea()->setTabFocusKey(std::string(luciole::kDialogCloseFocusKey)); }}
              )
          ),
          ui::separator({})
      )
  );

  addChild(
      ui::label(
          {.out = &m_context,
           .fontSize = Style::fontSizeCaption,
           .color = captionColor,
           .maxLines = 1,
           .ellipsize = TextEllipsize::Middle,
           .configure = literal}
      )
  );

  auto scroll = ui::scrollView(
      {.out = &m_scroll, .viewportPaddingH = 0.0F, .viewportPaddingV = 0.0F, .height = 520.0F, .flexGrow = 0.0F}
  );
  scroll->setStickToBottom(true);
  scroll->content()->setDirection(FlexDirection::Vertical);
  scroll->content()->setAlign(FlexAlign::Stretch);
  scroll->content()->setGap(Style::spaceSm);
  auto messages = ui::column({.out = &m_messages, .align = FlexAlign::Stretch, .gap = Style::spaceSm});
  scroll->content()->addChild(std::move(messages));
  addChild(std::move(scroll));

  addChild(
      ui::row(
          {.out = &m_confirmRow,
           .align = FlexAlign::Center,
           .gap = Style::spaceSm,
           .paddingV = Style::spaceXs,
           .paddingH = Style::spaceSm,
           .fill = colorSpecFromRole(ColorRole::SurfaceContainerHigh),
           .styleRadius = Style::radiusMd,
           .visible = false,
           .participatesInLayout = false},
          ui::label(
              {.out = &m_confirmLabel,
               .text = i18n::tr("ai.chat.confirm-title"),
               .fontSize = Style::fontSizeCaption,
               .maxLines = 0,
               .flexGrow = 1.0F,
               .configure = literal}
          ),
          ui::button(
              {.out = &m_cancelExecute,
               .text = i18n::tr("common.cancel"),
               .variant = ButtonVariant::Default,
               .onClick =
                   [this] {
                     if (m_onCancelExecute) {
                       m_onCancelExecute();
                     }
                   }}
          ),
          ui::button(
              {.out = &m_confirmExecute,
               .text = i18n::tr("ai.chat.confirm-execute"),
               .glyph = "check",
               .variant = ButtonVariant::Primary,
               .onClick = [this] {
                 if (m_onConfirmExecute) {
                   m_onConfirmExecute();
                 }
               }}
          )
      )
  );

  buildComposer();
}

void AiPanelDialog::buildComposer() {
  addChild(
      ui::column(
          {.out = &m_attachmentsRow,
           .align = FlexAlign::Stretch,
           .gap = 2.0F,
           .visible = false,
           .participatesInLayout = false}
      )
  );

  addChild(
      ui::row(
          {.out = &m_fileRow,
           .align = FlexAlign::Center,
           .gap = Style::spaceSm,
           .visible = false,
           .participatesInLayout = false},
          ui::input(
              {.out = &m_fileInput,
               .placeholder = i18n::tr("ai.chat.file-path-placeholder"),
               .flexGrow = 1.0F,
               .onSubmit = [this](const std::string&) { submitFilePath(); }}
          ),
          ui::button(
              {.text = i18n::tr("ai.chat.file-add"),
               .glyph = "plus",
               .variant = ButtonVariant::Default,
               .onClick = [this] { submitFilePath(); }}
          ),
          ui::button({.text = i18n::tr("common.cancel"), .variant = ButtonVariant::Default, .onClick = [this] {
                        setAttachInputVisible(false);
                      }})
      )
  );

  addChild(
      ui::row(
          {.align = FlexAlign::Center, .gap = Style::spaceSm},
          ui::button(
              {.out = &m_attachButton,
               .glyph = "paperclip",
               .glyphSize = Style::baseGlyphSize,
               .controlHeight = 40.0F,
               .variant = ButtonVariant::Ghost,
               .tooltip = i18n::tr("ai.chat.attach-file"),
               .padding = Style::spaceXs,
               .width = 40.0F,
               .onClick = [this] { setAttachInputVisible(!attachInputVisible()); }}
          ),
          ui::input(
              {.out = &m_input,
               .placeholder = i18n::tr("ai.chat.input-placeholder"),
               .height = 84.0F,
               .flexGrow = 1.0F,
               .onChange =
                   [this](const std::string& text) {
                     m_hasInputText = !trimmed(text).empty();
                     resetHistoryNavigation();
                     updateSendEnabled();
                   },
               .onSubmit = [this](const std::string&) { submitInput(); },
               .configure =
                   [this](Input& input) {
                     input.setMultiline(true);
                     input.setSubmitOnEnter(true);
                     // Ctrl+V (or Shift+Insert) attaches clipboard images/files when there are any;
                     // otherwise the input pastes clipboard text as usual.
                     input.setOnKeyEvent([this](std::uint32_t sym, std::uint32_t modifiers) {
                       if (modifiers == 0 && (KeySymbol::isUp(sym) || KeySymbol::isDown(sym))) {
                         return handleHistoryKey(sym);
                       }
                       const bool ctrl = (modifiers & KeyMod::Ctrl) != 0;
                       const bool shift = (modifiers & KeyMod::Shift) != 0;
                       const bool alt = (modifiers & KeyMod::Alt) != 0;
                       const bool paste = (ctrl && !shift && !alt && (sym == 'v' || sym == 'V'))
                           || (!ctrl && shift && KeySymbol::isInsert(sym));
                       if (!paste) {
                         return false;
                       }
                       return pasteFromClipboard();
                     });
                   }}
          ),
          ui::button(
              {.out = &m_send,
               .glyph = "send",
               .glyphSize = Style::baseGlyphSize,
               .controlHeight = 40.0F,
               .enabled = false,
               .variant = ButtonVariant::Primary,
               .tooltip = i18n::tr("ai.chat.send"),
               .padding = Style::spaceXs,
               .width = 40.0F,
               .onClick = [this] { submitInput(); }}
          ),
          ui::button(
              {.out = &m_stop,
               .glyph = "stop",
               .glyphSize = Style::baseGlyphSize,
               .controlHeight = 40.0F,
               .variant = ButtonVariant::Default,
               .tooltip = i18n::tr("ai.chat.stop"),
               .padding = Style::spaceXs,
               .width = 40.0F,
               .visible = false,
               .participatesInLayout = false,
               .onClick = [this] {
                 if (m_onStop) {
                   m_onStop();
                 }
               }}
          )
      )
  );
}

AiPanelDialog::~AiPanelDialog() {
  if (m_copyNoticeTimer != 0) {
    g_source_remove(m_copyNoticeTimer);
  }
  if (m_thinkingTimer != 0) {
    g_source_remove(m_thinkingTimer);
  }
}

void AiPanelDialog::submitInput() {
  if (m_input == nullptr || !m_configEnabled) {
    return;
  }
  const std::string text = trimmed(m_input->value());
  if ((text.empty() && m_pendingAttachments.empty()) || !m_onSend) {
    return;
  }
  auto attachments = std::move(m_pendingAttachments);
  m_pendingAttachments.clear();
  refreshAttachments();
  m_input->setValue({});
  m_hasInputText = false;
  resetHistoryNavigation();
  if (!text.empty()) {
    m_sentHistory.push_back(text);
  }
  updateSendEnabled();
  m_onSend(text, attachments);
}

void AiPanelDialog::resetHistoryNavigation() {
  m_historyIndex.reset();
  m_historyDraft.clear();
}

void AiPanelDialog::applyHistoryText(std::string_view text) {
  if (m_input == nullptr) {
    return;
  }
  m_input->setValue(text);
  m_hasInputText = !trimmed(text).empty();
  updateSendEnabled();
}

bool AiPanelDialog::handleHistoryKey(std::uint32_t sym) {
  if (m_input == nullptr) {
    return false;
  }
  if (KeySymbol::isUp(sym)) {
    if (!m_sentHistory.empty()) {
      if (!m_historyIndex.has_value()) {
        m_historyDraft = m_input->value();
        m_historyIndex = m_sentHistory.size() - 1;
      } else if (*m_historyIndex > 0) {
        --*m_historyIndex;
      }
      applyHistoryText(m_sentHistory[*m_historyIndex]);
    }
    return true;
  }
  if (KeySymbol::isDown(sym)) {
    if (!m_historyIndex.has_value()) {
      return true;
    }
    if (*m_historyIndex + 1 < m_sentHistory.size()) {
      ++*m_historyIndex;
      applyHistoryText(m_sentHistory[*m_historyIndex]);
    } else {
      const std::string draft = std::move(m_historyDraft);
      resetHistoryNavigation();
      applyHistoryText(draft);
    }
    return true;
  }
  return false;
}

void AiPanelDialog::updateSendEnabled() {
  const bool canSend = m_configEnabled && (m_hasInputText || !m_pendingAttachments.empty());
  if (m_send != nullptr) {
    const bool visible = !m_busy || canSend;
    m_send->setVisible(visible);
    m_send->setParticipatesInLayout(visible);
    m_send->setEnabled(canSend);
  }
  if (m_stop != nullptr) {
    m_stop->setVisible(m_busy);
    m_stop->setParticipatesInLayout(m_busy);
    m_stop->setEnabled(true);
  }
}

bool AiPanelDialog::addPendingAttachment(const luciole::ai::AiAttachment& attachment) {
  if (m_pendingAttachments.size() >= luciole::ai::kMaxPendingAttachments) {
    return false;
  }
  m_pendingAttachments.push_back(attachment);
  refreshAttachments();
  return true;
}

void AiPanelDialog::removePendingAttachment(std::size_t index) {
  if (index >= m_pendingAttachments.size()) {
    return;
  }
  m_pendingAttachments.erase(m_pendingAttachments.begin() + static_cast<std::ptrdiff_t>(index));
  refreshAttachments();
}

void AiPanelDialog::clearPendingAttachments() {
  if (m_pendingAttachments.empty()) {
    return;
  }
  m_pendingAttachments.clear();
  refreshAttachments();
}

void AiPanelDialog::refreshAttachments() {
  if (m_attachmentsRow == nullptr) {
    return;
  }
  while (!m_attachmentsRow->children().empty()) {
    m_attachmentsRow->removeChild(m_attachmentsRow->children().back().get());
  }
  for (std::size_t index = 0; index < m_pendingAttachments.size(); ++index) {
    const auto& attachment = m_pendingAttachments[index];
    const std::string label = i18n::tr(
        attachment.kind == luciole::ai::AiAttachmentKind::Image ? "ai.chat.attachment-image"
                                                                : "ai.chat.attachment-file",
        "name", attachment.name
    );
    m_attachmentsRow->addChild(
        ui::row(
            {.align = FlexAlign::Center, .gap = Style::spaceSm, .paddingV = 2.0F},
            ui::label(
                {.text = label,
                 .fontSize = Style::fontSizeCaption,
                 .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
                 .maxLines = 1,
                 .ellipsize = TextEllipsize::Middle,
                 .flexGrow = 1.0F,
                 .configure = [](Label& label) { label.setUseMarkup(false); }}
            ),
            ui::button(
                {.glyph = "x",
                 .glyphSize = 12.0F,
                 .controlHeight = 22.0F,
                 .variant = ButtonVariant::Ghost,
                 .tooltip = i18n::tr("ai.chat.attachment-remove"),
                 .padding = Style::spaceXs,
                 .width = 22.0F,
                 .onClick = [this, index] { removePendingAttachment(index); }}
            )
        )
    );
  }
  const bool visible = !m_pendingAttachments.empty();
  m_attachmentsRow->setVisible(visible);
  m_attachmentsRow->setParticipatesInLayout(visible);
  updateSendEnabled();
  layoutChanged();
}

bool AiPanelDialog::attachInputVisible() const { return m_fileRow != nullptr && m_fileRow->visible(); }

bool AiPanelDialog::pasteFromClipboard() {
  if (!m_onPasteClipboard || !m_configEnabled) {
    return false;
  }
  return m_onPasteClipboard();
}

void AiPanelDialog::setAttachInputVisible(bool visible) {
  if (m_fileRow == nullptr) {
    return;
  }
  if (!visible && m_fileInput != nullptr) {
    m_fileInput->setValue({});
  }
  m_fileRow->setVisible(visible);
  m_fileRow->setParticipatesInLayout(visible);
  layoutChanged();
}

void AiPanelDialog::submitFilePath() {
  if (m_fileInput == nullptr) {
    return;
  }
  const std::string path = trimmed(m_fileInput->value());
  if (path.empty()) {
    return;
  }
  m_fileInput->setValue({});
  setAttachInputVisible(false);
  if (m_onAddFilePath) {
    m_onAddFilePath(path);
  }
}

Flex* AiPanelDialog::addBubbleRow(FlexJustify justify, bool assistant, ColorSpec fill, float maxWidth, float padding) {
  Flex* bubble = nullptr;
  auto bubbleNode = ui::column(
      {.out = &bubble,
       .align = FlexAlign::Stretch,
       .gap = 4.0F,
       .padding = padding,
       .fill = fill,
       .styleRadius = Style::radiusMd,
       .maxWidth = maxWidth}
  );
  auto row = ui::row({.align = FlexAlign::Start, .justify = justify, .gap = Style::spaceSm});
  if (assistant) {
    row->addChild(makeAvatar("robot", ColorRole::SecondaryContainer, ColorRole::OnSecondaryContainer));
  }
  row->addChild(std::move(bubbleNode));
  if (!assistant) {
    row->addChild(makeAvatar("user", ColorRole::Primary, ColorRole::OnPrimary));
  }
  m_messages->addChild(std::move(row));
  return bubble;
}

void AiPanelDialog::layoutChanged() {
  markLayoutDirty();
  scrollToBottom();
}

void AiPanelDialog::scrollToBottom() {
  if (m_scroll != nullptr) {
    m_scroll->requestScrollToBottom();
  }
}

void AiPanelDialog::setContext(const std::string& directory, const std::vector<std::string>& selectedFiles) {
  if (m_context == nullptr) {
    return;
  }
  if (selectedFiles.empty()) {
    m_context->setText(i18n::tr("ai.chat.context-none", "dir", directory));
  } else {
    constexpr std::size_t kShown = 8;
    std::string list;
    for (std::size_t i = 0; i < selectedFiles.size() && i < kShown; ++i) {
      if (!list.empty()) {
        list += ", ";
      }
      list += selectedFiles[i];
    }
    if (selectedFiles.size() > kShown) {
      list += ", …";
    }
    m_context->setText(i18n::tr("ai.chat.context", "dir", directory, "files", list));
  }
  markLayoutDirty();
}

void AiPanelDialog::addUserMessage(const std::string& text, const std::vector<luciole::ai::AiAttachment>& attachments) {
  auto* bubble =
      addBubbleRow(FlexJustify::End, false, colorSpecFromRole(ColorRole::PrimaryContainer), 600.0F, Style::spaceSm);
  const float contentWidth = innerWidth(600.0F);
  if (!trimmed(text).empty()) {
    bubble->addChild(makeSelectableText(
        text, Style::fontSizeBody, FontWeight::Normal, colorSpecFromRole(ColorRole::OnPrimaryContainer), contentWidth,
        false, [this] { notifyCopied(); }
    ));
  }
  for (const auto& attachment : attachments) {
    const std::string label = i18n::tr(
        attachment.kind == luciole::ai::AiAttachmentKind::Image ? "ai.chat.attachment-image"
                                                                : "ai.chat.attachment-file",
        "name", attachment.name
    );
    bubble->addChild(
        ui::label(
            {.text = label,
             .fontSize = Style::fontSizeCaption,
             .color = colorSpecFromRole(ColorRole::OnPrimaryContainer),
             .maxWidth = contentWidth,
             .maxLines = 1,
             .ellipsize = TextEllipsize::Middle,
             .configure = [](Label& label) { label.setUseMarkup(false); }}
        )
    );
  }
  layoutChanged();
}

void AiPanelDialog::addAssistantMessage(const std::string& text) {
  auto* bubble = addBubbleRow(
      FlexJustify::Start, true, colorSpecFromRole(ColorRole::SurfaceContainerHigh), 640.0F, Style::spaceSm
  );
  addMarkdownBlocks(bubble, text, innerWidth(640.0F), [this] { notifyCopied(); });
  layoutChanged();
}

void AiPanelDialog::addToolMessage(const std::string& text, bool error) {
  const auto color = colorSpecFromRole(error ? ColorRole::Error : ColorRole::OnSurfaceVariant);
  auto row = ui::row(
      {.align = FlexAlign::Center, .justify = FlexJustify::Center, .gap = Style::spaceSm, .paddingV = 4.0F},
      ui::label(
          {.text = text,
           .fontSize = Style::fontSizeCaption,
           .color = color,
           .maxWidth = 680.0F,
           .maxLines = 0,
           .configure = [](Label& label) { label.setUseMarkup(false); }}
      )
  );
  m_messages->addChild(std::move(row));
  layoutChanged();
}

void AiPanelDialog::addScriptMessage(const luciole::ai::AiScriptResult& script, bool copied) {
  auto* bubble = addBubbleRow(
      FlexJustify::Start, true, colorSpecFromRole(ColorRole::SurfaceContainerHigh), 680.0F, Style::spaceSm
  );
  const auto captionColor = colorSpecFromRole(ColorRole::OnSurfaceVariant);
  const float contentWidth = innerWidth(680.0F);
  const std::string meta = i18n::tr("ai.chat.script-meta", "language", script.language);
  if (copied) {
    auto* header = bubble->addChild(
        ui::row(
            {.align = FlexAlign::Center, .gap = Style::spaceSm},
            ui::label({.text = meta, .fontSize = Style::fontSizeCaption, .color = captionColor, .flexGrow = 1.0F}),
            ui::label(
                {.text = i18n::tr("ai.chat.copied"),
                 .fontSize = Style::fontSizeCaption,
                 .color = colorSpecFromRole(ColorRole::Primary)}
            )
        )
    );
    (void)header;
  } else {
    bubble->addChild(ui::label({.text = meta, .fontSize = Style::fontSizeCaption, .color = captionColor}));
  }
  if (!script.explanation.empty()) {
    bubble->addChild(makeSelectableText(
        script.explanation, Style::fontSizeBody, FontWeight::Normal, colorSpecFromRole(ColorRole::OnSurface),
        contentWidth, false, [this] { notifyCopied(); }
    ));
  }
  bubble->addChild(makeCodeCard(script.script, innerWidth(contentWidth), [this] { notifyCopied(); }));
  layoutChanged();
}

void AiPanelDialog::addExecutionMessage(const luciole::ai::ExecutionResult& result) {
  auto* bubble = addBubbleRow(
      FlexJustify::Start, true, colorSpecFromRole(ColorRole::SurfaceContainerHigh), 680.0F, Style::spaceSm
  );
  const auto captionColor = colorSpecFromRole(ColorRole::OnSurfaceVariant);
  std::string title = i18n::tr("ai.chat.exec-title");
  title += " · ";
  title += i18n::tr("ai.chat.exit-code", "code", result.exitCode);
  if (result.cancelled) {
    title += ' ';
    title += i18n::tr("ai.chat.cancelled");
  }
  bubble->addChild(
      ui::label(
          {.text = title,
           .fontSize = Style::fontSizeCaption,
           .color = captionColor,
           .maxWidth = innerWidth(680.0F),
           .maxLines = 0}
      )
  );
  std::string output = result.stdoutText;
  if (!result.stderrText.empty()) {
    if (!output.empty()) {
      output += '\n';
    }
    output += result.stderrText;
  }
  if (trimmed(output).empty()) {
    output = i18n::tr("ai.chat.no-output");
  }
  bubble->addChild(makeCodeCard(output, innerWidth(innerWidth(680.0F)), [this] { notifyCopied(); }));
  layoutChanged();
}

void AiPanelDialog::setStatus(luciole::ai::AiStatusLevel level) {
  if (m_statusDot == nullptr) {
    return;
  }
  m_statusDot->setFill(statusDotColor(level));
}

void AiPanelDialog::setBusy(bool busy, std::string_view hint) {
  const bool wasBusy = m_busy;
  m_busy = busy;
  if (m_input != nullptr) {
    m_input->setEnabled(m_configEnabled);
  }
  updateSendEnabled();
  if (busy && !wasBusy) {
    startThinkingTimer();
  } else if (!busy && wasBusy) {
    stopThinkingTimer();
  }
  showThinking(busy, hint);
}

void AiPanelDialog::startThinkingTimer() {
  m_busyStarted = std::chrono::steady_clock::now();
  if (m_thinkingTimer != 0) {
    g_source_remove(m_thinkingTimer);
  }
  m_thinkingTimer = g_timeout_add_seconds(
      1,
      [](gpointer data) -> gboolean {
        static_cast<AiPanelDialog*>(data)->refreshThinkingElapsed();
        return G_SOURCE_CONTINUE;
      },
      this
  );
}

void AiPanelDialog::stopThinkingTimer() {
  if (m_thinkingTimer != 0) {
    g_source_remove(m_thinkingTimer);
    m_thinkingTimer = 0;
  }
}

void AiPanelDialog::refreshThinkingElapsed() {
  if (m_thinkingElapsed == nullptr) {
    return;
  }
  const auto seconds =
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - m_busyStarted).count();
  m_thinkingElapsed->setText(i18n::tr("ai.chat.elapsed-seconds", "seconds", static_cast<long long>(seconds)));
}

// A spinning icon plus a short hint and the elapsed time pinned under the newest message while a
// request or a script runs.
void AiPanelDialog::showThinking(bool busy, std::string_view hint) {
  if (m_messages == nullptr) {
    return;
  }
  const std::string text = hint.empty() ? i18n::tr("ai.chat.status.thinking") : std::string(hint);
  if (!busy) {
    if (m_thinkingRow != nullptr) {
      if (m_thinkingSpinner != nullptr) {
        m_thinkingSpinner->stop();
      }
      m_messages->removeChild(m_thinkingRow);
      m_thinkingRow = nullptr;
      m_thinkingSpinner = nullptr;
      m_thinkingLabel = nullptr;
      m_thinkingElapsed = nullptr;
      layoutChanged();
    }
    return;
  }
  if (m_thinkingRow == nullptr) {
    auto row = ui::row(
        {.out = &m_thinkingRow, .align = FlexAlign::Center, .gap = Style::spaceSm, .paddingV = 4.0F, .paddingH = 4.0F},
        ui::spinner(
            {.out = &m_thinkingSpinner,
             .color = colorSpecFromRole(ColorRole::Primary),
             .spinnerSize = 16.0F,
             .spinning = true}
        ),
        ui::label(
            {.out = &m_thinkingLabel,
             .text = text,
             .fontSize = Style::fontSizeCaption,
             .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
             .maxLines = 1,
             .configure = [](Label& label) { label.setUseMarkup(false); }}
        ),
        ui::label(
            {.out = &m_thinkingElapsed,
             .text = i18n::tr("ai.chat.elapsed-seconds", "seconds", 0LL),
             .fontSize = Style::fontSizeCaption,
             .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
             .maxLines = 1,
             .configure = [](Label& label) { label.setUseMarkup(false); }}
        )
    );
    m_messages->addChild(std::move(row));
    refreshThinkingElapsed();
  } else {
    if (m_thinkingLabel != nullptr && m_thinkingLabel->text() != text) {
      m_thinkingLabel->setText(text);
    }
    // Keep the indicator below the latest message when a tool step appended one meanwhile.
    const auto& children = m_messages->children();
    if (!children.empty() && children.back().get() != m_thinkingRow) {
      m_messages->addChild(m_messages->removeChild(m_thinkingRow));
    }
    if (m_thinkingSpinner != nullptr && !m_thinkingSpinner->spinning()) {
      m_thinkingSpinner->start();
    }
    refreshThinkingElapsed();
  }
  layoutChanged();
}

void AiPanelDialog::notifyCopied() {
  if (m_copyNotice == nullptr) {
    return;
  }
  m_copyNotice->setVisible(true);
  m_copyNotice->setParticipatesInLayout(true);
  markLayoutDirty();
  if (m_copyNoticeTimer != 0) {
    g_source_remove(m_copyNoticeTimer);
  }
  m_copyNoticeTimer = g_timeout_add(
      1600,
      [](gpointer data) -> gboolean {
        auto* self = static_cast<AiPanelDialog*>(data);
        self->m_copyNoticeTimer = 0;
        if (self->m_copyNotice != nullptr) {
          self->m_copyNotice->setVisible(false);
          self->m_copyNotice->setParticipatesInLayout(false);
          self->markLayoutDirty();
        }
        return G_SOURCE_REMOVE;
      },
      this
  );
}

bool AiPanelDialog::copyNoticeVisible() const { return m_copyNotice != nullptr && m_copyNotice->visible(); }

void AiPanelDialog::setProfiles(const std::vector<luciole::ai::AiProfile>& profiles, const std::string& activeName) {
  if (m_profileSelect == nullptr) {
    return;
  }
  m_profileNames.clear();
  std::vector<std::string> options;
  options.reserve(profiles.size());
  std::size_t activeIndex = 0;
  for (std::size_t index = 0; index < profiles.size(); ++index) {
    m_profileNames.push_back(profiles[index].name);
    options.push_back(luciole::ai::profileDisplayText(profiles[index]));
    if (profiles[index].name == activeName) {
      activeIndex = index;
    }
  }
  m_profileSelect->setOptions(std::move(options));
  if (m_profileNames.empty()) {
    m_profileSelect->clearSelection();
  } else {
    m_profileSelect->setSelectedIndexSilently(activeIndex);
  }
  m_profileSelect->setEnabled(m_configEnabled);
  markLayoutDirty();
}

void AiPanelDialog::setConfigurationEnabled(bool enabled) {
  m_configEnabled = enabled;
  if (m_input != nullptr) {
    m_input->setEnabled(enabled);
  }
  if (m_attachButton != nullptr) {
    m_attachButton->setEnabled(enabled);
  }
  if (m_fileInput != nullptr) {
    m_fileInput->setEnabled(enabled);
  }
  if (m_profileSelect != nullptr) {
    m_profileSelect->setEnabled(enabled);
  }
  updateSendEnabled();
}

void AiPanelDialog::setInstruction(std::string_view text, bool selectAll) {
  if (m_input == nullptr) {
    return;
  }
  resetHistoryNavigation();
  m_input->setValue(text);
  m_hasInputText = !trimmed(text).empty();
  if (selectAll) {
    m_input->selectAll();
  }
  updateSendEnabled();
}

void AiPanelDialog::setConfirmationVisible(bool visible, std::string_view message) {
  if (m_confirmRow == nullptr) {
    return;
  }
  if (visible && m_confirmLabel != nullptr && !message.empty()) {
    m_confirmLabel->setText(message);
  }
  m_confirmRow->setVisible(visible);
  m_confirmRow->setParticipatesInLayout(visible);
  markLayoutDirty();
}
