#include "fs/entry_access.h"

#include "fs/transfer_types.h"

#include <fcntl.h>
#include <string>
#include <unistd.h>

namespace {
  // GVfs reports an SMB share as the root of its mount, so g_file_get_parent() of the share is null; an item is
  // inside a deleteable share (rather than the share root itself) when its URI path has a component below the share.
  bool smbItemInsideShare(const luciole::Location& location) {
    const auto& uri = location.uri();
    const auto authority = uri.find("://");
    if (authority == std::string::npos) {
      return false;
    }
    const auto share = uri.find('/', authority + 3);
    if (share == std::string::npos) {
      return false;
    }
    const auto item = uri.find('/', share + 1);
    return item != std::string::npos && item + 1 < uri.size();
  }
} // namespace

luciole::FileAccess luciole::entryAccess(const DirectoryEntry& entry) {
  auto access = entry.access;
  if (!entry.accessDeferred) {
    return access;
  }
  const auto path = entry.location().nativePath();
  if (!path) {
    return access;
  }
  access.read = ::faccessat(AT_FDCWD, path->c_str(), R_OK, 0) == 0;
  access.write = ::faccessat(AT_FDCWD, path->c_str(), W_OK, 0) == 0;
  access.execute = ::faccessat(AT_FDCWD, path->c_str(), X_OK, 0) == 0;
  return access;
}

bool luciole::trashAvailable(const DirectoryEntry& entry) {
  const auto location = entry.location();
  return location.isNative() && location.parent() && entry.access.trash != false;
}

bool luciole::permanentDeletionSupported(const Location& location) {
  const auto parent = location.parent();
  if (!parent || location.isTrash() || location.isRecent() || location.isNetworkDiscovery()) {
    return false;
  }
  if (location.isNative() || location.isAdmin()) {
    return true;
  }
  if (transferDeviceSource(location)) {
    return !parent->isDeviceRoot();
  }
  // A server's SMB share is a mounted namespace, not a removable directory on the server.
  return transferLocationSupported(location) && (!location.uri().starts_with("smb:") || smbItemInsideShare(location));
}

bool luciole::permanentDeletionEligible(const DirectoryEntry& entry) {
  const auto location = entry.location();
  if (!permanentDeletionSupported(location) || entry.access.remove == false) {
    return false;
  }
  if (location.isNative() || location.isAdmin()) {
    return true;
  }
  // MTP exposes object IDs. Other direct providers may only expose a revision at the captured path.
  const bool revision = entry.etag().has_value()
      || entry.contentRevision.has_value()
      || (entry.modifiedSeconds && (entry.type == FileType::Directory || entry.size));
  return (entry.identity().has_value() || (!location.uri().starts_with("mtp:") && revision))
      && (entry.type == FileType::Regular || entry.type == FileType::Directory || entry.symlink);
}
