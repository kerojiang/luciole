#include "ai/ai_safety_checker.h"
#include "test_check.h"

#include <algorithm>
#include <print>
#include <string>
#include <vector>

namespace {
  using luciole::ai::AiSafetyConfig;
  using luciole::ai::AiScriptResult;
  using luciole::ai::assessAiScript;
  using luciole::ai::ScriptAssessment;
  using luciole::ai::ScriptRiskLevel;

  constexpr const char* kWork = "/tmp/work";

  bool contains(const std::vector<std::string>& lines, std::string_view needle) {
    return std::ranges::any_of(lines, [&](const std::string& line) { return line.contains(needle); });
  }

  AiScriptResult bashScript(std::string script, std::string risk = "low") {
    return AiScriptResult{
        .language = "bash", .script = std::move(script), .explanation = {}, .riskLevel = std::move(risk)
    };
  }

  AiScriptResult pythonScript(std::string script, std::string risk = "low") {
    return AiScriptResult{
        .language = "python", .script = std::move(script), .explanation = {}, .riskLevel = std::move(risk)
    };
  }

  void testSafeReadOnlyBash() {
    for (const std::string& script : {
             std::string("#!/usr/bin/env bash\nset -euo pipefail\nls -la\ncat notes.txt\n"),
             std::string("grep -n \"hello\" notes.txt\n"),
             std::string("find . -name '*.txt'\n"),
             std::string("echo hi | wc -l\n"),
             std::string("sed 's/a/b/' notes.txt\n"),
             std::string("# rm -rf /\necho 'rm -rf /'\nls\n"),
             std::string("cat /tmp/work/a.txt\n"),
         }) {
      const auto result = assessAiScript(bashScript(script), kWork);
      TEST_CHECK(result.level == ScriptRiskLevel::Safe);
      TEST_CHECK(result.riskPoints.empty());
      TEST_CHECK(result.blockers.empty());
      TEST_CHECK(result.allowed());
    }
  }

  void testRiskyOperationsListRiskPoints() {
    const auto remove = assessAiScript(bashScript("rm -f notes.txt\n"), kWork);
    TEST_CHECK(remove.level == ScriptRiskLevel::Risky);
    TEST_CHECK(remove.allowed());
    TEST_CHECK(contains(remove.riskPoints, "deletes files"));

    const auto recursive = assessAiScript(bashScript("rm -rf build\n"), kWork);
    TEST_CHECK(recursive.level == ScriptRiskLevel::Risky);

    const auto move = assessAiScript(bashScript("mv a.txt b.txt\n"), kWork);
    TEST_CHECK(move.level == ScriptRiskLevel::Risky);
    TEST_CHECK(contains(move.riskPoints, "moves or renames"));

    const auto copy = assessAiScript(bashScript("cp a.txt b.txt\n"), kWork);
    TEST_CHECK(copy.level == ScriptRiskLevel::Risky);
    TEST_CHECK(contains(copy.riskPoints, "copies files"));

    const auto create = assessAiScript(bashScript("mkdir -p out\ntouch out/a\n"), kWork);
    TEST_CHECK(create.level == ScriptRiskLevel::Risky);
    TEST_CHECK(contains(create.riskPoints, "creates directories or files"));

    const auto permission = assessAiScript(bashScript("chmod 600 notes.txt\n"), kWork);
    TEST_CHECK(permission.level == ScriptRiskLevel::Risky);
    TEST_CHECK(contains(permission.riskPoints, "permissions or ownership"));

    const auto write = assessAiScript(bashScript("echo data > out.txt\n"), kWork);
    TEST_CHECK(write.level == ScriptRiskLevel::Risky);
    TEST_CHECK(contains(write.riskPoints, "writes to files"));

    const auto findDelete = assessAiScript(bashScript("find . -name '*.tmp' -delete\n"), kWork);
    TEST_CHECK(findDelete.level == ScriptRiskLevel::Risky);
    TEST_CHECK(contains(findDelete.riskPoints, "find options that delete"));

    const auto sedInPlace = assessAiScript(bashScript("sed -i 's/a/b/' notes.txt\n"), kWork);
    TEST_CHECK(sedInPlace.level == ScriptRiskLevel::Risky);
    TEST_CHECK(contains(sedInPlace.riskPoints, "edits files in place with sed"));
  }

  void testBlockedCommands() {
    const auto sudo = assessAiScript(bashScript("sudo apt update\n"), kWork);
    TEST_CHECK(sudo.level == ScriptRiskLevel::Blocked);
    TEST_CHECK(!sudo.allowed());
    TEST_CHECK(contains(sudo.blockers, "Forbidden command: sudo"));

    const auto nested = assessAiScript(bashScript("bash -c 'sudo ls'\n"), kWork);
    TEST_CHECK(nested.level == ScriptRiskLevel::Blocked);
    TEST_CHECK(contains(nested.blockers, "Forbidden command: sudo"));

    const auto wrapped = assessAiScript(bashScript("env FOO=1 sudo ls\n"), kWork);
    TEST_CHECK(wrapped.level == ScriptRiskLevel::Blocked);
    TEST_CHECK(contains(wrapped.blockers, "Forbidden command: sudo"));

    const auto mkfs = assessAiScript(bashScript("mkfs.ext4 /dev/sda1\n"), kWork);
    TEST_CHECK(mkfs.level == ScriptRiskLevel::Blocked);

    const auto rootDelete = assessAiScript(bashScript("rm -rf /\n"), kWork);
    TEST_CHECK(rootDelete.level == ScriptRiskLevel::Blocked);
    TEST_CHECK(contains(rootDelete.blockers, "destructive operation"));

    const auto homeDelete = assessAiScript(bashScript("rm -rf ~\n"), kWork);
    TEST_CHECK(homeDelete.level == ScriptRiskLevel::Blocked);

    const auto deviceWrite = assessAiScript(bashScript("echo x > /dev/sda\n"), kWork);
    TEST_CHECK(deviceWrite.level == ScriptRiskLevel::Blocked);

    // Arguments and plain text are not commands.
    const auto echoText = assessAiScript(bashScript("echo sudo\n"), kWork);
    TEST_CHECK(echoText.level == ScriptRiskLevel::Safe);
    TEST_CHECK(echoText.blockers.empty());

    // The model's own low risk claim never overrides a blocked command.
    const auto sneaky = assessAiScript(bashScript("sudo true\n", "low"), kWork);
    TEST_CHECK(sneaky.level == ScriptRiskLevel::Blocked);

    const auto empty = assessAiScript(bashScript("   \n"), kWork);
    TEST_CHECK(empty.level == ScriptRiskLevel::Blocked);
    TEST_CHECK(!empty.blockers.empty());

    const auto unsupported = assessAiScript(
        AiScriptResult{.language = "ruby", .script = "puts 'hi'", .explanation = {}, .riskLevel = "low"}, kWork
    );
    TEST_CHECK(unsupported.level == ScriptRiskLevel::Blocked);
    TEST_CHECK(contains(unsupported.blockers, "Unsupported script language: ruby"));
  }

  void testDynamicAndOutsidePaths() {
    const auto variable = assessAiScript(bashScript("echo $HOME\n"), kWork);
    TEST_CHECK(variable.level == ScriptRiskLevel::Risky);
    TEST_CHECK(contains(variable.riskPoints, "variable expansion"));

    const auto glob = assessAiScript(bashScript("ls *.txt\n"), kWork);
    TEST_CHECK(glob.level == ScriptRiskLevel::Risky);
    TEST_CHECK(contains(glob.riskPoints, "variable expansion"));

    const auto substitution = assessAiScript(bashScript("echo $(ls)\n"), kWork);
    TEST_CHECK(substitution.level == ScriptRiskLevel::Risky);
    TEST_CHECK(contains(substitution.riskPoints, "variable expansion"));

    const auto outside = assessAiScript(bashScript("cat /etc/passwd\n"), kWork);
    TEST_CHECK(outside.level == ScriptRiskLevel::Risky);
    TEST_CHECK(contains(outside.riskPoints, "outside the working directory: /etc/passwd"));

    const auto traversal = assessAiScript(bashScript("cat ../secret.txt\n"), kWork);
    TEST_CHECK(traversal.level == ScriptRiskLevel::Risky);
    TEST_CHECK(contains(traversal.riskPoints, "outside the working directory: ../secret.txt"));

    const auto home = assessAiScript(bashScript("cat ~/.bashrc\n"), kWork);
    TEST_CHECK(home.level == ScriptRiskLevel::Risky);
    TEST_CHECK(contains(home.riskPoints, "outside the working directory: ~/.bashrc"));
  }

  void testUnknownAndNetworkCommands() {
    const auto network = assessAiScript(bashScript("curl https://example.com/file\n"), kWork);
    TEST_CHECK(network.level == ScriptRiskLevel::Risky);
    TEST_CHECK(contains(network.riskPoints, "network"));
    TEST_CHECK(contains(network.riskPoints, "read-only whitelist"));

    const auto tar = assessAiScript(bashScript("tar -czf out.tar .\n"), kWork);
    TEST_CHECK(tar.level == ScriptRiskLevel::Risky);
    TEST_CHECK(contains(tar.riskPoints, "tar"));

    const auto pipeline = assessAiScript(bashScript("ls | xargs rm\n"), kWork);
    TEST_CHECK(pipeline.level == ScriptRiskLevel::Risky);
    TEST_CHECK(contains(pipeline.riskPoints, "deletes files"));
    TEST_CHECK(contains(pipeline.riskPoints, "xargs"));

    const auto interpreter = assessAiScript(bashScript("python3 -c 'print(1)'\n"), kWork);
    TEST_CHECK(interpreter.level == ScriptRiskLevel::Risky);
    TEST_CHECK(contains(interpreter.riskPoints, "python3"));
  }

  void testPython() {
    const auto plain = assessAiScript(pythonScript("print('hello')\n"), kWork);
    TEST_CHECK(plain.level == ScriptRiskLevel::Risky);
    TEST_CHECK(contains(plain.riskPoints, "A Python script can perform arbitrary"));

    const auto write = assessAiScript(pythonScript("open('out.txt', 'w').write('x')\n"), kWork);
    TEST_CHECK(write.level == ScriptRiskLevel::Risky);
    TEST_CHECK(contains(write.riskPoints, "writes to files"));

    const auto remove = assessAiScript(pythonScript("import os\nos.remove('a.txt')\n"), kWork);
    TEST_CHECK(remove.level == ScriptRiskLevel::Risky);
    TEST_CHECK(contains(remove.riskPoints, "deletes files"));

    const auto network = assessAiScript(pythonScript("import urllib.request\n"), kWork);
    TEST_CHECK(network.level == ScriptRiskLevel::Risky);
    TEST_CHECK(contains(network.riskPoints, "network"));

    const auto outside = assessAiScript(pythonScript("print(open('/etc/passwd').read())\n"), kWork);
    TEST_CHECK(outside.level == ScriptRiskLevel::Risky);
    TEST_CHECK(contains(outside.riskPoints, "outside the working directory: /etc/passwd"));

    const auto blocked = assessAiScript(pythonScript("import os\nos.system('sudo apt update')\n"), kWork);
    TEST_CHECK(blocked.level == ScriptRiskLevel::Blocked);
    TEST_CHECK(contains(blocked.blockers, "Forbidden command: sudo"));

    // A Python script is never Safe, even with the model claiming low risk.
    const auto low = assessAiScript(pythonScript("print(1)\n", "low"), kWork);
    TEST_CHECK(low.level == ScriptRiskLevel::Risky);
  }

  void testModelRiskHint() {
    const auto low = assessAiScript(bashScript("ls\n", "low"), kWork);
    TEST_CHECK(low.level == ScriptRiskLevel::Safe);

    const auto medium = assessAiScript(bashScript("ls\n", "medium"), kWork);
    TEST_CHECK(medium.level == ScriptRiskLevel::Risky);
    TEST_CHECK(contains(medium.riskPoints, "medium risk"));

    const auto high = assessAiScript(bashScript("ls\n", "high"), kWork);
    TEST_CHECK(high.level == ScriptRiskLevel::Risky);
    TEST_CHECK(contains(high.riskPoints, "high risk"));
  }

  void testCustomSafetyConfig() {
    // The default list blocks mkfs* / mkswap* wildcards and matches case-insensitively.
    TEST_CHECK(assessAiScript(bashScript("mkswap /dev/sda2\n"), kWork).level == ScriptRiskLevel::Blocked);
    const auto upper = assessAiScript(bashScript("SUDO true\n"), kWork);
    TEST_CHECK(upper.level == ScriptRiskLevel::Blocked);
    TEST_CHECK(contains(upper.blockers, "SUDO"));

    AiSafetyConfig custom;
    custom.blockedCommands = {"MyTool", "evil*"};
    const auto exact = assessAiScript(bashScript("MyTool --flag\n"), kWork, custom);
    TEST_CHECK(exact.level == ScriptRiskLevel::Blocked);
    TEST_CHECK(contains(exact.blockers, "MyTool"));
    TEST_CHECK(!exact.allowed());
    const auto prefixed = assessAiScript(bashScript("eviltool run\n"), kWork, custom);
    TEST_CHECK(prefixed.level == ScriptRiskLevel::Blocked);
    TEST_CHECK(contains(prefixed.blockers, "eviltool"));
    // A custom list replaces the defaults entirely.
    const auto unblocked = assessAiScript(bashScript("sudo true\n"), kWork, custom);
    TEST_CHECK(unblocked.level == ScriptRiskLevel::Risky);
    TEST_CHECK(contains(unblocked.riskPoints, "read-only whitelist"));

    AiSafetyConfig empty;
    empty.blockedCommands.clear();
    const auto nothingBlocked = assessAiScript(bashScript("sudo true\n"), kWork, empty);
    TEST_CHECK(nothingBlocked.level == ScriptRiskLevel::Risky);
    TEST_CHECK(nothingBlocked.allowed());

    // A lone "*" entry is ignored rather than matching every command.
    AiSafetyConfig star;
    star.blockedCommands = {"*"};
    const auto safe = assessAiScript(bashScript("ls\n"), kWork, star);
    TEST_CHECK(safe.level == ScriptRiskLevel::Safe);
  }

  void testShellHardeningEdges() {
    // Quoted literal text is not executed: double quotes without expansion are inert too.
    for (const std::string& script : {
             std::string("echo \"rm -rf /\"\n"),
             std::string("echo \"path /etc/passwd\"\n"),
             std::string("cat /tmp/work//sub/a.txt\n"),
         }) {
      const auto result = assessAiScript(bashScript(script), kWork);
      TEST_CHECK(result.level == ScriptRiskLevel::Safe);
    }

    // Expansions inside double quotes remain executable and cannot hide a blocked command.
    const auto expanded = assessAiScript(bashScript("echo \"$(rm -rf /)\"\n"), kWork);
    TEST_CHECK(expanded.level == ScriptRiskLevel::Blocked);

    for (const std::string& script : {
             std::string("bash -c 'rm -rf /'\n"),
             std::string("sh -lc \"sudo true\"\n"),
             std::string("nice -n 10 rm -rf /\n"),
             std::string("ionice -c 3 rm -rf /\n"),
             std::string("env -i FOO=1 rm -rf /\n"),
             std::string("eval sudo true\n"),
             std::string("rm -rf --no-preserve-root /\n"),
             std::string("rm --recursive --force /\n"),
         }) {
      const auto result = assessAiScript(bashScript(script), kWork);
      TEST_CHECK(result.level == ScriptRiskLevel::Blocked);
    }

    // Nested payload risks are attributed to the outer script.
    const auto nestedFind = assessAiScript(bashScript("bash -c 'find . -name \"*.tmp\" -delete'\n"), kWork);
    TEST_CHECK(nestedFind.level == ScriptRiskLevel::Risky);
    TEST_CHECK(contains(nestedFind.riskPoints, "find options that delete"));

    const auto nestedSed = assessAiScript(bashScript("sh -c 'sed -i s/a/b/ notes.txt'\n"), kWork);
    TEST_CHECK(nestedSed.level == ScriptRiskLevel::Risky);
    TEST_CHECK(contains(nestedSed.riskPoints, "edits files in place with sed"));

    const auto nestedWrite = assessAiScript(bashScript("bash -c 'echo hi > out.txt'\n"), kWork);
    TEST_CHECK(nestedWrite.level == ScriptRiskLevel::Risky);
    TEST_CHECK(contains(nestedWrite.riskPoints, "writes to files"));

    const auto nestedVariable = assessAiScript(bashScript("bash -c 'ls $HOME'\n"), kWork);
    TEST_CHECK(nestedVariable.level == ScriptRiskLevel::Risky);
    TEST_CHECK(contains(nestedVariable.riskPoints, "variable expansion"));

    // Paths that look inside but escape, double-slash paths, redirection inputs and ~user are flagged.
    for (const std::string& script : {
             std::string("cat //etc/passwd\n"),
             std::string("cat <../secret.txt\n"),
             std::string("cat ~root/.bashrc\n"),
             std::string("cat /tmp/worksibling/secret.txt\n"),
             std::string("cat \"/etc/passwd\"\n"),
             std::string("cat /tmp/work/../outside.txt\n"),
         }) {
      const auto result = assessAiScript(bashScript(script), kWork);
      TEST_CHECK(result.level == ScriptRiskLevel::Risky);
      TEST_CHECK(contains(result.riskPoints, "outside the working directory"));
    }

    // /dev/null writes stay risky for the redirect but are not reported as outside paths.
    const auto devNull = assessAiScript(bashScript("echo hi > /dev/null\n"), kWork);
    TEST_CHECK(devNull.level == ScriptRiskLevel::Risky);
    TEST_CHECK(contains(devNull.riskPoints, "writes to files"));
    TEST_CHECK(!contains(devNull.riskPoints, "outside the working directory"));

    // Python execution paths are inspected too, including shell commands nested in strings/lists.
    const auto pyList = assessAiScript(pythonScript("import subprocess\nsubprocess.run(['sudo', 'ls'])\n"), kWork);
    TEST_CHECK(pyList.level == ScriptRiskLevel::Blocked);
    TEST_CHECK(contains(pyList.blockers, "Forbidden command: sudo"));

    const auto pyNested = assessAiScript(pythonScript("import os\nos.system(\"bash -c 'sudo true'\")\n"), kWork);
    TEST_CHECK(pyNested.level == ScriptRiskLevel::Blocked);
    TEST_CHECK(contains(pyNested.blockers, "Forbidden command: sudo"));

    const auto pyDangerous = assessAiScript(pythonScript("import os\nos.system('rm -rf /')\n"), kWork);
    TEST_CHECK(pyDangerous.level == ScriptRiskLevel::Blocked);

    const auto pyNormal = assessAiScript(pythonScript("import subprocess\nsubprocess.run(['ls', '-la'])\n"), kWork);
    TEST_CHECK(pyNormal.level == ScriptRiskLevel::Risky);
    TEST_CHECK(pyNormal.allowed());
  }
} // namespace

int main() {
  try {
    testSafeReadOnlyBash();
    testRiskyOperationsListRiskPoints();
    testBlockedCommands();
    testDynamicAndOutsidePaths();
    testUnknownAndNetworkCommands();
    testPython();
    testModelRiskHint();
    testCustomSafetyConfig();
    testShellHardeningEdges();
    std::println("ai safety checker checks passed");
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "ai safety checker test: {}", error.what());
    return 1;
  }
}
