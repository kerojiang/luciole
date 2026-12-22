#include "ai/ai_safety_checker.h"
#include "test_check.h"

#include <algorithm>
#include <print>
#include <string>
#include <vector>

namespace {
  using luciole::ai::AiConfig;
  using luciole::ai::AiScriptResult;
  using luciole::ai::SafetyResult;
  using luciole::ai::checkAiScript;

  bool contains(const std::vector<std::string>& lines, std::string_view needle) {
    return std::ranges::any_of(lines, [&](const std::string& line) { return line.find(needle) != std::string::npos; });
  }

  AiScriptResult bashScript(std::string script, std::string risk = "low") {
    return AiScriptResult{.language = "bash", .script = std::move(script), .explanation = {}, .riskLevel = std::move(risk)};
  }

  AiScriptResult pythonScript(std::string script) {
    return AiScriptResult{.language = "python", .script = std::move(script), .explanation = {}, .riskLevel = "low"};
  }

  void testSafeScript() {
    const AiConfig config;
    const auto result = checkAiScript(
        bashScript("#!/usr/bin/env bash\nset -euo pipefail\nmkdir -p images\nmv *.jpg images/\n"), config, "/tmp/work"
    );
    TEST_CHECK(result.allowed);
    TEST_CHECK(result.errors.empty());
    TEST_CHECK(contains(result.warnings, "moves or renames"));
    TEST_CHECK(contains(result.warnings, "creates directories"));
    TEST_CHECK(contains(result.warnings, "dry run"));
  }

  void testForbiddenCommands() {
    const AiConfig config;
    const auto sudo = checkAiScript(bashScript("#!/usr/bin/env bash\nsudo apt update\n"), config, "/tmp/work");
    TEST_CHECK(!sudo.allowed);
    TEST_CHECK(contains(sudo.errors, "Forbidden command: sudo"));

    const auto rmrf = checkAiScript(bashScript("rm -rf /\n"), config, "/tmp/work");
    TEST_CHECK(!rmrf.allowed);
    TEST_CHECK(contains(rmrf.errors, "Forbidden command: rm"));

    // Forbidden commands are matched against executed commands, not text passed as arguments.
    const auto echoText = checkAiScript(bashScript("echo sudo\n"), config, "/tmp/work");
    TEST_CHECK(echoText.allowed);
    TEST_CHECK(echoText.errors.empty());

    // Command list is the only rule: commands not in the list are allowed, even if a default is removed.
    AiConfig cleared = config;
    cleared.forbiddenCommands.clear();
    const auto stillBlocked = checkAiScript(bashScript("sudo echo hi\n"), cleared, "/tmp/work");
    TEST_CHECK(stillBlocked.allowed);
    TEST_CHECK(stillBlocked.errors.empty());

    AiConfig custom = config;
    custom.forbiddenCommands.push_back("chmod");
    const auto customBlocked = checkAiScript(bashScript("chmod 600 file\n"), custom, "/tmp/work");
    TEST_CHECK(!customBlocked.allowed);
    TEST_CHECK(contains(customBlocked.errors, "Forbidden command: chmod"));

    // A command removed from the list is allowed again.
    AiConfig withoutRm = config;
    withoutRm.forbiddenCommands.erase(
        std::remove(withoutRm.forbiddenCommands.begin(), withoutRm.forbiddenCommands.end(), "rm"),
        withoutRm.forbiddenCommands.end()
    );
    const auto rmAllowed = checkAiScript(bashScript("rm -rf /tmp/example\n"), withoutRm, "/tmp/work");
    TEST_CHECK(rmAllowed.allowed);
    TEST_CHECK(rmAllowed.errors.empty());

    // Nested shell invocations and wrapper commands still execute the forbidden command.
    const auto bashC = checkAiScript(bashScript("bash -c 'sudo ls'\n"), config, "/tmp/work");
    TEST_CHECK(!bashC.allowed);
    TEST_CHECK(contains(bashC.errors, "Forbidden command: sudo"));

    const auto envSudo = checkAiScript(bashScript("env FOO=1 sudo ls\n"), config, "/tmp/work");
    TEST_CHECK(!envSudo.allowed);
    TEST_CHECK(contains(envSudo.errors, "Forbidden command: sudo"));

    const auto evalSudo = checkAiScript(bashScript("eval sudo ls\n"), config, "/tmp/work");
    TEST_CHECK(!evalSudo.allowed);
    TEST_CHECK(contains(evalSudo.errors, "Forbidden command: sudo"));
  }

  void testPaths() {
    const AiConfig config;
    // Working-directory scope was removed: scripts may access paths outside the current folder.
    const auto traversal = checkAiScript(bashScript("mv ../secret.txt ./\n"), config, "/tmp/work");
    TEST_CHECK(traversal.allowed);
    TEST_CHECK(traversal.errors.empty());

    const auto outside = checkAiScript(bashScript("mv /etc/passwd ./\n"), config, "/tmp/work");
    TEST_CHECK(outside.allowed);
    TEST_CHECK(outside.errors.empty());

    const auto root = checkAiScript(bashScript("mv / ./\n"), config, "/tmp/work");
    TEST_CHECK(root.allowed);

    const auto home = checkAiScript(bashScript("cp ~/.bashrc ./\n"), config, "/tmp/work");
    TEST_CHECK(home.allowed);

    const auto homeVar = checkAiScript(bashScript("cp \"$HOME/.bashrc\" ./\n"), config, "/tmp/work");
    TEST_CHECK(homeVar.allowed);

    const auto inside = checkAiScript(bashScript("mv /tmp/work/a.txt images/\n"), config, "/tmp/work");
    TEST_CHECK(inside.allowed);

    const auto deviceNull = checkAiScript(bashScript("echo hi > /dev/null\n"), config, "/tmp/work");
    TEST_CHECK(deviceNull.allowed);
  }

  void testCommands() {
    const AiConfig config;
    // Shell commands and network access are allowed by default; no allowlist or shell toggle is required.
    const auto tarAllowed = checkAiScript(bashScript("tar -czf out.tar .\n"), config, "/tmp/work");
    TEST_CHECK(tarAllowed.allowed);
    TEST_CHECK(tarAllowed.errors.empty());

    const auto network = checkAiScript(bashScript("curl https://example.com/file\n"), config, "/tmp/work");
    TEST_CHECK(network.allowed);
    TEST_CHECK(network.errors.empty());

    // Commands not present in the forbidden list are allowed, including eval/xargs/env and shell keywords.
    for (const std::string& script : {
             std::string("eval echo hi\n"),
             std::string("echo hi | xargs ls\n"),
             std::string("source helper.sh\n"),
             std::string("echo hi > /tmp/example.txt\n"),
         }) {
      const auto allowed = checkAiScript(bashScript(script), config, "/tmp/work");
      TEST_CHECK(allowed.allowed);
      TEST_CHECK(allowed.errors.empty());
    }
  }

  void testPython() {
    const AiConfig config;
    // Python may spawn subprocesses; only commands listed as forbidden are blocked.
    const auto shellOut = checkAiScript(
        pythonScript("import subprocess\nsubprocess.run(['ls'])\n"), config, "/tmp/work"
    );
    TEST_CHECK(shellOut.allowed);
    TEST_CHECK(shellOut.errors.empty());

    const auto osSystem = checkAiScript(pythonScript("import os\nos.system('ls')\n"), config, "/tmp/work");
    TEST_CHECK(osSystem.allowed);
    TEST_CHECK(osSystem.errors.empty());

    const auto subprocessSudo = checkAiScript(
        pythonScript("import subprocess\nsubprocess.run(['sudo', 'apt', 'update'])\n"), config, "/tmp/work"
    );
    TEST_CHECK(!subprocessSudo.allowed);
    TEST_CHECK(contains(subprocessSudo.errors, "Forbidden command: sudo"));

    const auto osSystemSudo = checkAiScript(pythonScript("import os\nos.system('sudo apt update')\n"), config, "/tmp/work");
    TEST_CHECK(!osSystemSudo.allowed);
    TEST_CHECK(contains(osSystemSudo.errors, "Forbidden command: sudo"));

    const auto shellStringRm = checkAiScript(
        pythonScript("import subprocess\nsubprocess.run('rm -rf /tmp/example', shell=True)\n"), config, "/tmp/work"
    );
    TEST_CHECK(!shellStringRm.allowed);
    TEST_CHECK(contains(shellStringRm.errors, "Forbidden command: rm"));

    const auto nestedShell = checkAiScript(
        pythonScript("import os\nos.system(\"bash -c 'sudo ls'\")\n"), config, "/tmp/work"
    );
    TEST_CHECK(!nestedShell.allowed);
    TEST_CHECK(contains(nestedShell.errors, "Forbidden command: sudo"));

    // Arguments and plain strings are not commands.
    const auto argumentText = checkAiScript(
        pythonScript("import subprocess\nsubprocess.run(['echo', 'sudo'])\nprint('sudo')\n"), config, "/tmp/work"
    );
    TEST_CHECK(argumentText.allowed);
    TEST_CHECK(argumentText.errors.empty());

    // An emptied forbidden list allows every command.
    AiConfig cleared = config;
    cleared.forbiddenCommands.clear();
    const auto clearedSudo = checkAiScript(
        pythonScript("import os\nos.system('sudo ls')\n"), cleared, "/tmp/work"
    );
    TEST_CHECK(clearedSudo.allowed);
    TEST_CHECK(clearedSudo.errors.empty());

    // Network access is allowed by default.
    const auto network = checkAiScript(pythonScript("import urllib.request\n"), config, "/tmp/work");
    TEST_CHECK(network.allowed);
    TEST_CHECK(network.errors.empty());

    const auto safe = checkAiScript(
        pythonScript("import os\nos.makedirs('out', exist_ok=True)\n"), config, "/tmp/work"
    );
    TEST_CHECK(safe.allowed);
    TEST_CHECK(contains(safe.warnings, "writes to files"));
  }

  void testBashArraysAndFunctions() {
    const AiConfig config;
    const std::string script = R"BASH(#!/usr/bin/env bash
set -euo pipefail

mkdir -p images/jpg
shopt -s nullglob
jpg_files=(*.jpg)
shopt -u nullglob

if [[ ${#jpg_files[@]} -eq 0 ]]; then
  echo "no jpg"
  exit 0
fi

label() {
  echo "$1"
}
label "moving"

for f in "${jpg_files[@]}"; do
  mv -- "$f" "images/jpg/$f"
done
)BASH";
    const auto result = checkAiScript(bashScript(script), config, "/tmp/work");
    TEST_CHECK(result.allowed);
    TEST_CHECK(contains(result.warnings, "moves or renames"));
  }

  void testArrayCommandSubstitutionStillChecked() {
    const AiConfig config;
    const auto result = checkAiScript(bashScript("files=($(sudo ls))\n"), config, "/tmp/work");
    TEST_CHECK(!result.allowed);
    TEST_CHECK(contains(result.errors, "Forbidden command: sudo"));
  }

  void testRiskAndEmpty() {
    AiConfig config;
    const auto high = checkAiScript(bashScript("echo hi\n", "high"), config, "/tmp/work");
    TEST_CHECK(high.allowed);
    TEST_CHECK(contains(high.warnings, "high risk"));

    const auto empty = checkAiScript(bashScript("   \n"), config, "/tmp/work");
    TEST_CHECK(!empty.allowed);
    TEST_CHECK(!empty.errors.empty());

    const auto unsupported = checkAiScript(
        AiScriptResult{.language = "ruby", .script = "puts 'hi'", .explanation = {}, .riskLevel = "low"}, config, "/tmp/work"
    );
    TEST_CHECK(!unsupported.allowed);
    TEST_CHECK(contains(unsupported.errors, "Unsupported script language: ruby"));
  }
} // namespace

int main() {
  try {
    testSafeScript();
    testForbiddenCommands();
    testPaths();
    testCommands();
    testPython();
    testBashArraysAndFunctions();
    testArrayCommandSubstitutionStillChecked();
    testRiskAndEmpty();
    std::println("ai safety checker checks passed");
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "ai safety checker test: {}", error.what());
    return 1;
  }
}
