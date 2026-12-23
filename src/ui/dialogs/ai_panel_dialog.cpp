#include "ui/dialogs/ai_panel_dialog.h"

#include "i18n/i18n.h"
#include "ui/builders.h"
#include "ui/controls/box.h"
#include "ui/controls/input.h"
#include "ui/controls/label.h"
#include "ui/controls/scroll_view.h"
#include "ui/controls/selectable_label.h"
#include "ui/controls/spinner.h"
#include "ui/dialogs/ai_markdown.h"
#include "ui/dialogs/dialog_chrome.h"
#include "ui/palette.h"
#include "ui/style.h"

#include <algorithm>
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

  std::unique_ptr<Flex> makeCodeCard(const std::string& code, float labelMaxWidth) {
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
            {.label = {
                 .text = code,
                 .fontSize = Style::fontSizeCaption,
                 .fontFamily = "monospace",
                 .maxWidth = labelMaxWidth,
                 .maxLines = 0
             }}
        )
    );
  }

  // Renders assistant Markdown (headings, lists, quotes, code blocks, tables, inline emphasis) into widgets.
  void addMarkdownBlocks(Flex* parent, const std::string& markdown, float maxWidth) {
    const auto blocks = parseAiMarkdown(markdown);
    if (blocks.empty()) {
      parent->addChild(
          ui::label(
              {.text = markdown,
               .fontSize = Style::fontSizeBody,
               .maxWidth = maxWidth,
               .maxLines = 0,
               .configure = [](Label& label) { label.setUseMarkup(false); }}
          )
      );
      return;
    }
    for (const auto& block : blocks) {
      switch (block.kind) {
      case AiMarkdownBlockKind::Heading: {
        const float fontSize = block.level <= 1 ? 18.0F : (block.level == 2 ? Style::fontSizeTitle : 15.0F);
        parent->addChild(
            ui::label(
                {.text = inlineMarkdownToMarkup(block.text),
                 .fontSize = fontSize,
                 .fontWeight = FontWeight::SemiBold,
                 .maxWidth = maxWidth,
                 .maxLines = 0,
                 .configure = [](Label& label) { label.setUseMarkup(true); }}
            )
        );
        break;
      }
      case AiMarkdownBlockKind::Paragraph:
      case AiMarkdownBlockKind::List:
        parent->addChild(
            ui::label(
                {.text = inlineMarkdownToMarkup(block.text),
                 .fontSize = Style::fontSizeBody,
                 .maxWidth = maxWidth,
                 .maxLines = 0,
                 .configure = [](Label& label) { label.setUseMarkup(true); }}
            )
        );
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
        parent->addChild(
            ui::label(
                {.text = markup,
                 .fontSize = Style::fontSizeBody,
                 .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
                 .maxWidth = maxWidth,
                 .maxLines = 0,
                 .configure = [](Label& label) { label.setUseMarkup(true); }}
            )
        );
        break;
      }
      case AiMarkdownBlockKind::Code:
        parent->addChild(makeCodeCard(block.text, innerWidth(maxWidth)));
        break;
      case AiMarkdownBlockKind::Separator:
        parent->addChild(ui::separator({}));
        break;
      }
    }
  }
} // namespace

AiPanelDialog::AiPanelDialog(
    std::function<void(const std::string&)> send, std::function<void()> stop, std::function<void()> confirmExecute,
    std::function<void()> cancelExecute, std::function<void()> close
)
    : m_onSend(std::move(send)), m_onStop(std::move(stop)), m_onConfirmExecute(std::move(confirmExecute)),
      m_onCancelExecute(std::move(cancelExecute)), m_onClose(std::move(close)) {
  setDirection(FlexDirection::Vertical);
  setAlign(FlexAlign::Stretch);
  luciole::applyDialogStyle(*this);
  const auto literal = [](Label& label) { label.setUseMarkup(false); };
  const auto captionColor = colorSpecFromRole(ColorRole::OnSurfaceVariant);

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
              ui::spacer(),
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

  addChild(
      ui::row(
          {.align = FlexAlign::Center, .gap = Style::spaceSm},
          ui::input(
              {.out = &m_input,
               .placeholder = i18n::tr("ai.chat.input-placeholder"),
               .height = 84.0F,
               .flexGrow = 1.0F,
               .onChange =
                   [this](const std::string& text) {
                     m_hasInputText = !trimmed(text).empty();
                     updateSendEnabled();
                   },
               .onSubmit = [this](const std::string&) { submitInput(); },
               .configure =
                   [](Input& input) {
                     input.setMultiline(true);
                     input.setSubmitOnEnter(true);
                   }}
          ),
          ui::button(
              {.out = &m_send,
               .text = i18n::tr("ai.chat.send"),
               .glyph = "send",
               .enabled = false,
               .variant = ButtonVariant::Primary,
               .onClick = [this] { submitInput(); }}
          ),
          ui::button(
              {.out = &m_stop,
               .text = i18n::tr("ai.chat.stop"),
               .variant = ButtonVariant::Default,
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

void AiPanelDialog::submitInput() {
  if (m_input == nullptr || !m_configEnabled) {
    return;
  }
  const std::string text = trimmed(m_input->value());
  if (text.empty() || !m_onSend) {
    return;
  }
  m_input->setValue({});
  m_hasInputText = false;
  updateSendEnabled();
  m_onSend(text);
}

void AiPanelDialog::updateSendEnabled() {
  if (m_send != nullptr) {
    m_send->setVisible(!m_busy);
    m_send->setParticipatesInLayout(!m_busy);
    m_send->setEnabled(m_configEnabled && !m_busy && m_hasInputText);
  }
  if (m_stop != nullptr) {
    m_stop->setVisible(m_busy);
    m_stop->setParticipatesInLayout(m_busy);
    m_stop->setEnabled(true);
  }
}

Flex* AiPanelDialog::addBubbleRow(FlexJustify justify, ColorSpec fill, float maxWidth, float padding) {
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
  auto row = ui::row({.align = FlexAlign::Center, .justify = justify, .gap = Style::spaceSm}, std::move(bubbleNode));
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

void AiPanelDialog::addUserMessage(const std::string& text) {
  auto* bubble = addBubbleRow(FlexJustify::End, colorSpecFromRole(ColorRole::PrimaryContainer), 600.0F, Style::spaceSm);
  bubble->addChild(
      ui::label(
          {.text = text,
           .fontSize = Style::fontSizeBody,
           .color = colorSpecFromRole(ColorRole::OnPrimaryContainer),
           .maxWidth = innerWidth(600.0F),
           .maxLines = 0,
           .configure = [](Label& label) { label.setUseMarkup(false); }}
      )
  );
  layoutChanged();
}

void AiPanelDialog::addAssistantMessage(const std::string& text) {
  auto* bubble =
      addBubbleRow(FlexJustify::Start, colorSpecFromRole(ColorRole::SurfaceContainerHigh), 640.0F, Style::spaceSm);
  addMarkdownBlocks(bubble, text, innerWidth(640.0F));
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
  auto* bubble =
      addBubbleRow(FlexJustify::Start, colorSpecFromRole(ColorRole::SurfaceContainerHigh), 680.0F, Style::spaceSm);
  const auto captionColor = colorSpecFromRole(ColorRole::OnSurfaceVariant);
  const float contentWidth = innerWidth(680.0F);
  const std::string meta = i18n::tr("ai.chat.script-meta", "language", script.language, "risk", script.riskLevel);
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
    bubble->addChild(
        ui::label(
            {.text = script.explanation,
             .fontSize = Style::fontSizeBody,
             .maxWidth = contentWidth,
             .maxLines = 0,
             .configure = [](Label& label) { label.setUseMarkup(false); }}
        )
    );
  }
  bubble->addChild(makeCodeCard(script.script, innerWidth(contentWidth)));
  layoutChanged();
}

void AiPanelDialog::addExecutionMessage(bool dryRun, const luciole::ai::ExecutionResult& result) {
  auto* bubble =
      addBubbleRow(FlexJustify::Start, colorSpecFromRole(ColorRole::SurfaceContainerHigh), 680.0F, Style::spaceSm);
  const auto captionColor = colorSpecFromRole(ColorRole::OnSurfaceVariant);
  std::string title = i18n::tr(dryRun ? "ai.chat.dry-run-title" : "ai.chat.exec-title");
  title += " · ";
  title += i18n::tr("ai.chat.exit-code", "code", result.exitCode);
  if (result.timedOut) {
    title += ' ';
    title += i18n::tr("ai.chat.timed-out");
  }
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
  bubble->addChild(makeCodeCard(output, innerWidth(innerWidth(680.0F))));
  layoutChanged();
}

void AiPanelDialog::setStatus(luciole::ai::AiStatusLevel level) {
  if (m_statusDot == nullptr) {
    return;
  }
  m_statusDot->setFill(statusDotColor(level));
}

void AiPanelDialog::setBusy(bool busy, std::string_view hint) {
  m_busy = busy;
  if (m_input != nullptr) {
    m_input->setEnabled(m_configEnabled);
  }
  updateSendEnabled();
  showThinking(busy, hint);
}

// A spinning icon plus a short hint pinned under the newest message while a request or a script runs.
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
        )
    );
    m_messages->addChild(std::move(row));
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
  }
  layoutChanged();
}

void AiPanelDialog::setConfigurationEnabled(bool enabled) {
  m_configEnabled = enabled;
  if (m_input != nullptr) {
    m_input->setEnabled(enabled);
  }
  updateSendEnabled();
}

void AiPanelDialog::setInstruction(std::string_view text, bool selectAll) {
  if (m_input == nullptr) {
    return;
  }
  m_input->setValue(text);
  m_hasInputText = !trimmed(text).empty();
  if (selectAll) {
    m_input->selectAll();
  }
  updateSendEnabled();
}

void AiPanelDialog::setConfirmationVisible(bool visible) {
  if (m_confirmRow == nullptr) {
    return;
  }
  m_confirmRow->setVisible(visible);
  m_confirmRow->setParticipatesInLayout(visible);
  markLayoutDirty();
}
