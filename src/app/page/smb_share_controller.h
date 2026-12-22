#pragma once

#include "platform/smb_share.h"

#include <cstdint>
#include <memory>
#include <string>

class PageContext;
class SmbShareDialog;

// Drives the "Share This Folder" SMB dialog for one browser page: opens the form, probes whether guest
// shares are allowed (testparm -s) and runs `net usershare add` off the UI thread.
class SmbShareController {
public:
  explicit SmbShareController(PageContext& page);
  ~SmbShareController();

  // True while Samba's usershare tooling is installed; drives the folder context menu entry.
  bool available() const;
  // Opens the share dialog for a native folder.
  void open(const std::string& folder);

private:
  std::string submit(const luciole::SmbShareRequest& request);
  std::string remove(const std::string& name);

  PageContext& m_page;
  std::shared_ptr<int> m_lifetime = std::make_shared<int>(0);
  SmbShareDialog* m_dialog = nullptr;
  std::uint64_t m_generation = 0;
};
