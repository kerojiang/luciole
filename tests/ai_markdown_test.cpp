#include "test_check.h"
#include "ui/dialogs/ai_markdown.h"

#include <print>
#include <string>
#include <vector>

namespace {
  using luciole::ui::AiMarkdownBlock;
  using luciole::ui::AiMarkdownBlockKind;
  using luciole::ui::inlineMarkdownToMarkup;
  using luciole::ui::parseAiMarkdown;

  bool contains(const std::string& text, std::string_view needle) { return text.contains(needle); }

  void testInlineMarkup() {
    TEST_CHECK(inlineMarkdownToMarkup("plain") == "plain");
    TEST_CHECK(inlineMarkdownToMarkup("a & b < c > d \"e\"") == "a &amp; b &lt; c &gt; d &quot;e&quot;");
    TEST_CHECK(inlineMarkdownToMarkup("**bold**") == "<b>bold</b>");
    TEST_CHECK(inlineMarkdownToMarkup("*italic*") == "<i>italic</i>");
    TEST_CHECK(inlineMarkdownToMarkup("***both***") == "<b><i>both</i></b>");
    TEST_CHECK(inlineMarkdownToMarkup("~~gone~~") == "<s>gone</s>");
    TEST_CHECK(inlineMarkdownToMarkup("`a < b`") == "<tt>a &lt; b</tt>");
    TEST_CHECK(inlineMarkdownToMarkup("[site](https://example.com)") == "<u>site</u>");
    TEST_CHECK(inlineMarkdownToMarkup("[](https://example.com)") == "<u>https://example.com</u>");
    // Unclosed markers and snake_case identifiers stay literal.
    TEST_CHECK(inlineMarkdownToMarkup("**unclosed") == "**unclosed");
    TEST_CHECK(inlineMarkdownToMarkup("file_name_here") == "file_name_here");
    TEST_CHECK(inlineMarkdownToMarkup("a * b") == "a * b");
    // Inline formatting inside bold text is preserved.
    TEST_CHECK(inlineMarkdownToMarkup("**a `b`**") == "<b>a <tt>b</tt></b>");
  }

  void testBlocks() {
    const std::string markdown = "# Title\n"
                                 "\n"
                                 "First line\n"
                                 "second line with **bold**.\n"
                                 "\n"
                                 "- one\n"
                                 "- two\n"
                                 "\n"
                                 "> quoted\n"
                                 "> more\n"
                                 "\n"
                                 "```cpp\n"
                                 "int main() {\n"
                                 "  return 0;\n"
                                 "}\n"
                                 "```\n"
                                 "\n"
                                 "---\n"
                                 "\n"
                                 "| a | b |\n"
                                 "| - | - |\n"
                                 "| 1 | 2 |\n";
    const auto blocks = parseAiMarkdown(markdown);
    TEST_CHECK(blocks.size() == 7);

    TEST_CHECK(blocks[0].kind == AiMarkdownBlockKind::Heading);
    TEST_CHECK(blocks[0].level == 1);
    TEST_CHECK(blocks[0].text == "Title");

    TEST_CHECK(blocks[1].kind == AiMarkdownBlockKind::Paragraph);
    TEST_CHECK(blocks[1].text == "First line\nsecond line with **bold**.");

    TEST_CHECK(blocks[2].kind == AiMarkdownBlockKind::List);
    TEST_CHECK(blocks[2].text == "• one\n• two");

    TEST_CHECK(blocks[3].kind == AiMarkdownBlockKind::Quote);
    TEST_CHECK(blocks[3].text == "quoted\nmore");

    TEST_CHECK(blocks[4].kind == AiMarkdownBlockKind::Code);
    TEST_CHECK(blocks[4].language == "cpp");
    TEST_CHECK(blocks[4].text == "int main() {\n  return 0;\n}");

    TEST_CHECK(blocks[5].kind == AiMarkdownBlockKind::Separator);

    TEST_CHECK(blocks[6].kind == AiMarkdownBlockKind::Code);
    TEST_CHECK(contains(blocks[6].text, "| a | b |"));
  }

  void testEdgeCases() {
    // Unclosed fence still renders its content as a code block.
    const auto unclosed = parseAiMarkdown("```sh\necho hi");
    TEST_CHECK(unclosed.size() == 1);
    TEST_CHECK(unclosed[0].kind == AiMarkdownBlockKind::Code);
    TEST_CHECK(unclosed[0].language == "sh");
    TEST_CHECK(unclosed[0].text == "echo hi");

    // Ordered list markers are preserved.
    const auto ordered = parseAiMarkdown("1. first\n2. second");
    TEST_CHECK(ordered.size() == 1);
    TEST_CHECK(ordered[0].kind == AiMarkdownBlockKind::List);
    TEST_CHECK(ordered[0].text == "1. first\n2. second");

    // CRLF input is normalized.
    const auto crlf = parseAiMarkdown("# A\r\n\r\ntext\r\n");
    TEST_CHECK(crlf.size() == 2);
    TEST_CHECK(crlf[0].text == "A");
    TEST_CHECK(crlf[1].text == "text");

    // Empty input yields no blocks.
    TEST_CHECK(parseAiMarkdown("").empty());
    TEST_CHECK(parseAiMarkdown("\n\n  \n").empty());
  }
} // namespace

int main() {
  try {
    testInlineMarkup();
    testBlocks();
    testEdgeCases();
    std::println("ai markdown checks passed");
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "ai markdown test: {}", error.what());
    return 1;
  }
}
