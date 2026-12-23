#include "ai/ai_prompt.h"
#include "test_check.h"

#include <print>
#include <string>

namespace {
  using luciole::ai::AiConfig;
  using luciole::ai::AiRequestContext;
  using luciole::ai::buildAiSystemPrompt;

  bool contains(const std::string& text, std::string_view needle) { return text.contains(needle); }

  void testSystemPrompt() {
    AiConfig config;
    AiRequestContext context;
    context.currentDirectory = "/home/user/Pictures";
    context.selectedFiles = {"a.jpg", "b.png"};
    const std::string prompt = buildAiSystemPrompt(config, context);
    TEST_CHECK(contains(prompt, "Luciole"));
    TEST_CHECK(contains(prompt, "AI 助手"));
    TEST_CHECK(contains(prompt, "JSON 数组"));
    TEST_CHECK(contains(prompt, "最多 16 条指令"));
    TEST_CHECK(contains(prompt, "按顺序"));
    TEST_CHECK(contains(prompt, "数组中不能包含 reply"));
    TEST_CHECK(contains(prompt, "某条失败或被拒绝时停止该批剩余指令"));
    TEST_CHECK(contains(prompt, "\"type\":\"reply\""));
    TEST_CHECK(contains(prompt, "\"type\":\"read_file\""));
    TEST_CHECK(contains(prompt, "\"type\":\"read_image\""));
    TEST_CHECK(contains(prompt, "视觉附件"));
    TEST_CHECK(contains(prompt, "grim"));
    TEST_CHECK(contains(prompt, "import -window root"));
    TEST_CHECK(contains(prompt, "截图"));
    TEST_CHECK(contains(prompt, "\"type\":\"list_directory\""));
    TEST_CHECK(contains(prompt, "\"type\":\"write_file\""));
    TEST_CHECK(contains(prompt, "\"type\":\"delete_file\""));
    TEST_CHECK(contains(prompt, "\"type\":\"run_script\""));
    TEST_CHECK(contains(prompt, "\"language\":\"bash\""));
    TEST_CHECK(contains(prompt, "bash 或 python"));
    TEST_CHECK(contains(prompt, "移入回收站"));
    TEST_CHECK(contains(prompt, "用户确认"));
    TEST_CHECK(contains(prompt, "风险点"));
    TEST_CHECK(contains(prompt, "无风险的只读脚本直接执行"));
    TEST_CHECK(contains(prompt, "提权或破坏系统的脚本会被直接拒绝"));
    TEST_CHECK(contains(prompt, "sudo"));
    TEST_CHECK(contains(prompt, "仅当目标不存在时"));
    TEST_CHECK(contains(prompt, "Ctrl+Z"));
    TEST_CHECK(contains(prompt, "路径必须位于当前工作目录内"));
    TEST_CHECK(contains(prompt, "禁止使用绝对路径、../"));
    TEST_CHECK(contains(prompt, "\"risk\":\"low|medium|high\""));
    TEST_CHECK(!contains(prompt, "\"type\":\"script\""));
    TEST_CHECK(!contains(prompt, "试运行"));
    TEST_CHECK(contains(prompt, "/home/user/Pictures"));
    TEST_CHECK(contains(prompt, "- a.jpg"));
    TEST_CHECK(contains(prompt, "- b.png"));
    TEST_CHECK(contains(prompt, "[工具结果]"));
    TEST_CHECK(contains(prompt, "请先回答新问题，然后继续完成之前未完成的任务"));
    TEST_CHECK(contains(prompt, "不得主动中断、放弃或忽略用户已经交代的任务"));
  }

  void testSystemPromptDefaults() {
    AiConfig config;
    AiRequestContext context;
    context.currentDirectory = "/tmp";
    const std::string prompt = buildAiSystemPrompt(config, context);
    TEST_CHECK(contains(prompt, "（无）"));
    TEST_CHECK(contains(prompt, "/tmp"));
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
