#include "fs/network_probe.h"
#include "test_check.h"

#include <algorithm>
#include <cstdint>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace {
  using luciole::netprobe::parseMountExports;
  using luciole::netprobe::scanHosts;
  using luciole::netprobe::webDavResponse;

  bool contains(const std::vector<std::string>& values, std::string_view needle) {
    return std::ranges::find(values, needle) != values.end();
  }

  void putU32(std::vector<unsigned char>& out, std::uint32_t value) {
    out.push_back(static_cast<unsigned char>(value >> 24));
    out.push_back(static_cast<unsigned char>(value >> 16));
    out.push_back(static_cast<unsigned char>(value >> 8));
    out.push_back(static_cast<unsigned char>(value));
  }

  void putString(std::vector<unsigned char>& out, std::string_view text) {
    putU32(out, static_cast<std::uint32_t>(text.size()));
    out.insert(out.end(), text.begin(), text.end());
    while (out.size() % 4 != 0) {
      out.push_back(0);
    }
  }

  std::vector<unsigned char> rpcSuccess(std::uint32_t xid) {
    std::vector<unsigned char> out;
    putU32(out, xid);
    putU32(out, 1); // REPLY
    putU32(out, 0); // MSG_ACCEPTED
    putU32(out, 0); // verifier flavor
    putU32(out, 0); // verifier length
    putU32(out, 0); // SUCCESS
    return out;
  }

  void testScanHosts() {
    // A /24 interface scans .1-.254 and skips its own address and network/broadcast addresses.
    const auto classC = scanHosts(0xc0a8026fu, 0xffffff00u); // 192.168.2.111/24
    TEST_CHECK(classC.size() == 253);
    TEST_CHECK(contains(classC, "192.168.2.1"));
    TEST_CHECK(contains(classC, "192.168.2.254"));
    TEST_CHECK(!contains(classC, "192.168.2.111"));
    TEST_CHECK(!contains(classC, "192.168.2.0"));
    TEST_CHECK(!contains(classC, "192.168.2.255"));

    // A /25 interface only scans its own half.
    const auto classHalf = scanHosts(0xc0a8020au, 0xffffff80u); // 192.168.2.10/25
    TEST_CHECK(classHalf.size() == 125);
    TEST_CHECK(contains(classHalf, "192.168.2.1"));
    TEST_CHECK(contains(classHalf, "192.168.2.126"));
    TEST_CHECK(!contains(classHalf, "192.168.2.10"));
    TEST_CHECK(!contains(classHalf, "192.168.2.127"));
    TEST_CHECK(!contains(classHalf, "192.168.2.128"));

    // A wide /16 interface is capped to the /24 block containing the local address.
    const auto wide = scanHosts(0xac10050au, 0xffff0000u); // 172.16.5.10/16
    TEST_CHECK(wide.size() == 253);
    TEST_CHECK(contains(wide, "172.16.5.1"));
    TEST_CHECK(contains(wide, "172.16.5.254"));
    TEST_CHECK(!contains(wide, "172.16.4.1"));
    TEST_CHECK(!contains(wide, "172.16.6.1"));

    // Tiny subnets scan only their usable hosts.
    const auto small = scanHosts(0xc0a8020au, 0xfffffffcu); // 192.168.2.10/30 (.8-.11)
    TEST_CHECK(small.size() == 1);
    TEST_CHECK(small[0] == "192.168.2.9");
    TEST_CHECK(scanHosts(0xc0a8020au, 0xfffffffeu).empty()); // /31
    TEST_CHECK(scanHosts(0xc0a8020au, 0xffffffffu).empty()); // /32
    TEST_CHECK(scanHosts(0x7f000005u, 0xff000000u).empty()); // 127.0.0.5/8 loopback only
    TEST_CHECK(scanHosts(0xa9fe0105u, 0xffff0000u).empty()); // 169.254.1.5/16 link-local only
  }

  void testWebDavResponse() {
    TEST_CHECK(webDavResponse("HTTP/1.1 200 OK\r\nDAV: 1, 2\r\nAllow: OPTIONS\r\n\r\n"));
    TEST_CHECK(webDavResponse("HTTP/1.1 401 Unauthorized\r\ndav: 1\r\n\r\n"));
    TEST_CHECK(webDavResponse("HTTP/1.1 403 Forbidden\nDate: today\nDAV: 1\n"));
    TEST_CHECK(!webDavResponse("HTTP/1.1 200 OK\r\nServer: router\r\nContent-Length: 0\r\n\r\n"));
    TEST_CHECK(!webDavResponse("HTTP/1.1 200 OK\r\nDAV:\r\n\r\n"));
    TEST_CHECK(!webDavResponse(""));
  }

  void testParseMountExports() {
    constexpr std::uint32_t xid = 0x12345678u;
    {
      auto reply = rpcSuccess(xid);
      putU32(reply, 0); // MNT3_OK
      putU32(reply, 1); // export entry follows
      putString(reply, "/fs/1000/nfs");
      putU32(reply, 1); // group entry follows
      putString(reply, "10.0.0.0/8");
      putU32(reply, 1);
      putString(reply, "*");
      putU32(reply, 0); // end of groups
      putU32(reply, 1); // second export
      putString(reply, "/srv/share");
      putU32(reply, 0); // no groups
      putU32(reply, 0); // end of export list
      const auto paths = parseMountExports(reply, xid, true);
      TEST_CHECK(paths.size() == 2);
      TEST_CHECK(paths[0] == "/fs/1000/nfs");
      TEST_CHECK(paths[1] == "/srv/share");
    }
    {
      auto reply = rpcSuccess(xid);
      putU32(reply, 1); // version 1 has no status prefix
      putString(reply, "/export");
      putU32(reply, 0);
      putU32(reply, 0);
      const auto paths = parseMountExports(reply, xid, false);
      TEST_CHECK(paths.size() == 1);
      TEST_CHECK(paths[0] == "/export");
    }
    {
      auto reply = rpcSuccess(xid);
      putU32(reply, 13); // MNT3ERR_ACCES
      const auto paths = parseMountExports(reply, xid, true);
      TEST_CHECK(paths.empty());
    }
    {
      auto reply = rpcSuccess(xid ^ 1u);
      putU32(reply, 0);
      putU32(reply, 0);
      TEST_CHECK(parseMountExports(reply, xid, true).empty());
    }
  }
} // namespace

int main() {
  try {
    testScanHosts();
    testWebDavResponse();
    testParseMountExports();
    std::println("network probe checks passed");
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "network probe test: {}", error.what());
    return 1;
  }
}
