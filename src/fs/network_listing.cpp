#include "fs/network_listing.h"

#include "fs/background_job.h"
#include "fs/directory_session.h"
#include "fs/gio_ptr.h"
#include "fs/network_probe.h"
#include "fs/ws_discovery.h"
#include "i18n/i18n.h"

#include <map>
#include <memory>
#include <set>
#include <string_view>
#include <utility>

namespace {
  // DNS-SD entries that name file servers Luciole can open, rather than unrelated services such as printers.
  bool discoverableTarget(const luciole::Location& target) {
    const auto& uri = target.uri();
    const luciole::GString scheme(g_uri_parse_scheme(uri.c_str()));
    if (!scheme) {
      return false;
    }
    const std::string_view value(scheme.get());
    if (value == "smb" || value == "dav+sd" || value == "davs+sd") {
      return true;
    }
    if (value == "nfs") {
      // GVfs mounts NFS at one export; a service entry without a share path only names the server root.
      const std::unique_ptr<GUri, decltype(&g_uri_unref)> parsed(
          g_uri_parse(uri.c_str(), G_URI_FLAGS_ENCODED, nullptr), g_uri_unref
      );
      const char* path = parsed ? g_uri_get_path(parsed.get()) : nullptr;
      return path && *path && std::string_view(path) != "/";
    }
    return value == "sftp"
        || value == "ssh"
        || value == "ftp"
        || value == "ftps"
        || value == "ftpis"
        || value == "cftp"
        || value == "dav"
        || value == "davs";
  }

  std::string probeFamily(std::string_view scheme) {
    if (scheme == "smb") {
      return "smb";
    }
    if (scheme == "ftp" || scheme == "ftps" || scheme == "ftpis" || scheme == "cftp") {
      return "ftp";
    }
    if (scheme == "sftp" || scheme == "ssh") {
      return "sftp";
    }
    if (scheme == "dav" || scheme == "dav+sd") {
      return "dav";
    }
    if (scheme == "davs" || scheme == "davs+sd") {
      return "davs";
    }
    return scheme == "nfs" ? "nfs" : std::string{};
  }

  std::string normalizedPath(std::string_view path) {
    while (path.size() > 1 && path.ends_with('/')) {
      path.remove_suffix(1);
    }
    return std::string(path);
  }

  std::string lowerAscii(std::string value) {
    for (auto& character : value) {
      character = static_cast<char>(g_ascii_tolower(character));
    }
    return value;
  }

  // Key matching a service against one already listed: protocol family, host (IP or DNS name) and,
  // for NFS, the export path.
  std::string coverageKey(std::string_view family, const std::string& host, std::string_view path) {
    if (family.empty() || host.empty()) {
      return {};
    }
    std::string key(family);
    key += '|';
    key += host;
    if (family == "nfs") {
      key += '|';
      key += normalizedPath(path);
    }
    return key;
  }

  std::string listedCoverageKey(const luciole::Location& location) {
    const auto& uri = location.uri();
    const luciole::GString scheme(g_uri_parse_scheme(uri.c_str()));
    if (!scheme) {
      return {};
    }
    const auto family = probeFamily(scheme.get());
    if (family.empty()) {
      return {};
    }
    const std::unique_ptr<GUri, decltype(&g_uri_unref)> parsed(
        g_uri_parse(uri.c_str(), G_URI_FLAGS_ENCODED, nullptr), g_uri_unref
    );
    const char* host = parsed ? g_uri_get_host(parsed.get()) : nullptr;
    if (!host || !*host) {
      return {};
    }
    const char* path = parsed ? g_uri_get_path(parsed.get()) : nullptr;
    const luciole::GString decoded(g_uri_unescape_string(path ? path : "", "/"));
    return coverageKey(family, lowerAscii(host), decoded ? decoded.get() : "");
  }

  std::string probeDisplayName(const luciole::ProbeService& service) {
    std::string protocol;
    if (service.scheme == "smb") {
      protocol = "SMB";
    } else if (service.scheme == "ftp") {
      protocol = "FTP";
    } else if (service.scheme == "sftp") {
      protocol = "SFTP";
    } else if (service.scheme == "dav") {
      protocol = "WebDAV";
    } else if (service.scheme == "davs") {
      protocol = "WebDAV (HTTPS)";
    } else if (service.scheme == "nfs") {
      protocol = "NFS " + service.path;
    } else {
      protocol = service.scheme;
    }
    return i18n::tr("location.discovery.probe-name", "host", service.host, "service", protocol);
  }

  std::shared_ptr<luciole::WsDiscovery> discovery() {
    // Only open Network listings retain this client. The last listing releases sockets/workers.
    static std::weak_ptr<luciole::WsDiscovery> live;
    auto result = live.lock();
    if (!result) {
      result = std::make_shared<luciole::WsDiscovery>();
      live = result;
      result->refresh();
    }
    return result;
  }

  std::shared_ptr<luciole::NetworkProbe> probing() {
    // As with WS-Discovery, the last open Network listing releases the probe and its worker.
    static std::weak_ptr<luciole::NetworkProbe> live;
    auto result = live.lock();
    if (!result) {
      result = std::make_shared<luciole::NetworkProbe>();
      live = result;
      result->refresh();
    }
    return result;
  }
} // namespace

struct luciole::NetworkListing::State : std::enable_shared_from_this<State> {
  NetworkSnapshot snapshot;
  DirectorySession dns{512};
  std::shared_ptr<WsDiscovery> ws;
  std::shared_ptr<NetworkProbe> probe;
  std::size_t subscription = 0, probeSubscription = 0;
  std::function<void()> changed;
  bool active = true, started = false;
  SharedFileIcon serverIcon = std::make_shared<const FileIconSource>(
      FileIconSource{.names = {"network-server", "folder-remote", "folder"}, .filePath = {}, .desktopFile = {}}
  );

  void stop() {
    active = false;
    changed = {};
    dns.setChangedCallback({});
    dns.cancel();
    if (ws) {
      ws->unsubscribe(subscription);
      ws.reset();
    }
    if (probe) {
      probe->unsubscribe(probeSubscription);
      probe.reset();
    }
  }
  void publish() {
    if (!active || !ws || !probe) {
      return;
    }
    snapshot.entries.clear();
    const auto& native = ws->snapshot();
    const auto& local = dns.snapshot();
    const auto& probeSnapshot = probe->snapshot();
    snapshot.loading = native.searching
        || (local.status == DirectoryStatus::Loading && local.entries.empty())
        || probeSnapshot.searching;
    snapshot.warning = native.error;
    if (!snapshot.warning && local.error) {
      snapshot.warning = FileError{
          FileErrorKind::Unavailable, i18n::tr("location.discovery.dns-sd-unavailable", "error", local.error->message)
      };
    }
    if (!snapshot.warning && probeSnapshot.error) {
      snapshot.warning = probeSnapshot.error;
    }
    std::set<std::string> destinations;
    std::set<std::string> covered;
    for (const auto& server : native.servers) {
      const auto& location = server.location;
      if (!destinations.insert(location.uri()).second) {
        continue;
      }
      covered.insert(listedCoverageKey(location));
      DirectoryEntry entry{
          .place = location,
          .name = "wsd:" + server.endpoint,
          .type = FileType::Directory,
          .size = {},
          .modifiedSeconds = {},
          .access = {.read = true, .write = false, .execute = true, .rename = false, .trash = false, .remove = false},
          .icon = serverIcon,
          .contentType = "inode/directory"
      };
      entry.setDisplayName(server.name);
      snapshot.entries.push_back(std::move(entry));
    }
    for (const auto& entry : local.entries) {
      const auto* target = entry.shortcutTarget();
      // This root lists file servers found on the network, not unrelated DNS-SD services such as printers.
      if (!target
          || entry.type != FileType::Shortcut
          || !discoverableTarget(*target)
          || !destinations.insert(target->uri()).second
          || snapshot.entries.size() >= 1024) {
        continue;
      }
      covered.insert(listedCoverageKey(*target));
      auto copy = entry;
      const auto& display = entry.displayName();
      copy.place = entry.location();
      copy.name = "dnssd:" + entry.name;
      copy.setDisplayName(display);
      snapshot.entries.push_back(std::move(copy));
    }
    for (const auto& service : probeSnapshot.services) {
      if (snapshot.entries.size() >= 1024) {
        break;
      }
      const auto& location = service.location;
      if (destinations.contains(location.uri())) {
        continue;
      }
      const auto family = probeFamily(service.scheme);
      const auto key = coverageKey(family, lowerAscii(service.host), service.path);
      const auto namedKey = coverageKey(family, lowerAscii(service.name), service.path);
      if ((!key.empty() && covered.contains(key)) || (!namedKey.empty() && covered.contains(namedKey))) {
        continue;
      }
      destinations.insert(location.uri());
      covered.insert(key);
      DirectoryEntry entry{
          .place = location,
          .name = "probe:" + service.scheme + ':' + service.host + service.path,
          .type = FileType::Directory,
          .size = {},
          .modifiedSeconds = {},
          .access = {.read = true, .write = false, .execute = true, .rename = false, .trash = false, .remove = false},
          .icon = serverIcon,
          .contentType = "inode/directory"
      };
      entry.setDisplayName(probeDisplayName(service));
      snapshot.entries.push_back(std::move(entry));
    }
    const auto callback = changed;
    if (callback) {
      callback();
    }
  }
  void start() {
    if (std::exchange(started, true)) {
      return;
    }
    ws = discovery();
    subscription = ws->subscribe([weak = weak_from_this()] {
      if (const auto state = weak.lock()) {
        state->publish();
      }
    });
    probe = probing();
    probeSubscription = probe->subscribe([weak = weak_from_this()] {
      if (const auto state = weak.lock()) {
        state->publish();
      }
    });
    dns.setChangedCallback([weak = weak_from_this()] {
      if (const auto state = weak.lock()) {
        state->publish();
      }
    });
    runJob<Location>(
        [] { return Location::fromUri("dns-sd://local/"); },
        [weak = weak_from_this()](JobResult<Location> location) {
          if (const auto state = weak.lock(); state && state->active && location) {
            state->dns.open(*location);
          }
        }
    );
    publish();
  }
  void refresh() {
    if (!started) {
      start();
      return;
    }
    ws->refresh();
    dns.refresh();
    if (probe) {
      probe->refresh();
    }
  }
};

luciole::NetworkListing::NetworkListing() : m_state(std::make_shared<State>()) {}
luciole::NetworkListing::~NetworkListing() { m_state->stop(); }
void luciole::NetworkListing::start() {
  const auto state = m_state;
  state->start();
}
void luciole::NetworkListing::refresh() {
  const auto state = m_state;
  state->refresh();
}
void luciole::NetworkListing::setChangedCallback(std::function<void()> callback) {
  m_state->changed = std::move(callback);
}
const luciole::NetworkSnapshot& luciole::NetworkListing::snapshot() const { return m_state->snapshot; }
