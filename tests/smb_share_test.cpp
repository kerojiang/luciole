#include "platform/smb_share.h"
#include "test_check.h"

#include <print>
#include <string>
#include <vector>

namespace {
  using luciole::SmbShareRequest;
  using luciole::addSmbUsershare;
  using luciole::parseSmbGuestsAllowed;
  using luciole::smbShareNameProblem;
  using luciole::smbUsershareArgs;

  void testNameValidation() {
    TEST_CHECK(smbShareNameProblem("Pictures").empty());
    TEST_CHECK(smbShareNameProblem("my share").empty());
    TEST_CHECK(!smbShareNameProblem("").empty());
    TEST_CHECK(!smbShareNameProblem("   ").empty());
    for (const char forbidden : std::string_view("/\\:*?\"<>|")) {
      const std::string name = std::string("bad") + forbidden + "name";
      const auto problem = smbShareNameProblem(name);
      TEST_CHECK(!problem.empty());
      TEST_CHECK(problem.find(forbidden) != std::string::npos);
    }
  }

  void testUsershareArgs() {
    const SmbShareRequest readOnly{"Pictures", "/home/user/Pictures", "", false, false};
    const auto readOnlyArgs = smbUsershareArgs(readOnly);
    TEST_CHECK(readOnlyArgs.size() == 8);
    TEST_CHECK(readOnlyArgs[0] == "net");
    TEST_CHECK(readOnlyArgs[1] == "usershare");
    TEST_CHECK(readOnlyArgs[2] == "add");
    TEST_CHECK(readOnlyArgs[3] == "Pictures");
    TEST_CHECK(readOnlyArgs[4] == "/home/user/Pictures");
    TEST_CHECK(readOnlyArgs[5].empty());
    TEST_CHECK(readOnlyArgs[6] == "S-1-1-0:R");
    TEST_CHECK(readOnlyArgs[7] == "guest_ok=n");

    const SmbShareRequest writable{"Docs", "/srv/docs", "Team docs", true, true};
    const auto writableArgs = smbUsershareArgs(writable);
    TEST_CHECK(writableArgs[5] == "Team docs");
    TEST_CHECK(writableArgs[6] == "S-1-1-0:F");
    TEST_CHECK(writableArgs[7] == "guest_ok=y");
  }

  void testParseGuestsAllowed() {
    TEST_CHECK(!parseSmbGuestsAllowed("[global]\n\tusershare max shares = 100\n"));
    TEST_CHECK(!parseSmbGuestsAllowed("[global]\n\tusershare allow guests = no\n"));
    TEST_CHECK(!parseSmbGuestsAllowed("[global]\n\tusershare max shares = 100\n"));
    TEST_CHECK(!parseSmbGuestsAllowed("[global]\n; usershare allow guests = yes\n"));
    TEST_CHECK(!parseSmbGuestsAllowed("[global]\n# usershare allow guests = yes\n"));
    TEST_CHECK(parseSmbGuestsAllowed("[global]\n\tusershare allow guests = yes\n\tusershare max shares = 100\n"));
    // Mixed case and spacing still match the effective value, and the last occurrence wins.
    TEST_CHECK(parseSmbGuestsAllowed("  UserShare Allow Guests  =  Yes \n"));
    TEST_CHECK(!parseSmbGuestsAllowed("usershare allow guests = yes\nusershare allow guests = no\n"));
    TEST_CHECK(parseSmbGuestsAllowed("usershare allow guests = no\nusershare allow guests = yes\n"));
  }

  void testRejectsBadNameBeforeSpawning() {
    const SmbShareRequest request{"bad/name", "/tmp", "", false, false};
    const auto result = addSmbUsershare(request);
    TEST_CHECK(!result.ok);
    TEST_CHECK(result.error.find('/') != std::string::npos);
  }
} // namespace

int main() {
  try {
    testNameValidation();
    testUsershareArgs();
    testParseGuestsAllowed();
    testRejectsBadNameBeforeSpawning();
    std::println("smb share checks passed");
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "smb share test: {}", error.what());
    return 1;
  }
}
