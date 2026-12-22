#pragma once

#include "fs/smb_shares.h"
#include "platform/smb_share.h"
#include "ui/controls/flex.h"

#include <functional>
#include <optional>
#include <string>

class Input;
class InputArea;
class Label;
class Checkbox;
class Button;

// Native SMB share form mirroring nemo-share's dialog (and the reference script's GTK version):
// folder path, share name, comment, writable and guest check boxes, Cancel / Create Share.
// When the folder is already shared, the form is prefilled with the existing share and offers
// Update Share / Stop Sharing instead of creating a duplicate.
class SmbShareDialog final : public Flex {
public:
  // submit/unshare return an error message to show when the request was rejected before starting; an empty
  // string means the request is running and the caller drives setBusy()/showError().
  SmbShareDialog(
      std::string folder, std::optional<luciole::SmbShare> existing,
      std::function<std::string(const luciole::SmbShareRequest&)> submit, std::function<std::string()> unshare,
      std::function<void()> cancel
  );
  InputArea* focusArea() const;
  void setGuestsSupported(bool supported);
  void setBusy(bool busy);
  void showError(const std::string& message);

private:
  void submit();
  void unshare();
  std::string m_folder;
  Input* m_name = nullptr;
  Input* m_comment = nullptr;
  Checkbox* m_writable = nullptr;
  Checkbox* m_guest = nullptr;
  Label* m_guestHint = nullptr;
  Label* m_existingHint = nullptr;
  Label* m_error = nullptr;
  Label* m_status = nullptr;
  Button* m_create = nullptr;
  Button* m_unshareButton = nullptr;
  bool m_guestsSupported = false;
  bool m_busy = false;
  bool m_existing = false;
  // Status text shown while a create/update/remove request is in flight.
  std::string m_busyMessage;
  std::function<std::string(const luciole::SmbShareRequest&)> m_submit;
  std::function<std::string()> m_unshare;
};
