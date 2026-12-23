#include "fs/network_probe.h"

#include "fs/background_job.h"
#include "fs/gio_interop.h"

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#if LUCIOLE_WITH_NETWORK_DISCOVERY
#include <curl/curl.h>
#endif
#include <deque>
#include <glib.h>
#include <ifaddrs.h>
#include <map>
#include <memory>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <set>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {
  using Clock = std::chrono::steady_clock;
  using namespace std::chrono_literals;

  constexpr std::size_t kMaxHosts = 1024;
  constexpr std::size_t kMaxServices = 512;
  constexpr std::size_t kMaxConnections = 256;
  constexpr std::size_t kMaxDavChecks = 256;
  constexpr std::size_t kMaxExports = 32;
  constexpr auto kConnectTimeout = 700ms;
  constexpr auto kBannerTimeout = 900ms;

  constexpr std::uint32_t kRpcVersion = 2;
  constexpr std::uint32_t kRpcCall = 0;
  constexpr std::uint32_t kRpcReplyMessage = 1;
  constexpr std::uint32_t kPortmapperProgram = 100000;
  constexpr std::uint32_t kPortmapperGetPort = 3;
  constexpr std::uint32_t kMountProgram = 100005;
  constexpr std::uint32_t kMountExport = 5;

  struct Fd {
    int fd = -1;
    Fd() = default;
    explicit Fd(int value) : fd(value) {}
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    Fd(Fd&& other) noexcept : fd(std::exchange(other.fd, -1)) {}
    Fd& operator=(Fd&& other) noexcept {
      if (this != &other) {
        reset();
        fd = std::exchange(other.fd, -1);
      }
      return *this;
    }
    ~Fd() { reset(); }
    void reset() {
      if (fd >= 0) {
        ::close(fd);
        fd = -1;
      }
    }
  };

  struct XdrWriter {
    std::vector<unsigned char> bytes;
    void u32(std::uint32_t value) {
      const std::uint32_t be = htonl(value);
      const auto* raw = reinterpret_cast<const unsigned char*>(&be);
      bytes.insert(bytes.end(), raw, raw + 4);
    }
    void raw(std::span<const unsigned char> data) { bytes.insert(bytes.end(), data.begin(), data.end()); }
  };

  struct XdrReader {
    std::span<const unsigned char> data;
    std::size_t pos = 0;
    bool u32(std::uint32_t& value) {
      if (data.size() - pos < 4) {
        return false;
      }
      std::uint32_t be = 0;
      std::memcpy(&be, data.data() + pos, 4);
      value = ntohl(be);
      pos += 4;
      return true;
    }
    bool boolean(bool& value) {
      std::uint32_t raw = 0;
      if (!u32(raw)) {
        return false;
      }
      value = raw != 0;
      return true;
    }
    bool skip(std::size_t length) {
      if (length > data.size() - pos) {
        return false;
      }
      const std::size_t padded = (length + 3) & ~std::size_t{3};
      if (padded > data.size() - pos) {
        return false;
      }
      pos += padded;
      return true;
    }
    bool opaque(std::string& value, std::size_t maxLength) {
      std::uint32_t length = 0;
      if (!u32(length) || length > maxLength || length > data.size() - pos) {
        return false;
      }
      value.assign(reinterpret_cast<const char*>(data.data() + pos), length);
      return skip(length);
    }
  };

  std::uint32_t nextXid() {
    static std::atomic<std::uint32_t> next{static_cast<std::uint32_t>(g_random_int()) | 1U};
    return next.fetch_add(1, std::memory_order_relaxed);
  }

  std::vector<unsigned char> rpcMessage(
      std::uint32_t xid, std::uint32_t program, std::uint32_t version, std::uint32_t procedure,
      std::span<const unsigned char> args
  ) {
    XdrWriter writer;
    writer.u32(xid);
    writer.u32(kRpcCall);
    writer.u32(kRpcVersion);
    writer.u32(program);
    writer.u32(version);
    writer.u32(procedure);
    writer.u32(0); // AUTH_NULL credential flavor
    writer.u32(0); // credential length
    writer.u32(0); // AUTH_NULL verifier flavor
    writer.u32(0); // verifier length
    writer.raw(args);
    return writer.bytes;
  }

  bool rpcReply(std::span<const unsigned char> message, std::uint32_t xid, XdrReader& result) {
    XdrReader reader{message};
    std::uint32_t value = 0;
    if (!reader.u32(value) || value != xid) {
      return false;
    }
    if (!reader.u32(value) || value != kRpcReplyMessage) {
      return false;
    }
    if (!reader.u32(value) || value != 0) { // MSG_ACCEPTED
      return false;
    }
    std::uint32_t flavor = 0;
    std::uint32_t length = 0;
    if (!reader.u32(flavor) || !reader.u32(length) || !reader.skip(length)) {
      return false;
    }
    if (!reader.u32(value) || value != 0) { // SUCCESS
      return false;
    }
    result = reader;
    return true;
  }

  // Wait up to 50 ms for events on fd while rechecking the token and deadline.
  // Returns poll revents, 0 when the deadline passed, -1 on error or cancellation.
  int waitFd(int fd, short events, Clock::time_point deadline, const luciole::CancelToken& token) {
    while (!token.cancelled()) {
      const auto now = Clock::now();
      if (now >= deadline) {
        return 0;
      }
      const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
      const int timeout = static_cast<int>(std::clamp<long long>(remaining, 1, 50));
      pollfd item{fd, events, 0};
      const int ready = poll(&item, 1, timeout);
      if (ready < 0) {
        if (errno == EINTR) {
          continue;
        }
        return -1;
      }
      if (ready == 0) {
        continue;
      }
      return item.revents;
    }
    return -1;
  }

  Fd connectTcp(const sockaddr_in& target, Clock::time_point deadline, const luciole::CancelToken& token) {
    Fd connection(socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    if (connection.fd < 0) {
      return {};
    }
    if (connect(connection.fd, reinterpret_cast<const sockaddr*>(&target), sizeof(target)) == 0) {
      return connection;
    }
    if (errno != EINPROGRESS) {
      return {};
    }
    const int revents = waitFd(connection.fd, POLLOUT, deadline, token);
    if (revents <= 0) {
      return {};
    }
    int error = 0;
    socklen_t length = sizeof(error);
    if (getsockopt(connection.fd, SOL_SOCKET, SO_ERROR, &error, &length) != 0 || error != 0) {
      return {};
    }
    return connection;
  }

  bool
  sendAll(int fd, std::span<const unsigned char> data, Clock::time_point deadline, const luciole::CancelToken& token) {
    std::size_t offset = 0;
    while (offset < data.size()) {
      const auto sent = ::send(fd, data.data() + offset, data.size() - offset, MSG_NOSIGNAL);
      if (sent > 0) {
        offset += static_cast<std::size_t>(sent);
        continue;
      }
      if (sent < 0 && errno == EINTR) {
        continue;
      }
      if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        if (waitFd(fd, POLLOUT, deadline, token) <= 0) {
          return false;
        }
        continue;
      }
      return false;
    }
    return true;
  }

  bool recvExact(int fd, std::span<unsigned char> data, Clock::time_point deadline, const luciole::CancelToken& token) {
    std::size_t offset = 0;
    while (offset < data.size()) {
      const auto received = ::recv(fd, data.data() + offset, data.size() - offset, 0);
      if (received > 0) {
        offset += static_cast<std::size_t>(received);
        continue;
      }
      if (received == 0) {
        return false;
      }
      if (errno == EINTR) {
        continue;
      }
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        if (waitFd(fd, POLLIN, deadline, token) <= 0) {
          return false;
        }
        continue;
      }
      return false;
    }
    return true;
  }

  bool ipv4Sockaddr(const std::string& host, std::uint16_t port, sockaddr_in& address) {
    address = sockaddr_in{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    return inet_pton(AF_INET, host.c_str(), &address.sin_addr) == 1;
  }

  std::optional<std::vector<unsigned char>> udpRpc(
      const sockaddr_in& target, std::span<const unsigned char> request, Clock::time_point deadline,
      const luciole::CancelToken& token
  ) {
    Fd connection(socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    if (connection.fd < 0) {
      return std::nullopt;
    }
    if (connect(connection.fd, reinterpret_cast<const sockaddr*>(&target), sizeof(target)) != 0) {
      return std::nullopt;
    }
    const auto sendOnce = [&] {
      const auto sent = ::send(connection.fd, request.data(), request.size(), MSG_NOSIGNAL);
      return sent == static_cast<ssize_t>(request.size());
    };
    if (!sendOnce()) {
      return std::nullopt;
    }
    auto resendAt = Clock::now() + 450ms;
    std::vector<unsigned char> buffer(65536);
    while (!token.cancelled()) {
      const auto now = Clock::now();
      if (now >= deadline) {
        break;
      }
      if (now >= resendAt) {
        if (!sendOnce()) {
          break;
        }
        resendAt = deadline;
      }
      const int revents = waitFd(connection.fd, POLLIN, std::min(deadline, resendAt), token);
      if (revents < 0) {
        break;
      }
      if (revents == 0) {
        continue;
      }
      if (revents & POLLERR) {
        break; // ICMP port unreachable: no RPC service.
      }
      if (!(revents & POLLIN)) {
        continue;
      }
      const auto received = ::recv(connection.fd, buffer.data(), buffer.size(), 0);
      if (received > 0) {
        buffer.resize(static_cast<std::size_t>(received));
        return buffer;
      }
      if (received < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
        break;
      }
    }
    return std::nullopt;
  }

  std::optional<std::vector<unsigned char>> tcpRpc(
      const sockaddr_in& target, std::span<const unsigned char> request, Clock::time_point deadline,
      const luciole::CancelToken& token
  ) {
    Fd connection = connectTcp(target, deadline, token);
    if (connection.fd < 0) {
      return std::nullopt;
    }
    XdrWriter record;
    record.u32(0x80000000U | static_cast<std::uint32_t>(request.size()));
    record.raw(request);
    if (!sendAll(connection.fd, record.bytes, deadline, token)) {
      return std::nullopt;
    }
    std::vector<unsigned char> reply;
    while (!token.cancelled()) {
      std::array<unsigned char, 4> header{};
      if (!recvExact(connection.fd, header, deadline, token)) {
        return std::nullopt;
      }
      std::uint32_t be = 0;
      std::memcpy(&be, header.data(), 4);
      const std::uint32_t mark = ntohl(be);
      const std::size_t length = mark & 0x7fffffffU;
      if (length > 65536 - reply.size()) {
        return std::nullopt;
      }
      const auto offset = reply.size();
      reply.resize(offset + length);
      if (length
          && !recvExact(connection.fd, std::span<unsigned char>(reply).subspan(offset, length), deadline, token)) {
        return std::nullopt;
      }
      if (mark & 0x80000000U) {
        return reply;
      }
    }
    return std::nullopt;
  }

  std::optional<std::uint16_t> rpcbGetPort(
      const std::string& host, std::uint32_t program, std::uint32_t version, int protocol, Clock::time_point deadline,
      const luciole::CancelToken& token
  ) {
    sockaddr_in server{};
    if (!ipv4Sockaddr(host, 111, server)) {
      return std::nullopt;
    }
    const auto xid = nextXid();
    XdrWriter args;
    args.u32(program);
    args.u32(version);
    args.u32(static_cast<std::uint32_t>(protocol));
    args.u32(0);
    const auto request = rpcMessage(xid, kPortmapperProgram, 2, kPortmapperGetPort, args.bytes);
    const auto reply = udpRpc(server, request, deadline, token);
    if (!reply) {
      return std::nullopt;
    }
    XdrReader reader{*reply};
    if (!rpcReply(*reply, xid, reader)) {
      return std::nullopt;
    }
    std::uint32_t port = 0;
    if (!reader.u32(port) || port == 0 || port > 65535) {
      return std::nullopt;
    }
    return static_cast<std::uint16_t>(port);
  }

  std::vector<std::string> mountExportsAt(
      const std::string& host, std::uint16_t port, std::uint32_t version, int protocol, Clock::time_point deadline,
      const luciole::CancelToken& token
  ) {
    sockaddr_in server{};
    if (!ipv4Sockaddr(host, port, server)) {
      return {};
    }
    const auto xid = nextXid();
    const auto request = rpcMessage(xid, kMountProgram, version, kMountExport, {});
    const auto reply =
        protocol == IPPROTO_TCP ? tcpRpc(server, request, deadline, token) : udpRpc(server, request, deadline, token);
    if (!reply) {
      return {};
    }
    return luciole::netprobe::parseMountExports(*reply, xid, version >= 3);
  }

  std::vector<std::string> nfsExportPaths(const std::string& host, const luciole::CancelToken& token) {
    const auto overall = Clock::now() + 2500ms;
    for (const std::uint32_t version : {3U, 1U}) {
      if (token.cancelled() || Clock::now() >= overall) {
        break;
      }
      for (const int protocol : {IPPROTO_TCP, IPPROTO_UDP}) {
        if (token.cancelled() || Clock::now() >= overall) {
          break;
        }
        const auto port =
            rpcbGetPort(host, kMountProgram, version, protocol, std::min(overall, Clock::now() + 700ms), token);
        if (!port) {
          continue;
        }
        auto paths = mountExportsAt(host, *port, version, protocol, std::min(overall, Clock::now() + 1200ms), token);
        if (!paths.empty()) {
          return paths;
        }
      }
    }
    return {};
  }

  struct DavCandidate {
    std::string host;
    std::uint16_t port;
  };
  struct DavCheck {
    DavCandidate candidate;
#if LUCIOLE_WITH_NETWORK_DISCOVERY
    CURL* easy = nullptr;
#endif
    std::string headers;
  };
#if LUCIOLE_WITH_NETWORK_DISCOVERY
  std::size_t davHeaders(char* bytes, std::size_t size, std::size_t count, void* data) noexcept {
    auto& check = *static_cast<DavCheck*>(data);
    if (size && count > 16384 / size) {
      return 0;
    }
    const auto length = size * count;
    if (length > 16384 - check.headers.size()) {
      return 0;
    }
    try {
      check.headers.append(bytes, length);
    } catch (...) {
      // Exceptions must not cross libcurl's C callback boundary.
      return 0;
    }
    return length;
  }
  std::size_t davDiscard(char*, std::size_t size, std::size_t count, void*) noexcept { return size * count; }

  void davProbe(
      const std::vector<DavCandidate>& candidates, const luciole::CancelToken& token, std::vector<DavCandidate>& found
  ) {
    // Process-wide state outlives detached workers; never tear it down from a view.
    static const auto initialized = curl_global_init(CURL_GLOBAL_DEFAULT);
    if (initialized != CURLE_OK) {
      return;
    }
    const std::unique_ptr<CURLM, decltype(&curl_multi_cleanup)> multi(curl_multi_init(), curl_multi_cleanup);
    if (!multi) {
      return;
    }
    std::vector<std::unique_ptr<DavCheck>> checks;
    std::map<CURL*, DavCheck*> lookup;
    for (const auto& candidate : candidates) {
      if (checks.size() >= kMaxDavChecks) {
        break;
      }
      CURL* easy = curl_easy_init();
      if (!easy) {
        continue;
      }
      auto check = std::make_unique<DavCheck>();
      check->candidate = candidate;
      const std::string url = (candidate.port == 443 ? "https://" : "http://") + candidate.host + "/";
      const auto set = [&]<typename T>(CURLoption option, T value) {
        return curl_easy_setopt(easy, option, value) == CURLE_OK;
      };
      // Only OPTIONS is sent: the reply's DAV header proves WebDAV support, even for a 401/403 answer.
      if (!set(CURLOPT_URL, url.c_str())
          || !set(CURLOPT_CUSTOMREQUEST, "OPTIONS")
          || !set(CURLOPT_PROTOCOLS_STR, "http,https")
          || !set(CURLOPT_PROXY, "")
          || !set(CURLOPT_NOPROXY, "*")
          || !set(CURLOPT_FOLLOWLOCATION, 0L)
          || !set(CURLOPT_NOSIGNAL, 1L)
          || !set(CURLOPT_TIMEOUT_MS, 2500L)
          || !set(CURLOPT_CONNECTTIMEOUT_MS, 1200L)
          || !set(CURLOPT_SSL_VERIFYPEER, 0L)
          || !set(CURLOPT_SSL_VERIFYHOST, 0L)
          || !set(CURLOPT_USERAGENT, "luciole-network-probe")
          || !set(CURLOPT_WRITEFUNCTION, &davDiscard)
          || !set(CURLOPT_WRITEDATA, nullptr)
          || !set(CURLOPT_HEADERFUNCTION, &davHeaders)
          || !set(CURLOPT_HEADERDATA, check.get())
          || curl_multi_add_handle(multi.get(), easy) != CURLM_OK) {
        curl_easy_cleanup(easy);
        continue;
      }
      check->easy = easy;
      lookup.emplace(easy, check.get());
      checks.push_back(std::move(check));
    }
    int running = 0;
    auto result = curl_multi_perform(multi.get(), &running);
    const auto deadline = Clock::now() + 3500ms;
    while (result == CURLM_OK && running > 0 && !token.cancelled() && Clock::now() < deadline) {
      if (curl_multi_poll(multi.get(), nullptr, 0, 100, nullptr) != CURLM_OK) {
        break;
      }
      result = curl_multi_perform(multi.get(), &running);
    }
    int remaining = 0;
    while (auto* message = curl_multi_info_read(multi.get(), &remaining)) {
      if (message->msg != CURLMSG_DONE || message->data.result != CURLE_OK) {
        continue;
      }
      const auto match = lookup.find(message->easy_handle);
      if (match != lookup.end() && luciole::netprobe::webDavResponse(match->second->headers)) {
        found.push_back(match->second->candidate);
      }
    }
    for (auto& check : checks) {
      (void)curl_multi_remove_handle(multi.get(), check->easy);
      curl_easy_cleanup(check->easy);
    }
  }
#else
  void davProbe(
      const std::vector<DavCandidate>& /*candidates*/, const luciole::CancelToken& /*token*/,
      std::vector<DavCandidate>& /*found*/
  ) {}
#endif

  bool bannerIdentifiesSsh(const std::string& banner) {
    std::size_t start = 0;
    while (start < banner.size()) {
      if (banner.compare(start, 4, "SSH-") == 0) {
        return true;
      }
      const auto newline = banner.find('\n', start);
      if (newline == std::string::npos) {
        return false;
      }
      start = newline + 1;
    }
    return false;
  }

  enum class ServiceKind { Smb, Ftp, Sftp, Nfs, DavHttp, DavHttps };
  struct Target {
    std::string host;
    std::uint16_t port;
    ServiceKind kind;
  };
  struct FoundService {
    std::string host;
    std::string scheme;
    std::string path;
  };
  struct Connection {
    Fd fd;
    std::size_t target = 0;
    bool banner = false;
    Clock::time_point deadline;
    std::string received;
  };

  enum class ConnectState { Failed, Pending, Connected };
  ConnectState beginConnect(const Target& target, Connection& connection) {
    sockaddr_in address{};
    if (!ipv4Sockaddr(target.host, target.port, address)) {
      return ConnectState::Failed;
    }
    connection.fd = Fd(socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    if (connection.fd.fd < 0) {
      return ConnectState::Failed;
    }
    if (connect(connection.fd.fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0) {
      return ConnectState::Connected;
    }
    if (errno == EINPROGRESS) {
      connection.deadline = Clock::now() + kConnectTimeout;
      return ConnectState::Pending;
    }
    return ConnectState::Failed;
  }

  void acceptConnected(
      Connection& connection, const Target& target, std::vector<FoundService>& found,
      std::vector<DavCandidate>& davCandidates, std::vector<std::string>& nfsHosts, bool& keep
  ) {
    switch (target.kind) {
    case ServiceKind::Smb:
      found.push_back({target.host, "smb", ""});
      keep = false;
      break;
    case ServiceKind::Ftp:
      found.push_back({target.host, "ftp", ""});
      keep = false;
      break;
    case ServiceKind::Sftp:
      connection.banner = true;
      connection.deadline = Clock::now() + kBannerTimeout;
      connection.received.clear();
      break;
    case ServiceKind::Nfs:
      nfsHosts.push_back(target.host);
      keep = false;
      break;
    case ServiceKind::DavHttp:
    case ServiceKind::DavHttps:
      davCandidates.push_back({target.host, target.port});
      keep = false;
      break;
    }
  }

  std::string reverseName(const std::string& host) {
    sockaddr_in address{};
    if (!ipv4Sockaddr(host, 0, address)) {
      return {};
    }
    std::array<char, NI_MAXHOST> text{};
    if (getnameinfo(
            reinterpret_cast<const sockaddr*>(&address), sizeof(address), text.data(), text.size(), nullptr, 0,
            NI_NAMEREQD
        )
        != 0) {
      return {};
    }
    std::string name(text.data());
    if (name.ends_with('.')) {
      name.pop_back();
    }
    return name == host ? std::string{} : name;
  }

  std::vector<std::string> localHosts() {
    std::vector<std::string> hosts;
    ifaddrs* raw = nullptr;
    if (getifaddrs(&raw) != 0) {
      return hosts;
    }
    const std::unique_ptr<ifaddrs, decltype(&freeifaddrs)> owned(raw, freeifaddrs);
    std::set<std::string> seen;
    for (auto* item = raw; item && hosts.size() < kMaxHosts; item = item->ifa_next) {
      if (!item->ifa_addr || !item->ifa_netmask || item->ifa_addr->sa_family != AF_INET) {
        continue;
      }
      if (!(item->ifa_flags & IFF_UP) || (item->ifa_flags & IFF_LOOPBACK)) {
        continue;
      }
      const auto address = ntohl(reinterpret_cast<const sockaddr_in*>(item->ifa_addr)->sin_addr.s_addr);
      const auto mask = ntohl(reinterpret_cast<const sockaddr_in*>(item->ifa_netmask)->sin_addr.s_addr);
      for (const auto& host : luciole::netprobe::scanHosts(address, mask)) {
        if (hosts.size() >= kMaxHosts) {
          break;
        }
        if (seen.insert(host).second) {
          hosts.push_back(host);
        }
      }
    }
    return hosts;
  }
} // namespace

std::vector<std::string> luciole::netprobe::scanHosts(std::uint32_t address, std::uint32_t netmask) {
  std::vector<std::string> result;
  if (netmask == 0 || netmask == 0xffffffffU) {
    return result;
  }
  const std::uint32_t network = address & netmask;
  const std::uint32_t broadcast = network | ~netmask;
  if (network == broadcast) {
    return result;
  }
  const std::uint32_t block = address & 0xffffff00U;
  std::uint32_t first = std::max(network, block | 1U);
  std::uint32_t last = std::min(broadcast, block | 0xfeU);
  if (first == network) {
    ++first;
  }
  if (last == broadcast) {
    --last;
  }
  if (first > last) {
    return result;
  }
  const auto skip = [address](std::uint32_t host) {
    if (host == address) {
      return true;
    }
    const auto top = host >> 24;
    if (top == 0 || top == 127 || top >= 224) {
      return true;
    }
    return (host >> 16) == 0xa9feU; // 169.254.0.0/16 link-local
  };
  for (auto host = first; result.size() < kMaxHosts; ++host) {
    if (!skip(host)) {
      in_addr in{.s_addr = htonl(host)};
      std::array<char, INET_ADDRSTRLEN> text{};
      if (inet_ntop(AF_INET, &in, text.data(), text.size())) {
        result.emplace_back(text.data());
      }
    }
    if (host == last) {
      break;
    }
  }
  return result;
}

bool luciole::netprobe::webDavResponse(std::string_view headers) {
  std::size_t start = 0;
  while (start < headers.size()) {
    const auto end = headers.find('\n', start);
    auto line = headers.substr(start, end == std::string_view::npos ? headers.size() - start : end - start);
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    if (line.size() >= 4 && g_ascii_strncasecmp(line.data(), "DAV:", 4) == 0) {
      auto value = line.substr(4);
      while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
        value.remove_prefix(1);
      }
      if (!value.empty()) {
        return true;
      }
    }
    if (end == std::string_view::npos) {
      break;
    }
    start = end + 1;
  }
  return false;
}

std::vector<std::string>
luciole::netprobe::parseMountExports(std::span<const unsigned char> reply, std::uint32_t xid, bool version3) {
  std::vector<std::string> paths;
  XdrReader reader{reply};
  if (!rpcReply(reply, xid, reader)) {
    return paths;
  }
  if (version3) {
    std::uint32_t status = 0;
    if (!reader.u32(status) || status != 0) {
      return paths;
    }
  }
  bool more = false;
  if (!reader.boolean(more)) {
    return paths;
  }
  while (more && paths.size() < kMaxExports) {
    std::string path;
    if (!reader.opaque(path, 1024)) {
      break;
    }
    bool hasGroup = false;
    if (!reader.boolean(hasGroup)) {
      break;
    }
    bool complete = true;
    while (hasGroup) {
      std::string group;
      if (!reader.opaque(group, 1024) || !reader.boolean(hasGroup)) {
        complete = false;
        break;
      }
    }
    if (!complete) {
      break;
    }
    if (path.starts_with('/') && g_utf8_validate(path.c_str(), -1, nullptr)) {
      paths.push_back(std::move(path));
    }
    if (!reader.boolean(more)) {
      break;
    }
  }
  return paths;
}

std::vector<luciole::ProbeService> luciole::netprobe::scan(const CancelToken& token) {
#if !LUCIOLE_WITH_NETWORK_DISCOVERY
  (void)token;
  return {};
#endif
  const auto hosts = localHosts();
  std::vector<Target> targets;
  for (const auto& host : hosts) {
    targets.push_back({host, 445, ServiceKind::Smb});
    targets.push_back({host, 21, ServiceKind::Ftp});
    targets.push_back({host, 22, ServiceKind::Sftp});
    targets.push_back({host, 2049, ServiceKind::Nfs});
    targets.push_back({host, 80, ServiceKind::DavHttp});
    targets.push_back({host, 443, ServiceKind::DavHttps});
  }
  std::vector<FoundService> found;
  std::vector<DavCandidate> davCandidates;
  std::vector<std::string> nfsHosts;
  std::deque<std::size_t> pending;
  for (std::size_t index = 0; index < targets.size(); ++index) {
    pending.push_back(index);
  }
  std::vector<Connection> connections;
  connections.reserve(kMaxConnections);
  while ((!pending.empty() || !connections.empty()) && !token.cancelled()) {
    while (!pending.empty() && connections.size() < kMaxConnections) {
      const auto index = pending.front();
      pending.pop_front();
      Connection connection;
      connection.target = index;
      switch (beginConnect(targets[index], connection)) {
      case ConnectState::Pending:
        connections.push_back(std::move(connection));
        break;
      case ConnectState::Connected: {
        bool keep = true;
        acceptConnected(connection, targets[index], found, davCandidates, nfsHosts, keep);
        if (keep) {
          connections.push_back(std::move(connection));
        }
        break;
      }
      case ConnectState::Failed:
        break;
      }
    }
    if (connections.empty()) {
      continue;
    }
    std::vector<pollfd> polls;
    polls.reserve(connections.size());
    for (const auto& connection : connections) {
      polls.push_back({connection.fd.fd, static_cast<short>(connection.banner ? POLLIN : POLLOUT), 0});
    }
    const int ready = poll(polls.data(), polls.size(), 50);
    const auto now = Clock::now();
    if (ready < 0 && errno != EINTR) {
      break;
    }
    std::vector<Connection> kept;
    kept.reserve(connections.size());
    for (std::size_t i = 0; i < connections.size(); ++i) {
      auto& connection = connections[i];
      const auto& target = targets[connection.target];
      bool keep = true;
      const short revents = ready > 0 ? polls[i].revents : 0;
      if (revents) {
        if (!connection.banner) {
          int error = 0;
          socklen_t length = sizeof(error);
          if ((revents & (POLLOUT | POLLERR | POLLHUP))
              && getsockopt(connection.fd.fd, SOL_SOCKET, SO_ERROR, &error, &length) == 0
              && error == 0) {
            acceptConnected(connection, target, found, davCandidates, nfsHosts, keep);
          } else {
            keep = false;
          }
        } else if (revents & (POLLIN | POLLHUP | POLLERR)) {
          char buffer[512];
          const auto received = recv(connection.fd.fd, buffer, sizeof(buffer), 0);
          if (received > 0) {
            connection.received.append(buffer, static_cast<std::size_t>(received));
            if (bannerIdentifiesSsh(connection.received)) {
              found.push_back({target.host, "sftp", ""});
              keep = false;
            } else if (connection.received.size() > 4096) {
              keep = false;
            }
          } else if (received == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
            keep = false;
          }
        }
      }
      if (keep && now >= connection.deadline) {
        if (connection.banner && bannerIdentifiesSsh(connection.received)) {
          found.push_back({target.host, "sftp", ""});
        }
        keep = false;
      }
      if (keep) {
        kept.push_back(std::move(connection));
      }
    }
    connections = std::move(kept);
  }
  if (token.cancelled()) {
    return {};
  }

  std::vector<DavCandidate> davFound;
  if (!davCandidates.empty()) {
    davProbe(davCandidates, token, davFound);
  }
  for (const auto& candidate : davFound) {
    found.push_back({candidate.host, candidate.port == 443 ? "davs" : "dav", ""});
  }

  std::ranges::sort(nfsHosts);
  nfsHosts.erase(std::ranges::unique(nfsHosts).begin(), nfsHosts.end());
  for (const auto& host : nfsHosts) {
    if (token.cancelled()) {
      return {};
    }
    for (auto& path : nfsExportPaths(host, token)) {
      found.push_back({host, "nfs", std::move(path)});
    }
  }
  if (token.cancelled()) {
    return {};
  }

  std::set<std::string> unique;
  std::vector<FoundService> deduplicated;
  for (auto& service : found) {
    if (deduplicated.size() >= kMaxServices) {
      break;
    }
    const std::string key = service.scheme + '\n' + service.host + '\n' + service.path;
    if (unique.insert(key).second) {
      deduplicated.push_back(std::move(service));
    }
  }

  std::map<std::string, std::string> names;
  for (const auto& service : deduplicated) {
    if (names.contains(service.host) || token.cancelled()) {
      continue;
    }
    names.emplace(service.host, reverseName(service.host));
  }
  if (token.cancelled()) {
    return {};
  }

  std::vector<ProbeService> result;
  result.reserve(deduplicated.size());
  for (auto& service : deduplicated) {
    std::string uri;
    if (service.scheme == "nfs") {
      const GString escaped(g_uri_escape_string(service.path.c_str(), "/", TRUE));
      if (!escaped) {
        continue;
      }
      uri = "nfs://" + service.host + escaped.get();
    } else {
      uri = service.scheme + "://" + service.host + "/";
    }
    try {
      result.push_back(
          ProbeService{
              .host = service.host,
              .name = names[service.host],
              .scheme = service.scheme,
              .path = service.path,
              .location = Location::fromUri(uri),
          }
      );
    } catch (...) {
      // Skip a malformed candidate rather than failing the whole scan.
    }
  }
  return result;
}

struct luciole::NetworkProbe::State : std::enable_shared_from_this<State> {
  NetworkProbeSnapshot snapshot;
  std::map<std::size_t, std::function<void()>> observers;
  std::size_t nextObserver = 1;
  CancelToken token;
  bool active = true;

  void publish() {
    const auto callbacks = observers;
    for (const auto& [id, callback] : callbacks) {
      if (observers.contains(id)) {
        callback();
      }
    }
  }
  void stop() {
    active = false;
    observers.clear();
    token.cancel();
  }
  void refresh() {
    if (!active) {
      return;
    }
    token.cancel();
    token = CancelToken{};
    const auto generation = token;
    snapshot.searching = true;
    snapshot.error.reset();
    publish();
    runJob<std::vector<ProbeService>>(
        generation, [generation] { return netprobe::scan(generation); },
        [weak = weak_from_this(), generation](JobResult<std::vector<ProbeService>> result) {
          const auto state = weak.lock();
          if (!state || !state->active || generation.cancelled()) {
            return;
          }
          state->snapshot.searching = false;
          state->snapshot.services.clear();
          if (result) {
            for (auto& service : *result) {
              if (state->snapshot.services.size() >= kMaxServices) {
                break;
              }
              state->snapshot.services.push_back(std::move(service));
            }
          } else {
            state->snapshot.error = result.error();
          }
          state->publish();
        }
    );
  }
};

luciole::NetworkProbe::NetworkProbe() : m_state(std::make_shared<State>()) {}
luciole::NetworkProbe::~NetworkProbe() { m_state->stop(); }
void luciole::NetworkProbe::refresh() {
  const auto state = m_state;
  state->refresh();
}
std::size_t luciole::NetworkProbe::subscribe(std::function<void()> callback) {
  const auto id = m_state->nextObserver++;
  m_state->observers.emplace(id, std::move(callback));
  return id;
}
void luciole::NetworkProbe::unsubscribe(std::size_t id) { m_state->observers.erase(id); }
const luciole::NetworkProbeSnapshot& luciole::NetworkProbe::snapshot() const { return m_state->snapshot; }
