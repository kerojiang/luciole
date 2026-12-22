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

  std::string read(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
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

  void testUnconfirmedRefused() {
    Fixture fixture;
    const auto result = AiExecutor::executeBlocking(testConfig(), fixture.directory, "bash", "echo hi\n", false, false);
    TEST_CHECK(result.exitCode == -1);
    TEST_CHECK(result.stdoutText.empty());
    TEST_CHECK(result.stderrText.find("confirmation") != std::string::npos);
  }

  void testEcho() {
    Fixture fixture;
    const auto result = AiExecutor::executeBlocking(
        testConfig(), fixture.directory, "bash", "#!/usr/bin/env bash\nset -euo pipefail\necho hello\n", false, true
    );
    TEST_CHECK(result.exitCode == 0);
    TEST_CHECK(result.stdoutText == "hello\n");
    TEST_CHECK(result.stderrText.empty());
    TEST_CHECK(!result.timedOut && !result.cancelled);
  }

  void testStderrAndExitCode() {
    Fixture fixture;
    const auto result = AiExecutor::executeBlocking(
        testConfig(), fixture.directory, "bash", "echo oops >&2\nexit 3\n", false, true
    );
    TEST_CHECK(result.exitCode == 3);
    TEST_CHECK(result.stderrText.find("oops") != std::string::npos);
  }

  void testPython() {
    Fixture fixture;
    const auto result = AiExecutor::executeBlocking(
        testConfig(), fixture.directory, "python", "import os\nprint('py-cwd=' + os.path.basename(os.getcwd()))\n", false, true
    );
    TEST_CHECK(result.exitCode == 0);
    TEST_CHECK(result.stdoutText.find("py-cwd=" + fixture.directory.filename().string()) != std::string::npos);
  }

  void testDryRunBashDoesNotTouchFiles() {
    Fixture fixture;
    const std::string script = "#!/usr/bin/env bash\nset -euo pipefail\nmkdir -p made\ntouch made/file.txt\n";
    const auto dry = AiExecutor::executeBlocking(testConfig(), fixture.directory, "bash", script, true, true);
    TEST_CHECK(dry.exitCode == 0);
    TEST_CHECK(dry.stdoutText.find("Would create directory") != std::string::npos);
    TEST_CHECK(dry.stdoutText.find("Would touch") != std::string::npos);
    TEST_CHECK(!fs::exists(fixture.directory / "made"));

    const auto real = AiExecutor::executeBlocking(testConfig(), fixture.directory, "bash", script, false, true);
    TEST_CHECK(real.exitCode == 0);
    TEST_CHECK(fs::exists(fixture.directory / "made" / "file.txt"));
  }

  void testDryRunPythonDoesNotTouchFiles() {
    Fixture fixture;
    const std::string script =
        "import os\n"
        "os.makedirs('pydir', exist_ok=True)\n"
        "with open('pydir/a.txt', 'w') as handle:\n"
        "    handle.write('x')\n";
    const auto dry = AiExecutor::executeBlocking(testConfig(), fixture.directory, "python", script, true, true);
    TEST_CHECK(dry.exitCode == 0);
    TEST_CHECK(dry.stdoutText.find("Would create directory") != std::string::npos);
    TEST_CHECK(dry.stdoutText.find("Would write") != std::string::npos);
    TEST_CHECK(!fs::exists(fixture.directory / "pydir"));

    const auto real = AiExecutor::executeBlocking(testConfig(), fixture.directory, "python", script, false, true);
    TEST_CHECK(real.exitCode == 0);
    TEST_CHECK(read(fixture.directory / "pydir" / "a.txt") == "x");
  }

  void testTimeout() {
    Fixture fixture;
    AiConfig config = testConfig();
    config.timeoutSeconds = 1;
    const auto started = std::chrono::steady_clock::now();
    const auto result = AiExecutor::executeBlocking(
        config, fixture.directory, "python", "import time\ntime.sleep(5)\n", false, true
    );
    const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - started).count();
    TEST_CHECK(result.timedOut);
    TEST_CHECK(result.exitCode != 0);
    TEST_CHECK(result.stderrText.find("timed out") != std::string::npos);
    TEST_CHECK(elapsed < 4);
  }

  void testCancelledHandle() {
    Fixture fixture;
    auto handle = std::make_shared<AiExecutionHandle>();
    handle->cancelled.store(true);
    const auto result = AiExecutor::executeBlocking(
        testConfig(), fixture.directory, "bash", "echo hi\n", false, true, handle
    );
    TEST_CHECK(result.cancelled);
    TEST_CHECK(result.exitCode == -1);
    TEST_CHECK(result.stdoutText.empty());
  }

  void testAsyncCallback() {
    Fixture fixture;
    bool done = false;
    ExecutionResult output;
    auto handle = AiExecutor::executeAsync(
        testConfig(), fixture.directory, "bash", "echo async\n", false, true, [&](ExecutionResult result) {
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
} // namespace

int main() {
  try {
    const auto before = tempScripts();
    testUnconfirmedRefused();
    testEcho();
    testStderrAndExitCode();
    testPython();
    testDryRunBashDoesNotTouchFiles();
    testDryRunPythonDoesNotTouchFiles();
    testTimeout();
    testCancelledHandle();
    testAsyncCallback();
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
