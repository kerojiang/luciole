#include "ai/ai_chat.h"
#include "i18n/i18n.h"
#include "test_check.h"

#include <filesystem>
#include <fstream>
#include <glib.h>
#include <print>
#include <string>
#include <unistd.h>

namespace {
  using luciole::ai::AiActionKind;
  using luciole::ai::confineAiPath;
  using luciole::ai::kMaxActionsPerBatch;
  using luciole::ai::listAiDirectory;
  using luciole::ai::parseAiActions;
  using luciole::ai::readAiFile;

  bool contains(const std::string& text, std::string_view needle) { return text.contains(needle); }

  void testParseSingleActions() {
    const auto reply = parseAiActions(R"J({"type":"reply","content":"你好！"})J");
    TEST_CHECK(reply.has_value() && reply->size() == 1);
    TEST_CHECK((*reply)[0].kind == AiActionKind::Reply);
    TEST_CHECK((*reply)[0].content == "你好！");

    const auto plain = parseAiActions("I cannot help with that.");
    TEST_CHECK(plain.has_value() && plain->size() == 1);
    TEST_CHECK((*plain)[0].kind == AiActionKind::Reply);
    TEST_CHECK((*plain)[0].content == "I cannot help with that.");

    const auto fenced = parseAiActions("```json\n{\"type\":\"reply\",\"content\":\"ok\"}\n```");
    TEST_CHECK(fenced.has_value() && fenced->size() == 1);
    TEST_CHECK((*fenced)[0].kind == AiActionKind::Reply);
    TEST_CHECK((*fenced)[0].content == "ok");

    const auto unescaped = parseAiActions(R"J({"type":"reply","content":"content is "hello", ok"})J");
    TEST_CHECK(unescaped.has_value() && unescaped->size() == 1);
    TEST_CHECK((*unescaped)[0].kind == AiActionKind::Reply);
    TEST_CHECK((*unescaped)[0].content == "content is \"hello\", ok");

    const auto wrapped = parseAiActions("好的：\n{\"type\":\"reply\",\"content\":\"说 \"你好\" 就行\"}\n完毕");
    TEST_CHECK(wrapped.has_value() && wrapped->size() == 1);
    TEST_CHECK((*wrapped)[0].kind == AiActionKind::Reply);
    TEST_CHECK((*wrapped)[0].content == "说 \"你好\" 就行");

    const auto multiline = parseAiActions("{\"type\":\"reply\",\"content\":\"第一行\n第二行\"}");
    TEST_CHECK(multiline.has_value() && multiline->size() == 1);
    TEST_CHECK((*multiline)[0].kind == AiActionKind::Reply);
    TEST_CHECK((*multiline)[0].content == "第一行\n第二行");

    const auto read = parseAiActions(R"J({"type":"read_file","path":"a.txt"})J");
    TEST_CHECK(read.has_value() && read->size() == 1);
    TEST_CHECK((*read)[0].kind == AiActionKind::ReadFile);
    TEST_CHECK((*read)[0].path == "a.txt");

    const auto readImage = parseAiActions(R"J({"type":"read_image","path":"photo.png"})J");
    TEST_CHECK(readImage.has_value() && readImage->size() == 1);
    TEST_CHECK((*readImage)[0].kind == AiActionKind::ReadImage);
    TEST_CHECK((*readImage)[0].path == "photo.png");

    const auto viewImage = parseAiActions(R"J({"type":"view_image","path":" /tmp/a.jpg "})J");
    TEST_CHECK(viewImage.has_value() && viewImage->size() == 1);
    TEST_CHECK((*viewImage)[0].kind == AiActionKind::ReadImage);
    TEST_CHECK((*viewImage)[0].path == "/tmp/a.jpg");

    const auto missingImage = parseAiActions(R"J({"type":"read_image"})J");
    TEST_CHECK(!missingImage.has_value());

    const auto blankImage = parseAiActions(R"J({"type":"read_image","path":"  "})J");
    TEST_CHECK(!blankImage.has_value());

    const auto imageBatch = parseAiActions(
        R"J([{"type":"run_script","language":"bash","script":"grim shot.png"},{"type":"read_image","path":"shot.png"}])J"
    );
    TEST_CHECK(imageBatch.has_value() && imageBatch->size() == 2);
    TEST_CHECK((*imageBatch)[0].kind == AiActionKind::RunScript);
    TEST_CHECK((*imageBatch)[1].kind == AiActionKind::ReadImage);
    TEST_CHECK((*imageBatch)[1].path == "shot.png");

    const auto write = parseAiActions(R"J({"type":"write_file","path":"b.txt","content":"data"})J");
    TEST_CHECK(write.has_value() && write->size() == 1);
    TEST_CHECK((*write)[0].kind == AiActionKind::WriteFile);
    TEST_CHECK((*write)[0].path == "b.txt");
    TEST_CHECK((*write)[0].content == "data");

    const auto list = parseAiActions(R"J({"type":"list_directory","path":"."})J");
    TEST_CHECK(list.has_value() && list->size() == 1);
    TEST_CHECK((*list)[0].kind == AiActionKind::ListDirectory);
    TEST_CHECK((*list)[0].path == ".");

    const auto remove = parseAiActions(R"J({"type":"delete_file","path":"old.txt"})J");
    TEST_CHECK(remove.has_value() && remove->size() == 1);
    TEST_CHECK((*remove)[0].kind == AiActionKind::DeleteFile);
    TEST_CHECK((*remove)[0].path == "old.txt");

    const auto script = parseAiActions(
        R"J({"type":"run_script","language":"python","script":"print(1)","explanation":"demo","risk":"low"})J"
    );
    TEST_CHECK(script.has_value() && script->size() == 1);
    TEST_CHECK((*script)[0].kind == AiActionKind::RunScript);
    TEST_CHECK((*script)[0].script.language == "python");
    TEST_CHECK((*script)[0].script.script == "print(1)");
    TEST_CHECK((*script)[0].script.explanation == "demo");
    TEST_CHECK((*script)[0].script.riskLevel == "low");

    const auto scriptDefaults = parseAiActions(R"J({"type":"run_script","script":"ls"})J");
    TEST_CHECK(scriptDefaults.has_value() && scriptDefaults->size() == 1);
    TEST_CHECK((*scriptDefaults)[0].kind == AiActionKind::RunScript);
    TEST_CHECK((*scriptDefaults)[0].script.language == "bash");
    TEST_CHECK((*scriptDefaults)[0].script.riskLevel == "medium");

    const auto missingPath = parseAiActions(R"J({"type":"read_file"})J");
    TEST_CHECK(!missingPath.has_value());

    const auto missingDeletePath = parseAiActions(R"J({"type":"delete_file"})J");
    TEST_CHECK(!missingDeletePath.has_value());

    const auto missingContent = parseAiActions(R"J({"type":"write_file","path":"x"})J");
    TEST_CHECK(!missingContent.has_value());

    const auto missingScript = parseAiActions(R"J({"type":"run_script","language":"bash"})J");
    TEST_CHECK(!missingScript.has_value());

    const auto emptyScript = parseAiActions(R"J({"type":"run_script","language":"bash","script":"   "})J");
    TEST_CHECK(!emptyScript.has_value());

    const auto badLanguage = parseAiActions(R"J({"type":"run_script","language":"ruby","script":"puts 1"})J");
    TEST_CHECK(!badLanguage.has_value());
    TEST_CHECK(contains(badLanguage.error(), "ruby"));

    const auto unknown = parseAiActions(R"J({"type":"teleport","path":"x"})J");
    TEST_CHECK(!unknown.has_value());
    TEST_CHECK(contains(unknown.error(), "teleport"));

    const auto empty = parseAiActions("   ");
    TEST_CHECK(!empty.has_value());
  }

  void testExtendedActions() {
    const auto edit = parseAiActions(R"J({"type":"edit_file","path":"notes.txt","content":"new body"})J");
    TEST_CHECK(edit.has_value() && edit->size() == 1);
    TEST_CHECK((*edit)[0].kind == AiActionKind::EditFile);
    TEST_CHECK((*edit)[0].path == "notes.txt");
    TEST_CHECK((*edit)[0].content == "new body");

    const auto move = parseAiActions(R"J({"type":"move","path":"a.txt","destination":"sub"})J");
    TEST_CHECK(move.has_value() && move->size() == 1);
    TEST_CHECK((*move)[0].kind == AiActionKind::MovePath);
    TEST_CHECK((*move)[0].path == "a.txt");
    TEST_CHECK((*move)[0].destination == "sub");

    const auto copy = parseAiActions(R"J({"type":"copy","source":"dir","to":"backup"})J");
    TEST_CHECK(copy.has_value() && copy->size() == 1);
    TEST_CHECK((*copy)[0].kind == AiActionKind::CopyPath);
    TEST_CHECK((*copy)[0].path == "dir");
    TEST_CHECK((*copy)[0].destination == "backup");

    const auto rename = parseAiActions(R"J({"type":"rename","path":"old.txt","name":"new.txt"})J");
    TEST_CHECK(rename.has_value() && rename->size() == 1);
    TEST_CHECK((*rename)[0].kind == AiActionKind::RenamePath);
    TEST_CHECK((*rename)[0].path == "old.txt");
    TEST_CHECK((*rename)[0].destination == "new.txt");

    const auto mkdir = parseAiActions(R"J({"type":"mkdir","path":"a/b/c"})J");
    TEST_CHECK(mkdir.has_value() && mkdir->size() == 1);
    TEST_CHECK((*mkdir)[0].kind == AiActionKind::MakeDirectory);
    TEST_CHECK((*mkdir)[0].path == "a/b/c");

    const auto searchPattern = parseAiActions(R"J({"type":"search_files","pattern":"*.txt"})J");
    TEST_CHECK(searchPattern.has_value() && searchPattern->size() == 1);
    TEST_CHECK((*searchPattern)[0].kind == AiActionKind::SearchFiles);
    TEST_CHECK((*searchPattern)[0].path == ".");
    TEST_CHECK((*searchPattern)[0].pattern == "*.txt");
    TEST_CHECK((*searchPattern)[0].query.empty());
    TEST_CHECK((*searchPattern)[0].limit == 50);

    const auto searchQuery = parseAiActions(R"J({"type":"search_files","query":"needle","path":"src","limit":999})J");
    TEST_CHECK(searchQuery.has_value() && searchQuery->size() == 1);
    TEST_CHECK((*searchQuery)[0].path == "src");
    TEST_CHECK((*searchQuery)[0].pattern.empty());
    TEST_CHECK((*searchQuery)[0].query == "needle");
    TEST_CHECK((*searchQuery)[0].limit == 200);

    const auto searchBoth =
        parseAiActions(R"J({"type":"search_files","path":"src","pattern":"*.cpp","query":"needle","limit":5})J");
    TEST_CHECK(searchBoth.has_value() && searchBoth->size() == 1);
    TEST_CHECK((*searchBoth)[0].pattern == "*.cpp");
    TEST_CHECK((*searchBoth)[0].query == "needle");
    TEST_CHECK((*searchBoth)[0].limit == 5);

    const auto searchLowLimit = parseAiActions(R"J({"type":"search_files","pattern":"*","limit":0})J");
    TEST_CHECK(searchLowLimit.has_value() && (*searchLowLimit)[0].limit == 1);

    const auto searchMissing = parseAiActions(R"J({"type":"search_files","path":"src"})J");
    TEST_CHECK(!searchMissing.has_value());

    const auto moveMissingDestination = parseAiActions(R"J({"type":"move","path":"a.txt"})J");
    TEST_CHECK(!moveMissingDestination.has_value());

    const auto renameMissingName = parseAiActions(R"J({"type":"rename","path":"a.txt"})J");
    TEST_CHECK(!renameMissingName.has_value());

    const auto editMissingContent = parseAiActions(R"J({"type":"edit_file","path":"a.txt"})J");
    TEST_CHECK(!editMissingContent.has_value());

    const auto mkdirBlank = parseAiActions(R"J({"type":"mkdir","path":"  "})J");
    TEST_CHECK(!mkdirBlank.has_value());

    const auto readPage = parseAiActions(R"J({"type":"read_file","path":"long.txt","offset":2,"limit":10})J");
    TEST_CHECK(readPage.has_value() && readPage->size() == 1);
    TEST_CHECK((*readPage)[0].offset == 2);
    TEST_CHECK((*readPage)[0].limit == 10);

    const auto grepAction = parseAiActions(R"J({"type":"grep","query":"^error","limit":10})J");
    TEST_CHECK(grepAction.has_value() && grepAction->size() == 1);
    TEST_CHECK((*grepAction)[0].kind == AiActionKind::SearchFiles);
    TEST_CHECK((*grepAction)[0].regex);
    TEST_CHECK((*grepAction)[0].query == "^error");
    TEST_CHECK((*grepAction)[0].limit == 10);

    const auto webSearch = parseAiActions(R"J({"type":"web_search","query":"meson build docs"})J");
    TEST_CHECK(webSearch.has_value() && webSearch->size() == 1);
    TEST_CHECK((*webSearch)[0].kind == AiActionKind::WebSearch);
    TEST_CHECK((*webSearch)[0].query == "meson build docs");
    TEST_CHECK(!parseAiActions(R"J({"type":"web_search","query":""})J").has_value());

    const auto listPage = parseAiActions(R"J({"type":"list_directory","path":"sub","offset":40,"limit":25})J");
    TEST_CHECK(listPage.has_value() && listPage->size() == 1);
    TEST_CHECK((*listPage)[0].kind == AiActionKind::ListDirectory);
    TEST_CHECK((*listPage)[0].offset == 40);
    TEST_CHECK((*listPage)[0].limit == 25);

    const auto readNegative = parseAiActions(R"J({"type":"read_file","path":"a.txt","offset":-5,"limit":-1})J");
    TEST_CHECK(readNegative.has_value());
    TEST_CHECK((*readNegative)[0].offset == 0);
    TEST_CHECK((*readNegative)[0].limit == 0);

    const auto extendedBatch = parseAiActions(
        R"J([{"type":"mkdir","path":"out"},{"type":"edit_file","path":"out/a.txt","content":"x"},{"type":"move","path":"out/a.txt","destination":"done"}])J"
    );
    TEST_CHECK(extendedBatch.has_value() && extendedBatch->size() == 3);
    TEST_CHECK((*extendedBatch)[0].kind == AiActionKind::MakeDirectory);
    TEST_CHECK((*extendedBatch)[1].kind == AiActionKind::EditFile);
    TEST_CHECK((*extendedBatch)[2].kind == AiActionKind::MovePath);
  }

  void testPaginationAndSearch() {
    const auto root = std::filesystem::temp_directory_path() / ("luciole-ai-search-test-" + std::to_string(::getpid()));
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / "sub");
    std::filesystem::create_directories(root / ".git");
    {
      std::ofstream(root / "page.txt", std::ios::binary) << "one\ntwo\nthree\nfour\n";
      std::ofstream(root / "a.txt", std::ios::binary) << "alpha\nHello there\n";
      std::ofstream(root / "sub/b.txt", std::ios::binary) << "nothing\nhello again\n";
      std::ofstream(root / "c.cpp", std::ios::binary) << "hello cpp\n";
      std::ofstream(root / ".git/config", std::ios::binary) << "hello git\n";
      std::ofstream(root / "bin.dat", std::ios::binary).write("hello\0binary", 12);
    }

    const auto pagePath = (root / "page.txt").string();
    const auto page = readAiFile(pagePath, 256 * 1024, 2, 2);
    TEST_CHECK(page.ok);
    TEST_CHECK(page.text == "2\ttwo\n3\tthree\n");

    const auto tail = readAiFile(pagePath, 256 * 1024, 3, 0);
    TEST_CHECK(tail.ok);
    TEST_CHECK(tail.text == "3\tthree\n4\tfour\n");

    const auto outOfRange = readAiFile(pagePath, 256 * 1024, 9, 2);
    TEST_CHECK(!outOfRange.ok);
    TEST_CHECK(outOfRange.text == i18n::tr("ai.tool.error-range", "offset", 9L));

    const auto clipped = readAiFile(pagePath, 6, 1, 0);
    TEST_CHECK(clipped.ok);
    TEST_CHECK(clipped.text.starts_with("1\tone\n"));
    TEST_CHECK(clipped.text.contains(i18n::tr("ai.tool.range-truncated", "bytes", 6L)));

    const auto binaryPage = readAiFile((root / "bin.dat").string(), 256 * 1024, 1, 0);
    TEST_CHECK(!binaryPage.ok);

    const auto byName = luciole::ai::searchAiFiles(root.string(), "*.txt", "");
    TEST_CHECK(byName.ok);
    TEST_CHECK(byName.text == "a.txt\npage.txt\nsub/b.txt");

    const auto byContent = luciole::ai::searchAiFiles(root.string(), "*.txt", "hello");
    TEST_CHECK(byContent.ok);
    TEST_CHECK(byContent.text.contains("a.txt:2: Hello there"));
    TEST_CHECK(byContent.text.contains("sub/b.txt:2: hello again"));
    TEST_CHECK(!byContent.text.contains("c.cpp"));
    TEST_CHECK(!byContent.text.contains("git"));
    TEST_CHECK(!byContent.text.contains("page.txt"));

    const auto allContent = luciole::ai::searchAiFiles(root.string(), "", "hello");
    TEST_CHECK(allContent.ok);
    TEST_CHECK(allContent.text.contains("c.cpp:1: hello cpp"));
    TEST_CHECK(!allContent.text.contains(".git"));
    TEST_CHECK(!allContent.text.contains("bin.dat"));

    const auto limited = luciole::ai::searchAiFiles(root.string(), "*.txt", "hello", 1);
    TEST_CHECK(limited.ok);
    TEST_CHECK(limited.text.contains(i18n::tr("ai.tool.search-truncated", "limit", 1L)));
    TEST_CHECK(limited.text.starts_with("a.txt:2: Hello there"));

    const auto byRegex = luciole::ai::searchAiFiles(root.string(), "*.txt", "^hello again", 50, true);
    TEST_CHECK(byRegex.ok);
    TEST_CHECK(byRegex.text.contains("sub/b.txt:2: hello again"));
    TEST_CHECK(!byRegex.text.contains("a.txt:2: Hello there"));
    const auto badRegex = luciole::ai::searchAiFiles(root.string(), "*.txt", "[", 50, true);
    TEST_CHECK(!badRegex.ok);
    TEST_CHECK(badRegex.text == i18n::tr("ai.tool.error-regex", "query", "["));

    TEST_CHECK(!luciole::ai::searchAiFiles((root / "missing").string(), "*", "").ok);
    TEST_CHECK(!luciole::ai::searchAiFiles(pagePath, "*", "").ok);

    std::filesystem::remove_all(root);
  }

  void testParseBatches() {
    const auto batch = parseAiActions(
        R"J([{"type":"read_file","path":"a.txt"},{"type":"delete_file","path":"b.txt"},{"type":"run_script","language":"bash","script":"ls"}])J"
    );
    TEST_CHECK(batch.has_value() && batch->size() == 3);
    TEST_CHECK((*batch)[0].kind == AiActionKind::ReadFile);
    TEST_CHECK((*batch)[1].kind == AiActionKind::DeleteFile);
    TEST_CHECK((*batch)[2].kind == AiActionKind::RunScript);

    const auto actionsWrapper =
        parseAiActions(R"J({"actions":[{"type":"list_directory","path":"."},{"type":"read_file","path":"x"}]})J");
    TEST_CHECK(actionsWrapper.has_value() && actionsWrapper->size() == 2);

    const auto fencedBatch = parseAiActions(
        "```json\n[{\"type\":\"list_directory\",\"path\":\".\"},{\"type\":\"read_file\",\"path\":\"a\"}]\n```"
    );
    TEST_CHECK(fencedBatch.has_value() && fencedBatch->size() == 2);

    const auto wrappedBatch = parseAiActions(
        "我将按顺序执行：\n[{\"type\":\"list_directory\",\"path\":\".\"},{\"type\":\"read_file\",\"path\":\"a\"}]"
        "\n完成。"
    );
    TEST_CHECK(wrappedBatch.has_value() && wrappedBatch->size() == 2);

    // Reply cannot be mixed into a batch.
    const auto mixed = parseAiActions(R"J([{"type":"reply","content":"hi"},{"type":"read_file","path":"a"}])J");
    TEST_CHECK(!mixed.has_value());
    TEST_CHECK(contains(mixed.error(), "reply"));

    const auto implicitReply = parseAiActions(R"J([{"content":"hi"}])J");
    TEST_CHECK(!implicitReply.has_value());

    const auto emptyBatch = parseAiActions("[]");
    TEST_CHECK(!emptyBatch.has_value());

    const auto nonObject = parseAiActions(R"J(["ls"])J");
    TEST_CHECK(!nonObject.has_value());

    const auto invalidItem = parseAiActions(R"J([{"type":"read_file","path":"a"},{"type":"nope","path":"b"}])J");
    TEST_CHECK(!invalidItem.has_value());
    TEST_CHECK(contains(invalidItem.error(), "2"));

    std::string tooMany = "[";
    for (std::size_t i = 0; i <= kMaxActionsPerBatch; ++i) {
      if (i != 0) {
        tooMany.push_back(',');
      }
      tooMany += R"J({"type":"list_directory","path":"."})J";
    }
    tooMany.push_back(']');
    const auto overLimit = parseAiActions(tooMany);
    TEST_CHECK(!overLimit.has_value());
    TEST_CHECK(contains(overLimit.error(), std::to_string(kMaxActionsPerBatch)));
  }

  void testPathConfinement() {
    const auto root = std::filesystem::temp_directory_path() / "luciole-ai-confine-test";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / "sub");
    const auto base = root.string();

    TEST_CHECK(luciole::ai::confineAiPath(base, "sub/notes.txt").has_value());
    TEST_CHECK(luciole::ai::confineAiPath(base, "./sub/../ok.txt").has_value());
    TEST_CHECK(!luciole::ai::confineAiPath(base, "../escape.txt").has_value());
    TEST_CHECK(!luciole::ai::confineAiPath(base, "/etc/passwd").has_value());
    TEST_CHECK(!luciole::ai::confineAiPath(base, "sub/../../escape.txt").has_value());

    std::filesystem::create_symlink("/etc", root / "link");
    TEST_CHECK(!luciole::ai::confineAiPath(base, "link/passwd").has_value());

    std::filesystem::remove_all(root);
  }

  void testFileTools() {
    const auto root = std::filesystem::temp_directory_path() / ("luciole-ai-chat-test-" + std::to_string(::getpid()));
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root);

    TEST_CHECK(confineAiPath(root.string(), "sub/file.txt").value() == (root / "sub/file.txt").generic_string());

    const auto path = confineAiPath(root.string(), "notes/hello.txt").value();
    std::filesystem::create_directories(std::filesystem::path(path).parent_path());
    {
      std::ofstream out(path, std::ios::binary);
      out.write("hello world", 11);
    }
    const auto read = readAiFile(path);
    TEST_CHECK(read.ok);
    TEST_CHECK(read.text == "hello world");

    const auto missing = readAiFile(confineAiPath(root.string(), "missing.txt").value());
    TEST_CHECK(!missing.ok);

    const auto binaryPath = confineAiPath(root.string(), "bin.dat").value();
    {
      std::ofstream out(binaryPath, std::ios::binary);
      out.write("ab\0cd", 5);
    }
    const auto binary = readAiFile(binaryPath);
    TEST_CHECK(!binary.ok);

    // Invalid UTF-8 text (for example a legacy encoding) must be rejected, not passed to the model.
    const auto legacyPath = confineAiPath(root.string(), "legacy.txt").value();
    {
      std::ofstream out(legacyPath, std::ios::binary);
      out.write("caf\xe9", 4);
    }
    const auto legacy = readAiFile(legacyPath);
    TEST_CHECK(!legacy.ok);

    // A byte limit that cuts a multi-byte character keeps the valid prefix.
    const auto cjkPath = confineAiPath(root.string(), "cjk.txt").value();
    {
      std::ofstream out(cjkPath, std::ios::binary);
      out.write("你好", 6);
    }
    const auto cutCjk = readAiFile(cjkPath, 4);
    TEST_CHECK(cutCjk.ok);
    TEST_CHECK(cutCjk.text.starts_with("你"));
    TEST_CHECK(!cutCjk.text.contains("好"));
    TEST_CHECK(g_utf8_validate(cutCjk.text.data(), static_cast<gssize>(cutCjk.text.size()), nullptr));

    const auto truncated = readAiFile(path, 5);
    TEST_CHECK(truncated.ok);
    TEST_CHECK(truncated.text.starts_with("hello"));
    TEST_CHECK(truncated.text != "hello world");

    std::filesystem::create_directories(confineAiPath(root.string(), "folder").value());
    {
      // Filenames are arbitrary bytes on Linux; the listing must still be valid UTF-8.
      std::ofstream out((root / std::string("\xff\xfe-name")).string(), std::ios::binary);
      out.write("x", 1);
    }

    const auto listing = listAiDirectory(root.string());
    TEST_CHECK(listing.ok);
    TEST_CHECK(contains(listing.text, "notes/"));
    TEST_CHECK(contains(listing.text, "bin.dat"));
    TEST_CHECK(g_utf8_validate(listing.text.data(), static_cast<gssize>(listing.text.size()), nullptr));

    const auto notDir = listAiDirectory(path);
    TEST_CHECK(!notDir.ok);

    std::filesystem::remove_all(root);
  }

  void testMalformedActionRecovery() {
    // Consecutive action objects without an outer array (observed from a live model reply).
    const auto commaSequence = parseAiActions(
        R"J({"type":"list_directory","path":"."},{"type":"search_files","pattern":"*.log","path":"."},{"type":"search_files","pattern":"*.tmp","path":"."},{"type":"search_files","pattern":"*.bak","path":"."},{"type":"search_files","pattern":"*.swp","path":"."})J"
    );
    TEST_CHECK(commaSequence.has_value() && commaSequence->size() == 5);
    TEST_CHECK((*commaSequence)[0].kind == AiActionKind::ListDirectory);
    TEST_CHECK((*commaSequence)[1].kind == AiActionKind::SearchFiles);
    TEST_CHECK((*commaSequence)[1].pattern == "*.log");
    TEST_CHECK((*commaSequence)[4].pattern == "*.swp");

    // Newline-separated action objects are combined into one batch as well.
    const auto newlineSequence =
        parseAiActions("{\"type\":\"list_directory\",\"path\":\".\"}\n{\"type\":\"read_file\",\"path\":\"a.txt\"}");
    TEST_CHECK(newlineSequence.has_value() && newlineSequence->size() == 2);
    TEST_CHECK((*newlineSequence)[1].kind == AiActionKind::ReadFile);

    // Over-escaped closing quote before the next key (exact payload observed from a live model reply).
    const std::string overEscaped =
        R"J({"type":"run_script","language":"bash","script":"#!/bin/bash\necho \"=== 常见垃圾文件扫描 (跳过 Data/) ===\"\necho \"\"\necho \"--- .cache 目录大小 ---\"\ndu -sh .cache/ 2>/dev/null || echo \"不存在\"\necho \"\"\necho \"--- .npm 缓存 ---\"\ndu -sh .npm/ 2>/dev/null || echo \"不存在\"\necho \"\"\necho \"--- .pip 缓存 ---\"\ndu -sh .pip/ 2>/dev/null || echo \"不存在\"\necho \"\"\necho \"--- .gradle 缓存 ---\"\ndu -sh .gradle/ 2>/dev/null || echo \"不存在\"\necho \"\"\necho \"--- 查找 .log 文件 (排除 Data) ---\"\nfind . -path \"./Data\" -prune -o -name \"*.log\" -print 2>/dev/null\necho \"\"\necho \"--- 查找 .tmp 文件 (排除 Data) ---\"\nfind . -path \"./Data\" -prune -o -name \"*.tmp\" -print 2>/dev/null\necho \"\"\necho \"--- 查找 .bak 文件 (排除 Data) ---\"\nfind . -path \"./Data\" -prune -o -name \"*.bak\" -print 2>/dev/null\necho \"\"\necho \"--- 查找 .swp 文件 (排除 Data) ---\"\nfind . -path \"./Data\" -prune -o -name \"*.swp\" -print 2>/dev/null\necho \"\"\necho \"--- 查找 ~ 结尾的备份文件 (排除 Data) ---\"\nfind . -path \"./Data\" -prune -o -name \"*~\" -print 2>/dev/null\necho \"\"\necho \"--- 大于 100MB 的文件 (排除 Data) ---\"\nfind . -path \"./Data\" -prune -o -type f -size +100M -print 2>/dev/null\",\"explanation":"扫描当前用户主目录下常见的垃圾文件和大缓存目录，明确跳过 Data/ 文件夹","risk":"low"})J";
    const auto recovered = parseAiActions(overEscaped);
    TEST_CHECK(recovered.has_value() && recovered->size() == 1);
    if (recovered && recovered->size() == 1) {
      const auto& action = (*recovered)[0];
      TEST_CHECK(action.kind == AiActionKind::RunScript);
      TEST_CHECK(action.script.language == "bash");
      TEST_CHECK(action.script.explanation == "扫描当前用户主目录下常见的垃圾文件和大缓存目录，明确跳过 Data/ 文件夹");
      TEST_CHECK(action.script.riskLevel == "low");
      TEST_CHECK(action.script.script.starts_with("#!/bin/bash\necho \"=== 常见垃圾文件扫描 (跳过 Data/) ===\"\n"));
      TEST_CHECK(
          action.script.script.contains("find . -path \"./Data\" -prune -o -type f -size +100M -print 2>/dev/null")
      );
      TEST_CHECK(!action.script.script.contains("explanation"));
    }

    // Unescaped double quotes inside a script value are repaired into valid content.
    const auto rawQuotes = parseAiActions(R"J({"type":"run_script","script":"echo "hello" && echo "world""})J");
    TEST_CHECK(rawQuotes.has_value() && rawQuotes->size() == 1);
    TEST_CHECK((*rawQuotes)[0].script.script == "echo \"hello\" && echo \"world\"");

    // Shell commas next to quotes must not terminate the script value early.
    const auto commaQuotes = parseAiActions(R"J({"type":"run_script","script":"echo "a","b" done"})J");
    TEST_CHECK(commaQuotes.has_value() && commaQuotes->size() == 1);
    TEST_CHECK((*commaQuotes)[0].script.script == "echo \"a\",\"b\" done");

    // Whole object whose quotes are all escaped once (as if wrapped in an extra string layer).
    const auto escapedObject = parseAiActions(R"J({\"type\":\"read_file\",\"path\":\"a.txt\"})J");
    TEST_CHECK(escapedObject.has_value() && escapedObject->size() == 1);
    TEST_CHECK((*escapedObject)[0].kind == AiActionKind::ReadFile);
    TEST_CHECK((*escapedObject)[0].path == "a.txt");

    // Raw newlines/tabs inside a string value and trailing commas.
    const auto rawControl =
        parseAiActions("{\"type\":\"run_script\",\"script\":\"line1\nline2\tend\",\"risk\":\"low\",}");
    TEST_CHECK(rawControl.has_value() && rawControl->size() == 1);
    TEST_CHECK((*rawControl)[0].script.script == "line1\nline2\tend");

    // Unknown backslash escapes (regex \d) are preserved instead of failing the whole action.
    const auto badEscape = parseAiActions(R"J({"type":"search_files","query":"\d+","regex":true})J");
    TEST_CHECK(badEscape.has_value() && badEscape->size() == 1);
    TEST_CHECK((*badEscape)[0].query == "\\d+");
    TEST_CHECK((*badEscape)[0].regex);

    // JSON wrapped in a JSON string literal.
    const auto stringified = parseAiActions(R"J("{\"type\":\"reply\",\"content\":\"wrapped\"}")J");
    TEST_CHECK(stringified.has_value() && stringified->size() == 1);
    TEST_CHECK((*stringified)[0].kind == AiActionKind::Reply);
    TEST_CHECK((*stringified)[0].content == "wrapped");

    // Broken action payloads inside a fenced block recover too.
    const auto fencedBroken =
        parseAiActions("```json\n{\"type\":\"run_script\",\"script\":\"echo \"hi\"\",\"risk\":\"low\"}\n```");
    TEST_CHECK(fencedBroken.has_value() && fencedBroken->size() == 1);
    TEST_CHECK((*fencedBroken)[0].script.script == "echo \"hi\"");

    // Single-quoted and unquoted-key JSON-like payloads from models are normalized as well.
    const auto singleQuoted = parseAiActions(R"J({'type':'run_script','script':'echo hi','risk':'low'})J");
    TEST_CHECK(singleQuoted.has_value() && singleQuoted->size() == 1);
    TEST_CHECK((*singleQuoted)[0].kind == AiActionKind::RunScript);
    TEST_CHECK((*singleQuoted)[0].script.script == "echo hi");
    const auto unquotedKeys = parseAiActions(R"J({type:"read_file",path:"a.txt"})J");
    TEST_CHECK(unquotedKeys.has_value() && unquotedKeys->size() == 1);
    TEST_CHECK((*unquotedKeys)[0].kind == AiActionKind::ReadFile);
    TEST_CHECK((*unquotedKeys)[0].path == "a.txt");

    // Apostrophes in surrounding prose must not disturb a double-quoted action.
    const auto proseApostrophe = parseAiActions(R"J(It's here: {"type":"reply","content":"ok"})J");
    TEST_CHECK(proseApostrophe.has_value() && proseApostrophe->size() == 1);
    TEST_CHECK((*proseApostrophe)[0].kind == AiActionKind::Reply);
    TEST_CHECK((*proseApostrophe)[0].content == "ok");

    // Damaged but recognizable action JSON raises an error instead of being echoed as chat text.
    const auto truncated = parseAiActions(R"J({"type":"run_script","script":"echo hi)J");
    TEST_CHECK(!truncated.has_value());
    const auto brokenKey = parseAiActions(R"J({"type":"read_file",,)J");
    TEST_CHECK(!brokenKey.has_value());

    // Ordinary prose (even with braces or quoted words) remains a plain reply.
    const auto prose = parseAiActions("I use {a, b} pairs and \"quoted\" words.");
    TEST_CHECK(prose.has_value() && prose->size() == 1);
    TEST_CHECK((*prose)[0].kind == AiActionKind::Reply);
    TEST_CHECK((*prose)[0].content == "I use {a, b} pairs and \"quoted\" words.");
    const auto namedProse = parseAiActions(R"J(Use { "name": "Bob" } as an example.)J");
    TEST_CHECK(namedProse.has_value() && namedProse->size() == 1);
    TEST_CHECK((*namedProse)[0].kind == AiActionKind::Reply);
  }

  void testParseAndConfinementEdges() {
    const auto nested = parseAiActions(R"J({"type":"reply","content":"obj {\"a\":[1,2]} ok"})J");
    TEST_CHECK(nested.has_value() && nested->size() == 1);
    TEST_CHECK((*nested)[0].content == "obj {\"a\":[1,2]} ok");

    const auto unicode = parseAiActions(R"J({"type":"reply","content":"\u4f60\u597d"})J");
    TEST_CHECK(unicode.has_value() && unicode->size() == 1);
    TEST_CHECK((*unicode)[0].content == "你好");

    const auto untaggedFence = parseAiActions("```\n{\"type\":\"reply\",\"content\":\"plain\"}\n```");
    TEST_CHECK(untaggedFence.has_value() && untaggedFence->size() == 1);
    TEST_CHECK((*untaggedFence)[0].content == "plain");

    const auto preferredFence = parseAiActions(
        "```\n{\"type\":\"reply\",\"content\":\"first\"}\n```\n"
        "```JSON\n{\"type\":\"reply\",\"content\":\"second\"}\n```"
    );
    TEST_CHECK(preferredFence.has_value() && preferredFence->size() == 1);
    TEST_CHECK((*preferredFence)[0].content == "second");

    const auto trimmedPath = parseAiActions(R"J({"type":"read_file","path":"  a b.txt  "})J");
    TEST_CHECK(trimmedPath.has_value() && (*trimmedPath)[0].path == "a b.txt");

    const auto blankPath = parseAiActions(R"J({"type":"write_file","path":"  ","content":"x"})J");
    TEST_CHECK(!blankPath.has_value());

    const auto whitespaceScript = parseAiActions(R"J({"type":"run_script","script":"\t\n"})J");
    TEST_CHECK(!whitespaceScript.has_value());

    const auto listedDefault = parseAiActions(R"J({"type":"list_directory"})J");
    TEST_CHECK(listedDefault.has_value() && (*listedDefault)[0].path == ".");

    const auto riskFallback = parseAiActions(R"J({"type":"run_script","script":"ls","risk":"extreme"})J");
    TEST_CHECK(riskFallback.has_value() && (*riskFallback)[0].script.riskLevel == "medium");

    const auto wrongType = parseAiActions(R"J({"type":"read_file","path":42})J");
    TEST_CHECK(!wrongType.has_value());

    const auto batchWithWrapper =
        parseAiActions(R"J({"actions":[{"type":"list_directory","path":"."},{"type":"delete_file","path":"x"}]})J");
    TEST_CHECK(batchWithWrapper.has_value() && batchWithWrapper->size() == 2);
    const auto badWrapper = parseAiActions(R"J({"actions":[]})J");
    TEST_CHECK(!badWrapper.has_value());
    const auto nonArrayWrapper = parseAiActions(R"J({"actions":"ls"})J");
    TEST_CHECK(!nonArrayWrapper.has_value());

    const auto root =
        std::filesystem::temp_directory_path() / ("luciole-ai-confinement-edges-" + std::to_string(::getpid()));
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / "sub");
    const auto sibling = std::filesystem::path(root.string() + "-sibling");
    std::filesystem::remove_all(sibling);
    std::filesystem::create_directories(sibling);
    const std::string base = root.string();
    const std::string normalizedBase = std::filesystem::weakly_canonical(root).generic_string();

    TEST_CHECK(confineAiPath(base, ".").value() == normalizedBase);
    TEST_CHECK(confineAiPath(base + "/", "sub/../file.txt").has_value());
    TEST_CHECK(confineAiPath(base, (base + "/sub/file.txt").c_str()).has_value());
    TEST_CHECK(!confineAiPath(base, sibling.string() + "/file.txt").has_value());
    TEST_CHECK(
        !confineAiPath(base, "../" + std::filesystem::path(base).filename().string() + "-sibling/file.txt").has_value()
    );
    TEST_CHECK(!confineAiPath(base, "sub/../../outside.txt").has_value());
    TEST_CHECK(!confineAiPath(base, "//etc/passwd").has_value());
    TEST_CHECK(!confineAiPath(base, "/etc/../etc/passwd").has_value());
    TEST_CHECK(luciole::ai::confineAiPath(base, "sub//nested/./x.txt").has_value());
    std::filesystem::remove_all(root);
    std::filesystem::remove_all(sibling);

    // File tool boundaries: empty files, exact byte limits and listing truncation.
    const auto files =
        std::filesystem::temp_directory_path() / ("luciole-ai-tools-edges-" + std::to_string(::getpid()));
    std::filesystem::remove_all(files);
    std::filesystem::create_directories(files);
    const auto emptyPath = confineAiPath(files.string(), "empty.txt").value();
    {
      std::ofstream out(emptyPath, std::ios::binary);
    }
    const auto emptyRead = readAiFile(emptyPath);
    TEST_CHECK(emptyRead.ok && emptyRead.text.empty());
    const auto dirRead = readAiFile(files.string());
    TEST_CHECK(!dirRead.ok);

    const auto linePath = confineAiPath(files.string(), "line.txt").value();
    {
      std::ofstream out(linePath, std::ios::binary);
      out.write("abc", 3);
    }
    const auto exact = readAiFile(linePath, 3);
    TEST_CHECK(exact.ok && exact.text == "abc");
    const auto truncated = readAiFile(linePath, 2);
    TEST_CHECK(truncated.ok && truncated.text.starts_with("ab"));
    TEST_CHECK(truncated.text != "ab");
    const auto zeroLimit = readAiFile(linePath, 0);
    TEST_CHECK(zeroLimit.ok && zeroLimit.text.starts_with('\n'));

    for (const char* name : {"b.txt", "c.txt", "a.txt"}) {
      std::ofstream out((files / name).string(), std::ios::binary);
      out.write("x", 1);
    }
    const auto twoEntries = listAiDirectory(files.string(), 2);
    TEST_CHECK(twoEntries.ok);
    TEST_CHECK(twoEntries.text.starts_with("a.txt\nb.txt\n"));
    TEST_CHECK(twoEntries.text.contains(i18n::tr("ai.tool.list-truncated", "shown", 2L, "total", 5L, "offset", 2L)));
    TEST_CHECK(!twoEntries.text.contains("c.txt"));
    const auto secondPage = listAiDirectory(files.string(), 2, 2);
    TEST_CHECK(secondPage.ok);
    TEST_CHECK(secondPage.text.starts_with("c.txt"));
    TEST_CHECK(!secondPage.text.contains("a.txt"));
    const auto allEntries = listAiDirectory(files.string(), 5);
    TEST_CHECK(allEntries.ok && allEntries.text.contains("c.txt"));
    TEST_CHECK(!allEntries.text.contains("showing"));
    TEST_CHECK(!listAiDirectory((files / "missing").string()).ok);
    std::filesystem::remove_all(files);
  }
} // namespace

int main() {
  try {
    testParseSingleActions();
    testMalformedActionRecovery();
    testExtendedActions();
    testParseBatches();
    testPathConfinement();
    testFileTools();
    testPaginationAndSearch();
    testParseAndConfinementEdges();
    std::println("ai chat checks passed");
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "ai chat test: {}", error.what());
    return 1;
  }
}
