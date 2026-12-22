#include "ai/ai_prompt.h"
#include "test_check.h"

#include <print>
#include <string>

namespace {
  using luciole::ai::AiConfig;
  using luciole::ai::AiRequestContext;
  using luciole::ai::buildAiSystemPrompt;

  bool contains(const std::string& text, std::string_view needle) {
    return text.find(needle) != std::string::npos;
  }

  void testSystemPrompt() {
    AiConfig config;
    config.forbiddenCommands = {"sudo", "shutdown"};
    AiRequestContext context;
    context.currentDirectory = "/home/user/Pictures";
    context.selectedFiles = {"a.jpg", "b.png"};
    const std::string prompt = buildAiSystemPrompt(config, context);
    TEST_CHECK(contains(prompt, "Luciole"));
    TEST_CHECK(contains(prompt, "AI 助手"));
    TEST_CHECK(contains(prompt, "严格"));
    TEST_CHECK(contains(prompt, "\"type\":\"reply\""));
    TEST_CHECK(contains(prompt, "\"type\":\"read_file\""));
    TEST_CHECK(contains(prompt, "\"type\":\"write_file\""));
    TEST_CHECK(contains(prompt, "\"type\":\"list_directory\""));
    TEST_CHECK(contains(prompt, "\"type\":\"script\""));
    TEST_CHECK(contains(prompt, "\"dry_run\""));
    TEST_CHECK(contains(prompt, "\"risk_level\""));
    TEST_CHECK(contains(prompt, "low"));
    TEST_CHECK(contains(prompt, "medium"));
    TEST_CHECK(contains(prompt, "high"));
    TEST_CHECK(contains(prompt, "sudo, shutdown"));
    TEST_CHECK(contains(prompt, "禁止使用以下命令"));
    TEST_CHECK(contains(prompt, "\"language\":\"bash\""));
    TEST_CHECK(contains(prompt, "\"language\":\"python\""));
    TEST_CHECK(contains(prompt, "根据任务自行选择合适的脚本语言"));
    TEST_CHECK(contains(prompt, "#!/usr/bin/env bash"));
    TEST_CHECK(contains(prompt, "set -euo pipefail"));
    TEST_CHECK(contains(prompt, "不要使用 sudo"));
    TEST_CHECK(contains(prompt, "可直接使用 subprocess"));
    TEST_CHECK(contains(prompt, "未列出的命令均允许"));
    TEST_CHECK(!contains(prompt, "不要调用 subprocess"));
    TEST_CHECK(contains(prompt, "可以访问当前工作目录之外的路径"));
    TEST_CHECK(!contains(prompt, "不要使用 ../"));
    TEST_CHECK(!contains(prompt, "限制在当前工作目录内"));
    TEST_CHECK(!contains(prompt, "默认脚本语言"));
    TEST_CHECK(!contains(prompt, "不得访问网络"));
    TEST_CHECK(!contains(prompt, "禁止执行 shell 脚本"));
    TEST_CHECK(!contains(prompt, "允许的命令白名单"));
    TEST_CHECK(contains(prompt, "/home/user/Pictures"));
    TEST_CHECK(contains(prompt, "- a.jpg"));
    TEST_CHECK(contains(prompt, "- b.png"));
    TEST_CHECK(contains(prompt, "[工具结果]"));
  }

  void testSystemPromptDefaults() {
    AiConfig config;
    AiRequestContext context;
    context.currentDirectory = "/tmp";
    const std::string prompt = buildAiSystemPrompt(config, context);
    TEST_CHECK(contains(prompt, "（无）"));
    for (const auto& command : AiConfig::defaultForbiddenCommands()) {
      TEST_CHECK(contains(prompt, command));
    }
  }
} // namespace

int main() {
  try {
    testSystemPrompt();
    testSystemPromptDefaults();
    std::println("ai prompt checks passed");
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "ai prompt test: {}", error.what());
    return 1;
  }
}
