#include "ai/ai_chat.h"
#include "test_check.h"

#include <filesystem>
#include <fstream>
#include <print>
#include <string>
#include <unistd.h>

namespace {
  using luciole::ai::AiActionKind;
  using luciole::ai::listAiDirectory;
  using luciole::ai::parseAiAction;
  using luciole::ai::readAiFile;
  using luciole::ai::resolveAiPath;
  using luciole::ai::writeAiFile;

  bool contains(const std::string& text, std::string_view needle) {
    return text.find(needle) != std::string::npos;
  }

  void testParseActions() {
    const auto reply = parseAiAction(R"({"type":"reply","content":"你好！"})");
    TEST_CHECK(reply.has_value());
    TEST_CHECK(reply->kind == AiActionKind::Reply);
    TEST_CHECK(reply->content == "你好！");

    const auto plain = parseAiAction("I cannot help with that.");
    TEST_CHECK(plain.has_value());
    TEST_CHECK(plain->kind == AiActionKind::Reply);
    TEST_CHECK(plain->content == "I cannot help with that.");

    const auto fenced = parseAiAction("```json\n{\"type\":\"reply\",\"content\":\"ok\"}\n```");
    TEST_CHECK(fenced.has_value());
    TEST_CHECK(fenced->kind == AiActionKind::Reply);
    TEST_CHECK(fenced->content == "ok");

    const auto unescaped = parseAiAction(R"({"type":"reply","content":"content is "hello", ok"})");
    TEST_CHECK(unescaped.has_value());
    TEST_CHECK(unescaped->kind == AiActionKind::Reply);
    TEST_CHECK(unescaped->content == "content is \"hello\", ok");

    const auto wrapped = parseAiAction("好的：\n{\"type\":\"reply\",\"content\":\"说 \"你好\" 就行\"}\n完毕");
    TEST_CHECK(wrapped.has_value());
    TEST_CHECK(wrapped->kind == AiActionKind::Reply);
    TEST_CHECK(wrapped->content == "说 \"你好\" 就行");

    const auto multiline = parseAiAction("{\"type\":\"reply\",\"content\":\"第一行\n第二行\"}");
    TEST_CHECK(multiline.has_value());
    TEST_CHECK(multiline->kind == AiActionKind::Reply);
    TEST_CHECK(multiline->content == "第一行\n第二行");

    const auto read = parseAiAction(R"({"type":"read_file","path":"a.txt"})");
    TEST_CHECK(read.has_value());
    TEST_CHECK(read->kind == AiActionKind::ReadFile);
    TEST_CHECK(read->path == "a.txt");

    const auto write = parseAiAction(R"({"type":"write_file","path":"b.txt","content":"data"})");
    TEST_CHECK(write.has_value());
    TEST_CHECK(write->kind == AiActionKind::WriteFile);
    TEST_CHECK(write->path == "b.txt");
    TEST_CHECK(write->content == "data");

    const auto list = parseAiAction(R"({"type":"list_directory","path":"."})");
    TEST_CHECK(list.has_value());
    TEST_CHECK(list->kind == AiActionKind::ListDirectory);
    TEST_CHECK(list->path == ".");

    const auto script = parseAiAction(
        R"({"type":"script","language":"bash","script":"echo hi","explanation":"x","risk_level":"low","dry_run":true})"
    );
    TEST_CHECK(script.has_value());
    TEST_CHECK(script->kind == AiActionKind::Script);
    TEST_CHECK(script->script.language == "bash");
    TEST_CHECK(script->script.script == "echo hi");
    TEST_CHECK(script->script.explanation == "x");
    TEST_CHECK(script->script.riskLevel == "low");
    TEST_CHECK(script->dryRun);

    const auto missingPath = parseAiAction(R"({"type":"read_file"})");
    TEST_CHECK(!missingPath.has_value());

    const auto missingContent = parseAiAction(R"({"type":"write_file","path":"x"})");
    TEST_CHECK(!missingContent.has_value());

    const auto unknown = parseAiAction(R"({"type":"teleport","path":"x"})");
    TEST_CHECK(!unknown.has_value());
    TEST_CHECK(contains(unknown.error(), "teleport"));

    const auto empty = parseAiAction("   ");
    TEST_CHECK(!empty.has_value());
  }

  void testFileTools() {
    const auto root = std::filesystem::temp_directory_path() / ("luciole-ai-chat-test-" + std::to_string(::getpid()));
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root);

    TEST_CHECK(resolveAiPath(root.string(), "sub/file.txt") == (root / "sub/file.txt").generic_string());
    TEST_CHECK(resolveAiPath(root.string(), "../x") == (root / "../x").lexically_normal().generic_string());
    TEST_CHECK(resolveAiPath("/base", "/etc/hosts") == "/etc/hosts");

    const auto path = resolveAiPath(root.string(), "notes/hello.txt");
    const auto written = writeAiFile(path, "hello world");
    TEST_CHECK(written.ok);
    const auto read = readAiFile(path);
    TEST_CHECK(read.ok);
    TEST_CHECK(read.text == "hello world");

    const auto missing = readAiFile(resolveAiPath(root.string(), "missing.txt"));
    TEST_CHECK(!missing.ok);

    const auto binaryPath = resolveAiPath(root.string(), "bin.dat");
    {
      std::ofstream out(binaryPath, std::ios::binary);
      out.write("ab\0cd", 5);
    }
    const auto binary = readAiFile(binaryPath);
    TEST_CHECK(!binary.ok);

    const auto truncated = readAiFile(path, 5);
    TEST_CHECK(truncated.ok);
    TEST_CHECK(truncated.text.starts_with("hello"));
    TEST_CHECK(truncated.text != "hello world");

    std::filesystem::create_directories(resolveAiPath(root.string(), "folder"));
    const auto dirWrite = writeAiFile(resolveAiPath(root.string(), "folder"), "x");
    TEST_CHECK(!dirWrite.ok);

    const auto listing = listAiDirectory(root.string());
    TEST_CHECK(listing.ok);
    TEST_CHECK(contains(listing.text, "notes/"));
    TEST_CHECK(contains(listing.text, "bin.dat"));

    const auto notDir = listAiDirectory(path);
    TEST_CHECK(!notDir.ok);

    std::filesystem::remove_all(root);
  }
} // namespace

int main() {
  try {
    testParseActions();
    testFileTools();
    std::println("ai chat checks passed");
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "ai chat test: {}", error.what());
    return 1;
  }
}
