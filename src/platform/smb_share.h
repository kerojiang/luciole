#pragma once

#include <chrono>
#include <string>
#include <string_view>
#include <vector>

namespace luciole {
  // What the SMB share dialog submits: share name, native folder path, optional comment and the two
  // nemo-share options (writable ACL, guest access).
  struct SmbShareRequest {
    std::string name;
    std::string folder;
    std::string comment;
    bool writable = false;
    bool guest = false;
  };

  struct SmbShareResult {
    bool ok = false;
    // Localized reason when !ok.
    std::string error;
  };

  // True when Samba's usershare tooling is installed: both `net` and `smbd` are on PATH. Result is cached
  // for the lifetime of the process.
  bool smbShareInstalled();

  // Localized reason the share name is rejected, or empty when it is valid. Mirrors nemo-share: non-empty,
  // and none of / \ : * ? " < > |.
  std::string smbShareNameProblem(std::string_view name);

  // Arguments for `net usershare add <name> <path> <comment> <acl> <guest_ok>` (well-known SID ACL, as
  // the reference script uses: S-1-1-0:F for writable, S-1-1-0:R for read-only).
  std::vector<std::string> smbUsershareArgs(const SmbShareRequest& request);

  // Parses `testparm -s` output: true when "usershare allow guests = yes" is in effect.
  bool parseSmbGuestsAllowed(std::string_view testparmOutput);

  // Runs `testparm -s` (timeout, default 5 s) and parses it. False when testparm is missing, times out or
  // does not allow guests.
  bool probeSmbGuestsAllowed(std::chrono::milliseconds timeout = std::chrono::seconds(5));

  // Runs `net usershare add ...` and blocks until it exits or the timeout (default 10 s) expires.
  SmbShareResult addSmbUsershare(
      const SmbShareRequest& request, std::chrono::milliseconds timeout = std::chrono::seconds(10)
  );

  // Runs `net usershare delete <name>` and blocks until it exits or the timeout (default 10 s) expires.
  SmbShareResult removeSmbUsershare(
      std::string_view name, std::chrono::milliseconds timeout = std::chrono::seconds(10)
  );
} // namespace luciole
