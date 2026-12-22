#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace luciole {
  // One Samba usershare as stored under /var/lib/samba/usershares (<name> file with key=value lines).
  struct SmbShare {
    std::string name;
    // Normalised absolute folder path (no trailing slash except "/").
    std::string path;
    std::string comment;
    bool writable = false;
    bool guest = false;
  };

  // Parses the contents of one usershare file. `name` is the share name (the file name).
  SmbShare parseSmbShareFile(std::string_view name, std::string_view contents);

  // Reads every valid usershare file in `directory` (ignores unreadable entries and entries without a path).
  std::vector<SmbShare> readSmbSharesFromDirectory(const std::string& directory);

  // Existing Samba usershares from /var/lib/samba/usershares. Cached briefly; invalidateSmbShares() forces
  // the next query to re-read after a share was added or removed.
  std::vector<SmbShare> smbShares();
  void invalidateSmbShares();

  // Existing share whose folder matches `folder` (the native path is normalised first).
  std::optional<SmbShare> smbShareForFolder(std::string_view folder);
  // True when `folder` is shared by a Samba usershare.
  bool smbFolderShared(std::string_view folder);
} // namespace luciole
