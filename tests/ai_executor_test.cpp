#include "ai/ai_executor.h"
#include "test_check.h"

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

  AiConfig testConfig() {
    AiConfig config;
    config.enabled = true;
    config.timeoutSeconds = 30;
    return config;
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
        testConfig(), fixture.directory, "bash", "#!/usr/bin/env bash\nset -euo pipefail\necho hello\n", false
    );
    TEST_CHECK(result.exitCode == 0);
    TEST_CHECK(result.stdoutText == "hello\n");
    TEST_CHECK(result.stderrText.empty());
    TEST_CHECK(!result.timedOut && !result.cancelled);
  }

  void testRiskyScriptNeedsConfirmation() {
    Fixture fixture;
    const auto refused =
        AiExecutor::executeBlocking(testConfig(), fixture.directory, "bash", "touch made.txt\n", false);
    TEST_CHECK(refused.exitCode == -1);
    TEST_CHECK(refused.stderrText.contains("confirmation"));
    TEST_CHECK(!fs::exists(fixture.directory / "made.txt"));

    const auto allowed = AiExecutor::executeBlocking(testConfig(), fixture.directory, "bash", "touch made.txt\n", true);
    TEST_CHECK(allowed.exitCode == 0);
    TEST_CHECK(fs::exists(fixture.directory / "made.txt"));
  }

  void testBlockedScriptRefusedEvenWhenConfirmed() {
    Fixture fixture;
    const auto result = AiExecutor::executeBlocking(testConfig(), fixture.directory, "bash", "sudo true\n", true);
    TEST_CHECK(result.exitCode == -1);
    TEST_CHECK(result.stderrText.contains("sudo"));
  }

  void testStderrAndExitCode() {
    Fixture fixture;
    const auto result =
        AiExecutor::executeBlocking(testConfig(), fixture.directory, "bash", "echo oops >&2\nexit 3\n", true);
    TEST_CHECK(result.exitCode == 3);
    TEST_CHECK(result.stderrText.contains("oops"));
  }

  void testPythonIsAlwaysRisky() {
    Fixture fixture;
    const auto refused =
        AiExecutor::executeBlocking(testConfig(), fixture.directory, "python", "print('py-ok')\n", false);
    TEST_CHECK(refused.exitCode == -1);
    TEST_CHECK(refused.stderrText.contains("confirmation"));

    const auto allowed = AiExecutor::executeBlocking(
        testConfig(), fixture.directory, "python", "import os\nprint('py-cwd=' + os.path.basename(os.getcwd()))\n", true
    );
    TEST_CHECK(allowed.exitCode == 0);
    TEST_CHECK(allowed.stdoutText.contains("py-cwd=" + fixture.directory.filename().string()));
  }

  void testTimeout() {
    Fixture fixture;
    AiConfig config = testConfig();
    config.timeoutSeconds = 1;
    const auto started = std::chrono::steady_clock::now();
    const auto result =
        AiExecutor::executeBlocking(config, fixture.directory, "python", "import time\ntime.sleep(5)\n", true);
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - started).count();
    TEST_CHECK(result.timedOut);
    TEST_CHECK(result.exitCode != 0);
    TEST_CHECK(result.stderrText.contains("timed out"));
    TEST_CHECK(elapsed < 4);
  }

  void testCancelledHandle() {
    Fixture fixture;
    auto handle = std::make_shared<AiExecutionHandle>();
    handle->cancelled.store(true);
    const auto result =
        AiExecutor::executeBlocking(testConfig(), fixture.directory, "bash", "echo hi\n", false, handle);
    TEST_CHECK(result.cancelled);
    TEST_CHECK(result.exitCode == -1);
    TEST_CHECK(result.stdoutText.empty());
  }

  void testInvalidUtf8OutputIsSanitized() {
    Fixture fixture;
    const auto result =
        AiExecutor::executeBlocking(testConfig(), fixture.directory, "bash", "printf 'a\\xffb\\n'\n", true);
    TEST_CHECK(result.exitCode == 0);
    TEST_CHECK(result.stdoutText.contains('a'));
    TEST_CHECK(result.stdoutText.contains('b'));
    TEST_CHECK(g_utf8_validate(result.stdoutText.data(), static_cast<gssize>(result.stdoutText.size()), nullptr));
  }

  void testAsyncCallback() {
    Fixture fixture;
    bool done = false;
    ExecutionResult output;
    auto handle = AiExecutor::executeAsync(
        testConfig(), fixture.directory, "bash", "echo async\n", false, [&](ExecutionResult result) {
          output = std::move(result);
          done = true;
        }
    );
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

  void testInputValidationEdges() {
    Fixture fixture;
    const auto empty = AiExecutor::executeBlocking(testConfig(), fixture.directory, "bash", "  \n\t\n", true);
    TEST_CHECK(empty.exitCode == -1);
    TEST_CHECK(!empty.stderrText.empty());
    TEST_CHECK(empty.stdoutText.empty());

    const auto unsupported = AiExecutor::executeBlocking(testConfig(), fixture.directory, "ruby", "puts 1\n", true);
    TEST_CHECK(unsupported.exitCode == -1);
    TEST_CHECK(unsupported.stderrText.contains("ruby"));

    const auto missingDir =
        AiExecutor::executeBlocking(testConfig(), (fixture.directory / "missing").string(), "bash", "echo hi\n", false);
    TEST_CHECK(missingDir.exitCode == -1);
    TEST_CHECK(missingDir.stderrText.contains("Invalid working directory"));
    TEST_CHECK(missingDir.stderrText.contains("missing"));

    const auto filePath = fixture.directory / "not-a-dir";
    {
      std::ofstream out(filePath);
      out << "x";
    }
    const auto fileAsDir = AiExecutor::executeBlocking(testConfig(), filePath.string(), "bash", "echo hi\n", false);
    TEST_CHECK(fileAsDir.exitCode == -1);
    TEST_CHECK(fileAsDir.stderrText.contains("Invalid working directory"));
    TEST_CHECK(fileAsDir.stdoutText.empty());
  }

  void testTimeoutClampAndCancelMidRun() {
    Fixture fixture;
    AiConfig config = testConfig();
    config.timeoutSeconds = 0;
    const auto started = std::chrono::steady_clock::now();
    const auto clamped =
        AiExecutor::executeBlocking(config, fixture.directory, "python", "import time\ntime.sleep(5)\n", true);
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - started).count();
    TEST_CHECK(clamped.timedOut);
    TEST_CHECK(!clamped.cancelled);
    TEST_CHECK(clamped.stderrText.contains('1'));
    TEST_CHECK(elapsed < 4);

    bool done = false;
    ExecutionResult output;
    auto handle = AiExecutor::executeAsync(
        testConfig(), fixture.directory, "python", "import time\ntime.sleep(5)\n", true, [&](ExecutionResult result) {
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
    const auto stdoutResult = AiExecutor::executeBlocking(
        testConfig(), fixture.directory, "python", "import sys\nsys.stdout.write('a' * 600000)\n", true
    );
    TEST_CHECK(stdoutResult.exitCode == 0);
    TEST_CHECK(stdoutResult.stdoutText.ends_with("\n[output truncated]"));
    TEST_CHECK(stdoutResult.stdoutText.size() > kLimit);
    TEST_CHECK(stdoutResult.stdoutText.size() < 600000);

    const auto stderrResult = AiExecutor::executeBlocking(
        testConfig(), fixture.directory, "python", "import sys\nsys.stderr.write('b' * 600000)\n", true
    );
    TEST_CHECK(stderrResult.exitCode == 0);
    TEST_CHECK(stderrResult.stderrText.ends_with("\n[output truncated]"));
    TEST_CHECK(stderrResult.stderrText.size() > kLimit);

    // A cut through a multi-byte UTF-8 sequence is sanitized, never left invalid.
    const auto splitUtf8 = AiExecutor::executeBlocking(
        testConfig(), fixture.directory, "python", "import sys\nsys.stdout.write('a' * 524287 + '\\u4e2d')\n", true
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
    testTimeout();
    testCancelledHandle();
    testInvalidUtf8OutputIsSanitized();
    testAsyncCallback();
    testInputValidationEdges();
    testTimeoutClampAndCancelMidRun();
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
