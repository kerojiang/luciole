#include "fs/smb_shares.h"
#include "test_check.h"

#include <filesystem>
#include <fstream>
#include <print>
#include <string>

namespace {
  namespace fs = std::filesystem;
  using luciole::parseSmbShareFile;
  using luciole::readSmbSharesFromDirectory;

  void testParse() {
    const std::string contents =
        "[share]\npath=/home/jie/share/\ncomment=My files\nusershare_acl=S-1-1-0:F,\nguest_ok=n\n";
    const auto share = parseSmbShareFile("share", contents);
    TEST_CHECK(share.name == "share");
    TEST_CHECK(share.path == "/home/jie/share");
    TEST_CHECK(share.comment == "My files");
    TEST_CHECK(share.writable);
    TEST_CHECK(!share.guest);

    const auto readonly = parseSmbShareFile("ro", "path=/srv/data\nusershare_acl=S-1-1-0:R,\nguest_ok=y\n");
    TEST_CHECK(readonly.name == "ro");
    TEST_CHECK(readonly.path == "/srv/data");
    TEST_CHECK(readonly.comment.empty());
    TEST_CHECK(!readonly.writable);
    TEST_CHECK(readonly.guest);
  }

  void testReadDirectory() {
    const auto dir = fs::temp_directory_path() / "luciole-smb-shares-test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    {
      std::ofstream out(dir / "alpha");
      out << "[alpha]\npath=/home/a\ncomment=\nusershare_acl=S-1-1-0:R,\nguest_ok=n\n";
    }
    {
      std::ofstream out(dir / "beta");
      out << "path=/home/b/\nusershare_acl=S-1-1-0:F,\nguest_ok=y\n";
    }
    {
      std::ofstream out(dir / "nopath");
      out << "comment=x\n";
    }
    const auto shares = readSmbSharesFromDirectory(dir.string());
    TEST_CHECK(shares.size() == 2);
    TEST_CHECK(shares[0].name == "alpha");
    TEST_CHECK(shares[1].name == "beta");
    TEST_CHECK(shares[1].writable);
    TEST_CHECK(shares[1].guest);
    TEST_CHECK(shares[1].path == "/home/b");
    TEST_CHECK(readSmbSharesFromDirectory((dir / "missing").string()).empty());
    fs::remove_all(dir, ec);
  }
} // namespace

int main() {
  try {
    testParse();
    testReadDirectory();
    std::println("smb shares checks passed");
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "smb shares test: {}", error.what());
    return 1;
  }
}
