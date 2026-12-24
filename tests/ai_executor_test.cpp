#include "ai/ai_executor.h"
#include "i18n/i18n.h"
#include "test_check.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <glib.h>
#include <iterator>
#include <print>
#include <set>
#include <string>
#include <unistd.h>

namespace {
  namespace fs = std::filesystem;
  using luciole::ai::AiConfig;
  using luciole::ai::AiExecutionHandle;
  using luciole::ai::AiExecutor;
  using luciole::ai::ExecutionResult;

  struct Fixture {
    fs::path directory;
    Fixture() {
      auto pattern = (fs::temp_directory_path() / "luciole-ai-exec-test-XXXXXX").native();
      const char* created = ::mkdtemp(pattern.data());
      TEST_CHECK(created != nullptr);
      directory = created;
    }
    ~Fixture() {
      std::error_code ignored;
      fs::remove_all(directory, ignored);
    }
    Fixture(const Fixture&) = delete;
    Fixture& operator=(const Fixture&) = delete;
  };

  using luciole::ai::AiSafetyConfig;
  using luciole::ai::buildSandboxedCommand;

  AiSafetyConfig unsandboxedSafety() {
    AiSafetyConfig safety;
    safety.sandbox = false;
    return safety;
  }

  std::set<std::string> tempScripts() {
    std::set<std::string> names;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator("/tmp", ec)) {
      const std::string name = entry.path().filename().string();
      if (name.starts_with("luciole-ai-")) {
        names.insert(name);
      }
    }
    return names;
  }

  void testSafeScriptRunsWithoutConfirmation() {
    Fixture fixture;
    const auto result = AiExecutor::executeBlocking(
        fixture.directory, "bash", "#!/usr/bin/env bash\nset -euo pipefail\necho hello\n", false, {},
        unsandboxedSafety()
    );
    TEST_CHECK(result.exitCode == 0);
    TEST_CHECK(result.stdoutText == "hello\n");
    TEST_CHECK(result.stderrText.empty());
    TEST_CHECK(!result.cancelled);
  }

  void testRiskyScriptNeedsConfirmation() {
    Fixture fixture;
    const auto refused = AiExecutor::executeBlocking(fixture.directory, "bash", "touch made.txt\n", false);
    TEST_CHECK(refused.exitCode == -1);
    TEST_CHECK(refused.stderrText.contains("confirmation"));
    TEST_CHECK(!fs::exists(fixture.directory / "made.txt"));

    const auto allowed = AiExecutor::executeBlocking(fixture.directory, "bash", "touch made.txt\n", true);
    TEST_CHECK(allowed.exitCode == 0);
    TEST_CHECK(fs::exists(fixture.directory / "made.txt"));
  }

  void testBlockedScriptRefusedEvenWhenConfirmed() {
    Fixture fixture;
    const auto result = AiExecutor::executeBlocking(fixture.directory, "bash", "sudo true\n", true);
    TEST_CHECK(result.exitCode == -1);
    TEST_CHECK(result.stderrText.contains("sudo"));
  }

  void testStderrAndExitCode() {
    Fixture fixture;
    const auto result = AiExecutor::executeBlocking(fixture.directory, "bash", "echo oops >&2\nexit 3\n", true);
    TEST_CHECK(result.exitCode == 3);
    TEST_CHECK(result.stderrText.contains("oops"));
  }

  void testPythonIsAlwaysRisky() {
    Fixture fixture;
    const auto refused = AiExecutor::executeBlocking(fixture.directory, "python", "print('py-ok')\n", false);
    TEST_CHECK(refused.exitCode == -1);
    TEST_CHECK(refused.stderrText.contains("confirmation"));

    const auto allowed = AiExecutor::executeBlocking(
        fixture.directory, "python", "import os\nprint('py-cwd=' + os.path.basename(os.getcwd()))\n", true
    );
    TEST_CHECK(allowed.exitCode == 0);
    TEST_CHECK(allowed.stdoutText.contains("py-cwd=" + fixture.directory.filename().string()));
  }

  void testLongRunningScriptIsNotTimedOut() {
    Fixture fixture;
    const auto started = std::chrono::steady_clock::now();
    const auto result = AiExecutor::executeBlocking(
        fixture.directory, "python", "import time\ntime.sleep(1.2)\nprint('done')\n", true, {}, unsandboxedSafety()
    );
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    TEST_CHECK(result.exitCode == 0);
    TEST_CHECK(!result.cancelled);
    TEST_CHECK(result.stdoutText == "done\n");
    TEST_CHECK(elapsed >= 1000);
    TEST_CHECK(result.stderrText.empty());
  }

  void testCancelledHandle() {
    Fixture fixture;
    auto handle = std::make_shared<AiExecutionHandle>();
    handle->cancelled.store(true);
    const auto result = AiExecutor::executeBlocking(fixture.directory, "bash", "echo hi\n", false, handle);
    TEST_CHECK(result.cancelled);
    TEST_CHECK(result.exitCode == -1);
    TEST_CHECK(result.stdoutText.empty());
  }

  void testInvalidUtf8OutputIsSanitized() {
    Fixture fixture;
    const auto result = AiExecutor::executeBlocking(fixture.directory, "bash", "printf 'a\\xffb\\n'\n", true);
    TEST_CHECK(result.exitCode == 0);
    TEST_CHECK(result.stdoutText.contains('a'));
    TEST_CHECK(result.stdoutText.contains('b'));
    TEST_CHECK(g_utf8_validate(result.stdoutText.data(), static_cast<gssize>(result.stdoutText.size()), nullptr));
  }

  void testAsyncCallback() {
    Fixture fixture;
    bool done = false;
    ExecutionResult output;
    auto handle =
        AiExecutor::executeAsync(fixture.directory, "bash", "echo async\n", false, [&](ExecutionResult result) {
          output = std::move(result);
          done = true;
        });
    TEST_CHECK(handle != nullptr);
    for (int i = 0; i < 500 && !done; ++i) {
      while (g_main_context_iteration(nullptr, FALSE)) {
      }
      g_usleep(10000);
    }
    TEST_CHECK(done);
    TEST_CHECK(output.exitCode == 0);
    TEST_CHECK(output.stdoutText == "async\n");
  }

  void testSandboxCommand() {
    const auto bash = buildSandboxedCommand("/work dir", "/tmp/luciole-ai-abc.sh", "bash");
    TEST_CHECK(!bash.empty());
    TEST_CHECK(bash[0] == "bwrap");
    const auto hasPair = [&](std::string_view first, std::string_view second) {
      for (std::size_t index = 0; index + 1 < bash.size(); ++index) {
        if (bash[index] == first && bash[index + 1] == second) {
          return true;
        }
      }
      return false;
    };
    TEST_CHECK(std::ranges::find(bash, "--die-with-parent") != bash.end());
    TEST_CHECK(hasPair("--ro-bind", "/"));
    TEST_CHECK(hasPair("--dev", "/dev"));
    TEST_CHECK(hasPair("--proc", "/proc"));
    TEST_CHECK(hasPair("--tmpfs", "/tmp"));
    TEST_CHECK(hasPair("--ro-bind", "/tmp/luciole-ai-abc.sh"));
    TEST_CHECK(hasPair("--bind", "/work dir"));
    TEST_CHECK(hasPair("--chdir", "/work dir"));
    TEST_CHECK(bash.size() >= 3);
    TEST_CHECK(bash[bash.size() - 3] == "--");
    TEST_CHECK(bash[bash.size() - 2] == "/bin/bash");
    TEST_CHECK(bash.back() == "/tmp/luciole-ai-abc.sh");

    const auto python = buildSandboxedCommand("/work", "/tmp/luciole-ai-abc.py", "python");
    TEST_CHECK(python[python.size() - 3] == "--");
    TEST_CHECK(python[python.size() - 2] == "python3");
    TEST_CHECK(python.back() == "/tmp/luciole-ai-abc.py");
  }

  void testSafetyPolicy() {
    Fixture fixture;
    AiSafetyConfig relaxed;
    relaxed.sandbox = false;
    relaxed.requireConfirmation = false;
    const auto allowed =
        AiExecutor::executeBlocking(fixture.directory, "bash", "touch relaxed.txt\n", false, {}, relaxed);
    TEST_CHECK(allowed.exitCode == 0);
    TEST_CHECK(fs::exists(fixture.directory / "relaxed.txt"));

    AiSafetyConfig custom;
    custom.sandbox = false;
    custom.blockedCommands = {"echo*"};
    const auto blocked = AiExecutor::executeBlocking(fixture.directory, "bash", "echo hi\n", true, {}, custom);
    TEST_CHECK(blocked.exitCode == -1);
    TEST_CHECK(blocked.stderrText.contains("echo"));
  }

  void testSandboxBehavior() {
    Fixture fixture;
    AiSafetyConfig sandboxed;
    const auto result = AiExecutor::executeBlocking(
        fixture.directory, "bash", "echo data > inside.txt\necho done\n", true, {}, sandboxed
    );
    TEST_CHECK(result.exitCode == 0);
    TEST_CHECK(result.stdoutText == "done\n");
    std::ifstream input(fixture.directory / "inside.txt", std::ios::binary);
    const std::string written{std::istreambuf_iterator<char>(input), {}};
    TEST_CHECK(written == "data\n");
    if (!result.stderrText.empty()) {
      TEST_CHECK(result.stderrText.contains(i18n::tr("ai.sandbox.unavailable")));
    }
  }

  void testInputValidationEdges() {
    Fixture fixture;
    const auto empty = AiExecutor::executeBlocking(fixture.directory, "bash", "  \n\t\n", true);
    TEST_CHECK(empty.exitCode == -1);
    TEST_CHECK(!empty.stderrText.empty());
    TEST_CHECK(empty.stdoutText.empty());

    const auto unsupported = AiExecutor::executeBlocking(fixture.directory, "ruby", "puts 1\n", true);
    TEST_CHECK(unsupported.exitCode == -1);
    TEST_CHECK(unsupported.stderrText.contains("ruby"));

    const auto missingDir =
        AiExecutor::executeBlocking((fixture.directory / "missing").string(), "bash", "echo hi\n", false);
    TEST_CHECK(missingDir.exitCode == -1);
    TEST_CHECK(missingDir.stderrText.contains("Invalid working directory"));
    TEST_CHECK(missingDir.stderrText.contains("missing"));

    const auto filePath = fixture.directory / "not-a-dir";
    {
      std::ofstream out(filePath);
      out << "x";
    }
    const auto fileAsDir = AiExecutor::executeBlocking(filePath.string(), "bash", "echo hi\n", false);
    TEST_CHECK(fileAsDir.exitCode == -1);
    TEST_CHECK(fileAsDir.stderrText.contains("Invalid working directory"));
    TEST_CHECK(fileAsDir.stdoutText.empty());
  }

  void testCancelMidRun() {
    Fixture fixture;
    bool done = false;
    ExecutionResult output;
    auto handle = AiExecutor::executeAsync(
        fixture.directory, "python", "import time\ntime.sleep(5)\n", true, [&](ExecutionResult result) {
          output = std::move(result);
          done = true;
        }
    );
    g_usleep(150000);
    const auto cancelStarted = std::chrono::steady_clock::now();
    handle->cancel();
    for (int i = 0; i < 500 && !done; ++i) {
      while (g_main_context_iteration(nullptr, FALSE)) {
      }
      g_usleep(10000);
    }
    TEST_CHECK(done);
    TEST_CHECK(output.cancelled);
    TEST_CHECK(output.exitCode != 0);
    TEST_CHECK(output.stderrText.contains("Cancelled"));
    const auto cancelElapsed =
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - cancelStarted).count();
    TEST_CHECK(cancelElapsed < 3);
  }

  void testOutputTruncationEdges() {
    Fixture fixture;
    constexpr std::size_t kLimit = 512 * 1024;
    const auto stdoutResult =
        AiExecutor::executeBlocking(fixture.directory, "python", "import sys\nsys.stdout.write('a' * 600000)\n", true);
    TEST_CHECK(stdoutResult.exitCode == 0);
    TEST_CHECK(stdoutResult.stdoutText.ends_with("\n[output truncated]"));
    TEST_CHECK(stdoutResult.stdoutText.size() > kLimit);
    TEST_CHECK(stdoutResult.stdoutText.size() < 600000);

    const auto stderrResult =
        AiExecutor::executeBlocking(fixture.directory, "python", "import sys\nsys.stderr.write('b' * 600000)\n", true);
    TEST_CHECK(stderrResult.exitCode == 0);
    TEST_CHECK(stderrResult.stderrText.ends_with("\n[output truncated]"));
    TEST_CHECK(stderrResult.stderrText.size() > kLimit);

    // A cut through a multi-byte UTF-8 sequence is sanitized, never left invalid.
    const auto splitUtf8 = AiExecutor::executeBlocking(
        fixture.directory, "python", "import sys\nsys.stdout.write('a' * 524287 + '\\u4e2d')\n", true
    );
    TEST_CHECK(splitUtf8.exitCode == 0);
    TEST_CHECK(splitUtf8.stdoutText.ends_with("\n[output truncated]"));
    TEST_CHECK(g_utf8_validate(splitUtf8.stdoutText.data(), static_cast<gssize>(splitUtf8.stdoutText.size()), nullptr));
    TEST_CHECK(splitUtf8.stdoutText.contains("\xef\xbf\xbd"));
  }
} // namespace

int main() {
  try {
    const auto before = tempScripts();
    testSafeScriptRunsWithoutConfirmation();
    testRiskyScriptNeedsConfirmation();
    testBlockedScriptRefusedEvenWhenConfirmed();
    testStderrAndExitCode();
    testPythonIsAlwaysRisky();
    testLongRunningScriptIsNotTimedOut();
    testCancelledHandle();
    testInvalidUtf8OutputIsSanitized();
    testAsyncCallback();
    testSandboxCommand();
    testSafetyPolicy();
    testSandboxBehavior();
    testInputValidationEdges();
    testCancelMidRun();
    testOutputTruncationEdges();
    const auto after = tempScripts();
    for (const auto& name : after) {
      TEST_CHECK(before.contains(name));
    }
    std::println("ai executor checks passed");
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "ai executor test: {}", error.what());
    return 1;
  }
}
