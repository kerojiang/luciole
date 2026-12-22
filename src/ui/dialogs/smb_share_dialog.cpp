#include "ui/dialogs/smb_share_dialog.h"

#include "i18n/i18n.h"
#include "ui/builders.h"
#include "ui/controls/button.h"
#include "ui/controls/checkbox.h"
#include "ui/controls/input.h"
#include "ui/controls/label.h"
#include "ui/dialogs/dialog_chrome.h"
#include "ui/palette.h"
#include "ui/style.h"

#include <cctype>
#include <filesystem>
#include <utility>

namespace {
  constexpr float kFieldLabelWidth = 76.0F;

  std::string trimmed(std::string_view text) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
      text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) {
      text.remove_suffix(1);
    }
    return std::string(text);
  }

  // Same default as the reference script: basename of the normalised folder path.
  std::string defaultShareName(const std::string& folder) {
    const auto name = std::filesystem::path(folder).filename();
    return name.empty() ? std::string{} : name.string();
  }
} // namespace

SmbShareDialog::SmbShareDialog(
    std::string folder, std::optional<luciole::SmbShare> existing,
    std::function<std::string(const luciole::SmbShareRequest&)> submit, std::function<std::string()> unshare,
    std::function<void()> cancel
)
    : m_folder(std::move(folder)), m_existing(existing.has_value()), m_submit(std::move(submit)),
      m_unshare(std::move(unshare)) {
  setDirection(FlexDirection::Vertical);
  setAlign(FlexAlign::Stretch);
  luciole::applyDialogStyle(*this);
  const auto close = [cancel = std::move(cancel)] {
    if (cancel) {
      cancel();
    }
  };
  addChild(luciole::dialogHeader(i18n::tr("smb.share.dialog.title"), "share", close));

  const auto plain = [](Label& label) { label.setUseMarkup(false); };
  const auto fieldLabel = [](const std::string& text) {
    return ui::label({.text = text, .width = kFieldLabelWidth, .maxLines = 1});
  };
  auto body = ui::column({.align = FlexAlign::Stretch, .gap = Style::spaceSm});
  body->addChild(
      ui::row(
          {.align = FlexAlign::Center, .gap = Style::spaceSm},
          fieldLabel(i18n::tr("smb.share.field.folder")),
          ui::label(
              {.text = m_folder,
               .maxLines = 1,
               .ellipsize = TextEllipsize::End,
               .flexGrow = 1.0F,
               .configure = plain}
          )
      )
  );
  body->addChild(
      ui::row(
          {.align = FlexAlign::Center, .gap = Style::spaceSm},
          fieldLabel(i18n::tr("smb.share.field.name")),
          ui::input(
              {.out = &m_name,
               .value = existing ? existing->name : defaultShareName(m_folder),
               .flexGrow = 1.0F,
               .onSubmit = [this](const std::string&) { this->submit(); }}
          )
      )
  );
  body->addChild(
      ui::row(
          {.align = FlexAlign::Center, .gap = Style::spaceSm},
          fieldLabel(i18n::tr("smb.share.field.comment")),
          ui::input(
              {.out = &m_comment,
               .value = existing ? existing->comment : std::string{},
               .flexGrow = 1.0F,
               .onSubmit = [this](const std::string&) { this->submit(); }}
          )
      )
  );
  body->addChild(
      ui::row(
          {.align = FlexAlign::Center, .gap = Style::spaceSm},
          ui::checkbox({.out = &m_writable, .checked = existing.has_value() && existing->writable}),
          ui::label(
              {.text = i18n::tr("smb.share.option.writable"), .flexGrow = 1.0F, .configure = plain}
          )
      )
  );
  body->addChild(
      ui::row(
          {.align = FlexAlign::Center, .gap = Style::spaceSm},
          ui::checkbox({.out = &m_guest, .checked = existing.has_value() && existing->guest, .enabled = false}),
          ui::label(
              {.text = i18n::tr("smb.share.option.guest"), .flexGrow = 1.0F, .configure = plain}
          )
      )
  );
  // nemo-share's tooltip, shown inline while the server does not allow guest shares.
  body->addChild(
      ui::label(
          {.out = &m_guestHint,
           .text = i18n::tr("smb.share.option.guest-unsupported"),
           .fontSize = Style::fontSizeCaption,
           .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
           .maxLines = 3,
           .configure = plain}
      )
  );
  if (existing) {
    body->addChild(
        ui::label(
            {.out = &m_existingHint,
             .text = i18n::tr("smb.share.status.existing", "name", existing->name),
             .fontSize = Style::fontSizeCaption,
             .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
             .maxLines = 3,
             .configure = plain}
        )
    );
  }
  body->addChild(
      ui::label(
          {.out = &m_error,
           .color = colorSpecFromRole(ColorRole::Error),
           .maxLines = 3,
           .configure = plain}
      )
  );
  addChild(std::move(body));

  auto footer = ui::row({.align = FlexAlign::Center, .gap = Style::spaceSm});
  footer->addChild(
      ui::label(
          {.out = &m_status,
           .fontSize = Style::fontSizeCaption,
           .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
           .maxLines = 1,
           .flexGrow = 1.0F,
           .configure = plain}
      )
  );
  footer->addChild(
      ui::button({.text = i18n::tr("common.cancel"), .variant = ButtonVariant::Default, .onClick = close})
  );
  if (existing) {
    footer->addChild(
        ui::button(
            {.out = &m_unshareButton,
             .text = i18n::tr("smb.share.button.unshare"),
             .variant = ButtonVariant::Destructive,
             .onClick = [this] { this->unshare(); }}
        )
    );
  }
  footer->addChild(
      ui::button(
          {.out = &m_create,
           .text = existing ? i18n::tr("smb.share.button.update") : i18n::tr("smb.share.button.create"),
           .variant = ButtonVariant::Primary,
           .onClick = [this] { this->submit(); }}
      )
  );
  addChild(std::move(footer));
  m_busyMessage =
      existing ? i18n::tr("smb.share.status.updating") : i18n::tr("smb.share.status.creating");
}

InputArea* SmbShareDialog::focusArea() const { return m_name != nullptr ? m_name->inputArea() : nullptr; }

void SmbShareDialog::setGuestsSupported(bool supported) {
  m_guestsSupported = supported;
  if (m_guest != nullptr) {
    m_guest->setEnabled(supported && !m_busy);
    if (!supported) {
      m_guest->setChecked(false);
    }
  }
  if (m_guestHint != nullptr) {
    m_guestHint->setVisible(!supported);
    m_guestHint->setParticipatesInLayout(!supported);
  }
  markLayoutDirty();
}

void SmbShareDialog::setBusy(bool busy) {
  m_busy = busy;
  if (m_name != nullptr) {
    m_name->setEnabled(!busy);
  }
  if (m_comment != nullptr) {
    m_comment->setEnabled(!busy);
  }
  if (m_writable != nullptr) {
    m_writable->setEnabled(!busy);
  }
  if (m_guest != nullptr) {
    m_guest->setEnabled(!busy && m_guestsSupported);
  }
  if (m_create != nullptr) {
    m_create->setEnabled(!busy);
  }
  if (m_unshareButton != nullptr) {
    m_unshareButton->setEnabled(!busy);
  }
  if (m_status != nullptr) {
    m_status->setText(busy ? m_busyMessage : std::string{});
  }
  markLayoutDirty();
}

void SmbShareDialog::showError(const std::string& message) {
  if (m_error != nullptr) {
    m_error->setText(message);
  }
  markLayoutDirty();
}

void SmbShareDialog::submit() {
  if (m_busy || m_name == nullptr || m_comment == nullptr) {
    return;
  }
  const std::string name = trimmed(m_name->value());
  if (const auto problem = luciole::smbShareNameProblem(name); !problem.empty()) {
    showError(problem);
    return;
  }
  if (m_error != nullptr) {
    m_error->setText({});
  }
  const luciole::SmbShareRequest request{
      .name = name,
      .folder = m_folder,
      .comment = trimmed(m_comment->value()),
      .writable = m_writable != nullptr && m_writable->checked(),
      .guest = m_guest != nullptr && m_guestsSupported && m_guest->checked(),
  };
  m_busyMessage = m_existing ? i18n::tr("smb.share.status.updating") : i18n::tr("smb.share.status.creating");
  if (const auto error = m_submit(request); !error.empty()) {
    showError(error);
    return;
  }
  setBusy(true);
}

void SmbShareDialog::unshare() {
  if (m_busy || !m_unshare || m_error == nullptr) {
    return;
  }
  m_error->setText({});
  m_busyMessage = i18n::tr("smb.share.status.removing");
  if (const auto error = m_unshare(); !error.empty()) {
    showError(error);
    return;
  }
  setBusy(true);
}
