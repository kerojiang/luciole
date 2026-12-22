#pragma once

#include "fs/cancel_token.h"
#include "fs/file_error.h"
#include "fs/location.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace luciole {
  struct ProbeService {
    std::string host;
    // Reverse-resolved hostname when available, used only to avoid listing a service already
    // discovered under that name by DNS-SD.
    std::string name;
    // "smb", "ftp", "sftp", "dav", "davs" or "nfs".
    std::string scheme;
    // NFS export path; empty for other protocols.
    std::string path;
    Location location;
  };
  struct NetworkProbeSnapshot {
    std::vector<ProbeService> services;
    bool searching = false;
    std::optional<FileError> error;
  };
  namespace netprobe {
    // Host addresses (dotted IPv4) to probe for one IPv4 interface. address and netmask are in
    // host byte order. Scanning is capped to the /24 block containing address and excludes
    // address itself, network/broadcast addresses, loopback, link-local and multicast ranges.
    std::vector<std::string> scanHosts(std::uint32_t address, std::uint32_t netmask);
    // True when HTTP response headers advertise WebDAV with a DAV: header.
    bool webDavResponse(std::string_view headers);
    // Parse a MOUNT EXPORT reply (program 100005, procedure 5) into export paths. version3 selects
    // the v3 status prefix. Exposed for tests.
    std::vector<std::string>
    parseMountExports(std::span<const unsigned char> reply, std::uint32_t xid, bool version3);
    // Probe the local IPv4 network for standard file-server ports. Runs on a worker thread and
    // stops early when token is cancelled.
    std::vector<ProbeService> scan(const CancelToken& token);
  } // namespace netprobe
  // Main-context observer API; sockets and metadata are cancellable worker jobs. No subprocesses.
  class NetworkProbe {
  public:
    NetworkProbe();
    ~NetworkProbe();
    NetworkProbe(const NetworkProbe&) = delete;
    NetworkProbe& operator=(const NetworkProbe&) = delete;
    void refresh();
    std::size_t subscribe(std::function<void()> callback);
    void unsubscribe(std::size_t id);
    const NetworkProbeSnapshot& snapshot() const;

  private:
    struct State;
    std::shared_ptr<State> m_state;
  };
} // namespace luciole
