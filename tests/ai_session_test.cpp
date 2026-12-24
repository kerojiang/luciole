#include "ai/ai_session.h"
#include "i18n/i18n.h"
#include "test_check.h"

#include <filesystem>
#include <fstream>
#include <glib.h>
#include <print>
#include <string>
#include <unistd.h>
#include <vector>

namespace {
  namespace fs = std::filesystem;
  using luciole::ai::AiAttachment;
  using luciole::ai::AiAttachmentKind;
  using luciole::ai::AiMessage;
  using luciole::ai::AiSession;
  using luciole::ai::AiToolCall;

  struct Fixture {
    fs::path directory;
    Fixture() {
      auto pattern = (fs::temp_directory_path() / "luciole-ai-session-test-XXXXXX").native();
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

  void testTitleAndIds() {
    TEST_CHECK(luciole::ai::aiSessionTitle("").empty());
    TEST_CHECK(luciole::ai::aiSessionTitle("   \n\t ").empty());
    TEST_CHECK(luciole::ai::aiSessionTitle("  hello world \n") == "hello world");

    const std::string longText(100, 'a');
    const std::string longTitle = luciole::ai::aiSessionTitle(longText);
    TEST_CHECK(longTitle.starts_with(std::string(60, 'a')));
    TEST_CHECK(longTitle.ends_with("…"));
    TEST_CHECK(longTitle.size() == 63);

    // Cutting a multi-byte character yields valid UTF-8.
    TEST_CHECK(luciole::ai::aiSessionTitle("你好世界") == "你好世界");
    std::string manyCjk;
    for (int index = 0; index < 40; ++index) {
      manyCjk += "你";
    }
    const std::string cjkTitle = luciole::ai::aiSessionTitle(manyCjk);
    TEST_CHECK(g_utf8_validate(cjkTitle.data(), static_cast<gssize>(cjkTitle.size()), nullptr));
    TEST_CHECK(cjkTitle.ends_with("…"));
    std::string expectedCjk;
    for (int index = 0; index < 20; ++index) {
      expectedCjk += "你";
    }
    TEST_CHECK(cjkTitle == expectedCjk + "…");

    const std::string first = luciole::ai::newAiSessionId();
    const std::string second = luciole::ai::newAiSessionId();
    TEST_CHECK(!first.empty());
    TEST_CHECK(!second.empty());
    TEST_CHECK(first != second);
  }

  void testSerializeRoundTrip() {
    AiSession session;
    session.id = "session-1";
    session.title = "Session title";
    session.updatedAt = 123456789;

    AiMessage user;
    user.role = "user";
    user.content = "请自行判断原文语言并翻译，只输出译文：\n你好";
    user.displayContent = "你好";
    user.attachments.push_back(
        AiAttachment{.kind = AiAttachmentKind::Image, .name = "shot.png", .mimeType = "image/png", .data = "QUJD"}
    );
    user.attachments.push_back(
        AiAttachment{.kind = AiAttachmentKind::Text, .name = "notes.txt", .mimeType = "text/plain", .data = "line1"}
    );
    session.messages.push_back(user);

    AiMessage assistant;
    assistant.role = "assistant";
    assistant.content = "";
    assistant.toolCalls.push_back(AiToolCall{.id = "call_1", .name = "read_file", .arguments = R"({"path":"a.txt"})"});
    session.messages.push_back(assistant);

    AiMessage tool;
    tool.role = "tool";
    tool.content = "file body";
    tool.toolCallId = "call_1";
    session.messages.push_back(tool);

    const std::string serialized = luciole::ai::serializeAiSessions({session});
    const auto parsed = luciole::ai::parseAiSessions(serialized);
    TEST_CHECK(parsed.size() == 1);
    const auto& restored = parsed[0];
    TEST_CHECK(restored.id == session.id);
    TEST_CHECK(restored.title == session.title);
    TEST_CHECK(restored.updatedAt == session.updatedAt);
    TEST_CHECK(restored.messages.size() == 3);

    TEST_CHECK(restored.messages[0].role == "user");
    TEST_CHECK(restored.messages[0].content == "请自行判断原文语言并翻译，只输出译文：\n你好");
    TEST_CHECK(restored.messages[0].displayContent == "你好");
    TEST_CHECK(restored.messages[0].attachments.size() == 2);
    TEST_CHECK(restored.messages[0].attachments[0].kind == AiAttachmentKind::Image);
    TEST_CHECK(restored.messages[0].attachments[0].name == "shot.png");
    TEST_CHECK(restored.messages[0].attachments[0].mimeType == "image/png");
    TEST_CHECK(restored.messages[0].attachments[0].data == "QUJD");
    TEST_CHECK(restored.messages[0].attachments[1].kind == AiAttachmentKind::Text);
    TEST_CHECK(restored.messages[0].attachments[1].name == "notes.txt");
    TEST_CHECK(restored.messages[0].attachments[1].data == "line1");

    TEST_CHECK(restored.messages[1].role == "assistant");
    TEST_CHECK(restored.messages[1].toolCalls.size() == 1);
    TEST_CHECK(restored.messages[1].toolCalls[0].id == "call_1");
    TEST_CHECK(restored.messages[1].toolCalls[0].name == "read_file");
    TEST_CHECK(restored.messages[1].toolCalls[0].arguments == R"({"path":"a.txt"})");

    TEST_CHECK(restored.messages[2].role == "tool");
    TEST_CHECK(restored.messages[2].content == "file body");
    TEST_CHECK(restored.messages[2].toolCallId == "call_1");
  }

  void testParseEdges() {
    TEST_CHECK(luciole::ai::parseAiSessions("not json").empty());
    TEST_CHECK(luciole::ai::parseAiSessions("[]").empty());
    TEST_CHECK(luciole::ai::parseAiSessions(R"({"sessions":5})").empty());
    TEST_CHECK(luciole::ai::parseAiSessions(R"({"version":1})").empty());

    const auto sessions = luciole::ai::parseAiSessions(R"({
      "sessions": [
        7,
        {"id": "", "title": 5, "updatedAt": "x", "messages": [1, {"role": "user", "content": "hi",
          "attachments": [{"kind": "image", "name": "a.png", "mime": "image/png", "data": "QQ=="}, 3],
          "toolCalls": [{"id": "c1", "name": "ls", "arguments": "{}"}, 4],
          "toolCallId": 9}]},
        {"id": "kept", "title": "T", "updatedAt": 42, "messages": "bad"}
      ]
    })");
    TEST_CHECK(sessions.size() == 2);
    TEST_CHECK(!sessions[0].id.empty());
    TEST_CHECK(sessions[0].title.empty());
    TEST_CHECK(sessions[0].updatedAt == 0);
    TEST_CHECK(sessions[0].messages.size() == 2);
    TEST_CHECK(sessions[0].messages[0].role.empty());
    TEST_CHECK(sessions[0].messages[1].role == "user");
    TEST_CHECK(sessions[0].messages[1].content == "hi");
    TEST_CHECK(sessions[0].messages[1].attachments.size() == 1);
    TEST_CHECK(sessions[0].messages[1].attachments[0].kind == AiAttachmentKind::Image);
    TEST_CHECK(sessions[0].messages[1].toolCalls.size() == 1);
    TEST_CHECK(sessions[0].messages[1].toolCallId.empty());
    TEST_CHECK(sessions[1].id == "kept");
    TEST_CHECK(sessions[1].title == "T");
    TEST_CHECK(sessions[1].updatedAt == 42);
    TEST_CHECK(sessions[1].messages.empty());
  }

  void testDirectoryRoundTrip() {
    Fixture fixture;
    const auto sessionsDir = fixture.directory / "sessions";
    const std::string work = "/home/user/work";

    TEST_CHECK(luciole::ai::loadAiSessionsForDirectory(work, sessionsDir).empty());
    TEST_CHECK(luciole::ai::saveAiSessionsForDirectory(work, {}, sessionsDir));
    TEST_CHECK(luciole::ai::loadAiSessionsForDirectory(work, sessionsDir).empty());

    const auto path = luciole::ai::aiSessionFilePath(work, sessionsDir);
    TEST_CHECK(fs::exists(path));
    TEST_CHECK(path.filename().string().size() == 16 + 5);
    TEST_CHECK(path.extension() == ".json");
    TEST_CHECK(luciole::ai::aiSessionFilePath("/other/dir", sessionsDir) != path);

    std::vector<AiSession> sessions;
    sessions.push_back({.id = "old", .title = "Old", .updatedAt = 100, .messages = {}});
    sessions.push_back({.id = "new", .title = "New", .updatedAt = 300, .messages = {}});
    sessions.push_back({.id = "mid", .title = "Mid", .updatedAt = 200, .messages = {}});
    TEST_CHECK(luciole::ai::saveAiSessionsForDirectory(work, sessions, sessionsDir));

    const auto loaded = luciole::ai::loadAiSessionsForDirectory(work, sessionsDir);
    TEST_CHECK(loaded.size() == 3);
    TEST_CHECK(loaded[0].id == "new");
    TEST_CHECK(loaded[1].id == "mid");
    TEST_CHECK(loaded[2].id == "old");
    TEST_CHECK(loaded[0].title == "New");

    // A different working directory reads its own (empty) file.
    TEST_CHECK(luciole::ai::loadAiSessionsForDirectory("/other/dir", sessionsDir).empty());

    // Nested destination directories are created on demand.
    const auto nested = fixture.directory / "a" / "b";
    TEST_CHECK(luciole::ai::saveAiSessionsForDirectory(work, sessions, nested));
    TEST_CHECK(luciole::ai::loadAiSessionsForDirectory(work, nested).size() == 3);

    // A corrupt file parses as empty instead of failing.
    {
      std::ofstream out(path, std::ios::binary | std::ios::trunc);
      out << "{broken";
    }
    TEST_CHECK(luciole::ai::loadAiSessionsForDirectory(work, sessionsDir).empty());
  }

  void testUserVisibleText() {
    AiMessage message;
    message.role = "user";
    message.content = "plain text";
    TEST_CHECK(luciole::ai::aiUserVisibleText(message) == "plain text");

    // Legacy translate requests stored the raw prompt as content: the prompt prefix is stripped.
    message.content = i18n::tr("ai.chat.translate-prompt", "text", "你好啊");
    TEST_CHECK(luciole::ai::aiUserVisibleText(message) == "你好啊");

    // Explicit displayContent always wins (e.g. image-only translate requests).
    message.displayContent = "你好";
    TEST_CHECK(luciole::ai::aiUserVisibleText(message) == "你好");

    AiMessage imageOnly;
    imageOnly.role = "user";
    imageOnly.content = i18n::tr("ai.chat.translate-prompt", "text", "");
    TEST_CHECK(luciole::ai::aiUserVisibleText(imageOnly).empty());
  }

  void testMarkdownExport() {
    AiSession session;
    session.id = "s";
    session.title = "My session";
    AiMessage user;
    user.role = "user";
    user.content = "translate prompt\nhello";
    user.displayContent = "hello";
    user.attachments.push_back(
        AiAttachment{.kind = AiAttachmentKind::Image, .name = "shot.png", .mimeType = "image/png", .data = "QQ=="}
    );
    session.messages.push_back(user);
    AiMessage assistant;
    assistant.role = "assistant";
    assistant.content = "done";
    assistant.toolCalls.push_back(AiToolCall{.id = "c1", .name = "read_file", .arguments = R"({"path":"a.txt"})"});
    session.messages.push_back(assistant);
    AiMessage tool;
    tool.role = "tool";
    tool.content = "result body";
    tool.toolCallId = "c1";
    session.messages.push_back(tool);
    AiMessage system;
    system.role = "system";
    system.content = "hidden";
    session.messages.push_back(system);

    const std::string markdown = luciole::ai::aiSessionToMarkdown(session);
    TEST_CHECK(markdown.starts_with("# My session\n\n"));
    TEST_CHECK(markdown.contains("## " + i18n::tr("ai.session.role-user")));
    TEST_CHECK(markdown.contains("## " + i18n::tr("ai.session.role-assistant")));
    TEST_CHECK(markdown.contains("## " + i18n::tr("ai.session.role-tool")));
    TEST_CHECK(markdown.contains("> " + i18n::tr("ai.session.attachment", "name", "shot.png")));
    TEST_CHECK(markdown.contains("- `read_file` {\"path\":\"a.txt\"}"));
    TEST_CHECK(markdown.contains("hello"));
    // The injected translate prompt stays in the model history but is not exported as the user's text.
    TEST_CHECK(!markdown.contains("translate prompt"));
    TEST_CHECK(markdown.contains("done"));
    TEST_CHECK(markdown.contains("result body"));
    TEST_CHECK(!markdown.contains("hidden"));

    session.title.clear();
    const std::string untitled = luciole::ai::aiSessionToMarkdown(session);
    TEST_CHECK(untitled.starts_with("# " + i18n::tr("ai.session.untitled") + "\n\n"));
  }

  void testSizeBudgetTrimming() {
    // Images are cleared from the oldest sessions first.
    const std::string imageData(9 * 1024 * 1024, 'A');
    std::vector<AiSession> withImages;
    for (const char* id : {"oldest", "newest"}) {
      AiSession session;
      session.id = id;
      session.title = id;
      session.updatedAt = 1;
      AiMessage message;
      message.role = "user";
      message.content = "img";
      message.attachments.push_back(
          AiAttachment{.kind = AiAttachmentKind::Image, .name = "big.png", .mimeType = "image/png", .data = imageData}
      );
      session.messages.push_back(std::move(message));
      withImages.push_back(std::move(session));
    }
    const std::string trimmed = luciole::ai::serializeAiSessions(withImages);
    TEST_CHECK(trimmed.size() <= 16 * 1024 * 1024);
    const auto parsedImages = luciole::ai::parseAiSessions(trimmed);
    TEST_CHECK(parsedImages.size() == 2);
    TEST_CHECK(parsedImages[0].id == "oldest");
    TEST_CHECK(parsedImages[0].messages[0].attachments[0].data.empty());
    TEST_CHECK(parsedImages[1].id == "newest");
    TEST_CHECK(parsedImages[1].messages[0].attachments[0].data.size() == imageData.size());

    // When no images remain to drop, the oldest sessions are removed.
    std::vector<AiSession> largeText;
    for (const char* id : {"s1", "s2", "s3"}) {
      AiSession session;
      session.id = id;
      session.title = id;
      session.updatedAt = 1;
      AiMessage message;
      message.role = "user";
      message.content = std::string(6 * 1024 * 1024, 'B');
      session.messages.push_back(std::move(message));
      largeText.push_back(std::move(session));
    }
    const std::string reduced = luciole::ai::serializeAiSessions(largeText);
    TEST_CHECK(reduced.size() <= 16 * 1024 * 1024);
    const auto parsedText = luciole::ai::parseAiSessions(reduced);
    TEST_CHECK(parsedText.size() == 2);
    TEST_CHECK(parsedText[0].id == "s2");
    TEST_CHECK(parsedText[1].id == "s3");
    TEST_CHECK(parsedText[1].messages[0].content.size() == 6 * 1024 * 1024);
  }
  void testNeighbourAfterRemoval() {
    std::vector<AiSession> sessions(4);
    sessions[0].id = "s1";
    sessions[1].id = "s2";
    sessions[2].id = "s3";
    sessions[3].id = "s4";
    // Middle session: the next one in list order becomes active.
    TEST_CHECK(luciole::ai::aiSessionNeighbourId(sessions, "s2") == "s3");
    // First session: the next one becomes active.
    TEST_CHECK(luciole::ai::aiSessionNeighbourId(sessions, "s1") == "s2");
    // Last session: falls back to the previous one.
    TEST_CHECK(luciole::ai::aiSessionNeighbourId(sessions, "s4") == "s3");
    // Unknown id and single-session lists have no neighbour.
    TEST_CHECK(luciole::ai::aiSessionNeighbourId(sessions, "missing").empty());
    sessions.resize(1);
    TEST_CHECK(luciole::ai::aiSessionNeighbourId(sessions, "s1").empty());
    TEST_CHECK(luciole::ai::aiSessionNeighbourId({}, "s1").empty());
  }
} // namespace

int main() {
  try {
    testTitleAndIds();
    testSerializeRoundTrip();
    testParseEdges();
    testDirectoryRoundTrip();
    testUserVisibleText();
    testMarkdownExport();
    testSizeBudgetTrimming();
    testNeighbourAfterRemoval();
    std::println("ai session checks passed");
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "ai session test: {}", error.what());
    return 1;
  }
}
