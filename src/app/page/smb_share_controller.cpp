#include "app/page/smb_share_controller.h"

#include "app/page/active_popup.h"
#include "app/page/page_context.h"
#include "browser/browser_controller.h"
#include "core/log.h"
#include "fs/smb_shares.h"
#include "i18n/i18n.h"
#include "render/scene/input_dispatcher.h"
#include "ui/dialogs/smb_share_dialog.h"
#include "wayland/popup_surface.h"

#include <filesystem>
#include <functional>
#include <thread>
#include <utility>

#include <glib.h>

namespace {
  constexpr Logger kLog("smb-share");

  gboolean runPosted(gpointer data) {
    auto* task = static_cast<std::function<void()>*>(data);
    (*task)();
    return G_SOURCE_REMOVE;
  }

  void postToMain(std::function<void()> task) {
    auto* heap = new std::function<void()>(std::move(task));
    g_main_context_invoke_full(
        g_main_context_default(), G_PRIORITY_DEFAULT, &runPosted, heap,
        [](gpointer data) { delete static_cast<std::function<void()>*>(data); }
    );
  }
} // namespace

SmbShareController::SmbShareController(PageContext& page) : m_page(page) {}

SmbShareController::~SmbShareController() {
  m_lifetime.reset();
  ++m_generation;
}

bool SmbShareController::available() const { return luciole::smbShareInstalled(); }

void SmbShareController::open(const std::string& folder) {
  std::error_code ec;
  if (!std::filesystem::is_directory(folder, ec)) {
    m_page.actionError(i18n::tr("smb.share.error.folder-missing"));
    return;
  }
  ++m_generation;
  m_dialog = nullptr;

  auto existing = luciole::smbShareForFolder(folder);
  kLog.info("open folder={} existing={}", folder, existing ? existing->name : std::string("-"));
  const std::string existingName = existing ? existing->name : std::string{};
  auto root = std::make_unique<SmbShareDialog>(
      folder, existing, [this](const luciole::SmbShareRequest& request) { return submit(request); },
      [this, existingName] { return remove(existingName); }, [this] { m_page.dismissPopup(); }
  );
  auto* dialog = root.get();
  m_page.showDialog(std::move(root), DialogWidth::Medium, PopupDismiss::Explicit);
  if (!m_page.popupSurface()) {
    kLog.warn("open aborted: no popup surface");
    return;
  }
  m_dialog = dialog;
  m_page.activePopup().bind(ActivePopup::Kind::SmbShare, [this] {
    kLog.info("dialog closed");
    ++m_generation;
    m_dialog = nullptr;
    m_page.focusFileList();
  });
  if (auto* focus = dialog->focusArea(); focus != nullptr) {
    m_page.popupDispatcher().setFocus(focus);
  }
  if (m_page.popupSurface()) {
    m_page.popupSurface()->requestLayout();
  }

  // `testparm -s` decides whether the guest option can be enabled; run it off the UI thread.
  const std::uint64_t serial = m_generation;
  const std::weak_ptr<int> lifetime = m_lifetime;
  std::thread([this, serial, lifetime] {
    const bool supported = luciole::probeSmbGuestsAllowed();
    postToMain([this, serial, lifetime, supported] {
      kLog.info(
          "guest probe callback supported={} expired={} serial={}/{} dialog={}", supported, lifetime.expired(), serial,
          m_generation, m_dialog != nullptr
      );
      if (lifetime.expired() || serial != m_generation || m_dialog == nullptr) {
        return;
      }
      m_dialog->setGuestsSupported(supported);
      if (m_page.popupSurface()) {
        m_page.popupSurface()->requestLayout();
      }
    });
  }).detach();
}

std::string SmbShareController::submit(const luciole::SmbShareRequest& request) {
  if (m_dialog == nullptr) {
    kLog.warn("submit rejected: dialog is null");
    return i18n::tr("smb.share.error.not-ready");
  }
  std::error_code ec;
  if (!std::filesystem::is_directory(request.folder, ec)) {
    return i18n::tr("smb.share.error.folder-missing");
  }
  const std::uint64_t serial = m_generation;
  const std::weak_ptr<int> lifetime = m_lifetime;
  kLog.info(
      "submit start name={} folder={} writable={} guest={} serial={}", request.name, request.folder, request.writable,
      request.guest, serial
  );
  std::thread([this, serial, lifetime, request] {
    const auto result = luciole::addSmbUsershare(request);
    postToMain([this, serial, lifetime, request, result] {
      kLog.info(
          "submit callback ok={} error={} expired={} serial={}/{} dialog={}", result.ok, result.error, lifetime.expired(),
          serial, m_generation, m_dialog != nullptr
      );
      if (lifetime.expired() || serial != m_generation || m_dialog == nullptr) {
        return;
      }
      if (!result.ok) {
        m_dialog->setBusy(false);
        m_dialog->showError(result.error);
        if (auto* surface = m_page.popupSurface()) {
          surface->requestLayout();
        }
        return;
      }
      luciole::invalidateSmbShares();
      m_page.dismissPopup();
      m_page.setActionMessage(i18n::tr("smb.share.success", "name", request.name, "path", request.folder));
      // A full refresh re-reads entries so the folder takes its shared (or normal) icon.
      m_page.browser().refresh();
    });
  }).detach();
  if (auto* surface = m_page.popupSurface()) {
    surface->requestLayout();
  }
  return {};
}

std::string SmbShareController::remove(const std::string& name) {
  if (m_dialog == nullptr) {
    kLog.warn("remove rejected: dialog is null");
    return i18n::tr("smb.share.error.not-ready");
  }
  const std::uint64_t serial = m_generation;
  const std::weak_ptr<int> lifetime = m_lifetime;
  kLog.info("remove start name={} serial={}", name, serial);
  std::thread([this, serial, lifetime, name] {
    const auto result = luciole::removeSmbUsershare(name);
    postToMain([this, serial, lifetime, name, result] {
      kLog.info(
          "remove callback ok={} error={} expired={} serial={}/{} dialog={}", result.ok, result.error, lifetime.expired(),
          serial, m_generation, m_dialog != nullptr
      );
      if (lifetime.expired() || serial != m_generation || m_dialog == nullptr) {
        return;
      }
      if (!result.ok) {
        m_dialog->setBusy(false);
        m_dialog->showError(result.error);
        if (auto* surface = m_page.popupSurface()) {
          surface->requestLayout();
        }
        return;
      }
      luciole::invalidateSmbShares();
      m_page.dismissPopup();
      m_page.setActionMessage(i18n::tr("smb.share.unshared-success", "name", name));
      // A full refresh re-reads entries so the folder takes its shared (or normal) icon.
      m_page.browser().refresh();
    });
  }).detach();
  if (auto* surface = m_page.popupSurface()) {
    surface->requestLayout();
  }
  return {};
}
