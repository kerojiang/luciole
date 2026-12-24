#include "ai/ai_context.h"
#include "test_check.h"

#include <print>
#include <string>
#include <vector>

namespace {
  using luciole::ai::AiAttachment;
  using luciole::ai::AiAttachmentKind;
  using luciole::ai::AiMessage;
  using luciole::ai::AiToolCall;
  using luciole::ai::buildBudgetedHistory;
  using luciole::ai::estimateAiMessageTokens;
  using luciole::ai::estimateAiTokens;

  AiMessage message(std::string role, std::string content) {
    AiMessage result;
    result.role = std::move(role);
    result.content = std::move(content);
    return result;
  }

  void testTokenEstimates() {
    TEST_CHECK(estimateAiTokens("") == 0);
    TEST_CHECK(estimateAiTokens("a") == 1);
    TEST_CHECK(estimateAiTokens("abcd") == 1);
    TEST_CHECK(estimateAiTokens("abcde") == 2);
    TEST_CHECK(estimateAiTokens("abcdefgh") == 2);
    // Every non-ASCII code point counts as one token regardless of its UTF-8 byte length.
    TEST_CHECK(estimateAiTokens("你好") == 2);
    TEST_CHECK(estimateAiTokens("a你好") == 3);

    const AiMessage plain = message("user", "abcd");
    TEST_CHECK(estimateAiMessageTokens(plain) == 8 + 1);

    AiMessage withImage = plain;
    withImage.attachments.push_back(
        AiAttachment{.kind = AiAttachmentKind::Image, .name = "a.png", .mimeType = "image/png", .data = "QUJD"}
    );
    TEST_CHECK(estimateAiMessageTokens(withImage) == 8 + 1 + 1000);

    AiMessage withText = plain;
    withText.attachments.push_back(
        AiAttachment{.kind = AiAttachmentKind::Text, .name = "a.txt", .mimeType = "text/plain", .data = "12345678"}
    );
    // name "a.txt" = 2 tokens, data 8 ASCII bytes = 2 tokens.
    TEST_CHECK(estimateAiMessageTokens(withText) == 8 + 1 + 2 + 2);

    AiMessage withCall = message("assistant", "");
    withCall.toolCalls.push_back(AiToolCall{.id = "c1", .name = "read_file", .arguments = "12345678"});
    // name "read_file" = 3 tokens, arguments = 2 tokens, one extra message overhead.
    TEST_CHECK(estimateAiMessageTokens(withCall) == 8 + 3 + 2 + 8);
  }

  void testEmptyAndSingleMessage() {
    std::size_t dropped = 99;
    TEST_CHECK(buildBudgetedHistory({}, 24000, "system", &dropped).empty());
    TEST_CHECK(dropped == 0);

    const std::vector<AiMessage> history = {message("user", std::string(40000, 'a'))};
    const auto kept = buildBudgetedHistory(history, 10, "system", &dropped);
    // The last message is always kept even when it exceeds the budget, and no notice is inserted.
    TEST_CHECK(kept.size() == 1);
    TEST_CHECK(kept[0].role == "user");
    TEST_CHECK(kept[0].content == history[0].content);
    TEST_CHECK(dropped == 0);
  }

  void testKeepsRecentMessages() {
    std::vector<AiMessage> history;
    history.reserve(100);
    for (int index = 0; index < 100; ++index) {
      history.push_back(message(index % 2 == 0 ? "user" : "assistant", std::string(100, 'x')));
    }
    // A tiny budget falls back to the 512-token minimum instead of dropping everything.
    std::size_t dropped = 0;
    const auto kept = buildBudgetedHistory(history, 1, "system", &dropped);
    TEST_CHECK(kept.size() > 1);
    TEST_CHECK(kept.size() < history.size());
    TEST_CHECK(kept.back().content == history.back().content);
    TEST_CHECK(dropped == history.size() - kept.size());
    TEST_CHECK(dropped > 0);
    // No synthetic notice is inserted into the history prefix; the caller reports it in the request suffix.
    TEST_CHECK(kept.front().content == history[dropped].content);
  }

  void testToolCallGroupsStayTogether() {
    std::vector<AiMessage> history;
    history.push_back(message("user", std::string(4000, 'o')));
    AiMessage assistant = message("assistant", "");
    assistant.toolCalls.push_back(AiToolCall{.id = "call_1", .name = "read_file", .arguments = R"({"path":"a.txt"})"});
    history.push_back(assistant);
    AiMessage tool = message("tool", "file body");
    tool.toolCallId = "call_1";
    history.push_back(tool);
    history.push_back(message("user", "latest"));

    std::size_t dropped = 0;
    const auto kept = buildBudgetedHistory(history, 600, "", &dropped);
    TEST_CHECK(kept.size() == 3);
    TEST_CHECK(dropped == 1);
    TEST_CHECK(kept[0].role == "assistant" && kept[0].toolCalls.size() == 1);
    TEST_CHECK(kept[1].role == "tool" && kept[1].toolCallId == "call_1");
    TEST_CHECK(kept[2].content == "latest");

    // A tool result is never separated from the assistant call that produced it, even under a tiny budget.
    std::vector<AiMessage> huge;
    huge.push_back(message("user", std::string(4000, 'o')));
    huge.push_back(assistant);
    AiMessage hugeTool = message("tool", std::string(40000, 't'));
    hugeTool.toolCallId = "call_1";
    huge.push_back(hugeTool);
    const auto keptHuge = buildBudgetedHistory(huge, 1, "", &dropped);
    TEST_CHECK(keptHuge.size() == 2);
    TEST_CHECK(dropped == 1);
    TEST_CHECK(keptHuge[0].role == "assistant" && keptHuge[0].toolCalls.size() == 1);
    TEST_CHECK(keptHuge[1].role == "tool" && keptHuge[1].content.size() == 40000);
  }

  void testSystemPromptIsCounted() {
    std::vector<AiMessage> history;
    history.reserve(40);
    for (int index = 0; index < 40; ++index) {
      history.push_back(message("user", std::string(100, 'm')));
    }
    const auto smallSystem = buildBudgetedHistory(history, 600, "");
    const auto bigSystem = buildBudgetedHistory(history, 600, std::string(8000, 's'));
    // A large system prompt shrinks the room for history down to the 512-token minimum.
    TEST_CHECK(bigSystem.size() <= smallSystem.size());
    TEST_CHECK(bigSystem.back().content == history.back().content);
    TEST_CHECK(!bigSystem.front().content.contains("trimmed"));
  }
} // namespace

int main() {
  try {
    testTokenEstimates();
    testEmptyAndSingleMessage();
    testKeepsRecentMessages();
    testToolCallGroupsStayTogether();
    testSystemPromptIsCounted();
    std::println("ai context checks passed");
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "ai context test: {}", error.what());
    return 1;
  }
}
