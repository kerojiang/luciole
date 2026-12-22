#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace luciole::ui {

  enum class AiMarkdownBlockKind {
    Paragraph,
    Heading,
    List,
    Quote,
    Code,
    Separator,
  };

  // One display block parsed from an assistant reply. Text for Paragraph/Heading/List/Quote still
  // contains inline Markdown; Code holds literal text (fenced blocks and tables).
  struct AiMarkdownBlock {
    AiMarkdownBlockKind kind = AiMarkdownBlockKind::Paragraph;
    int level = 0;        // Heading level 1..6
    std::string language; // Info string of a fenced code block
    std::string text;
  };

  // Splits a Markdown reply into display blocks: headings, paragraphs, lists, quotes, fenced code and rules.
  std::vector<AiMarkdownBlock> parseAiMarkdown(std::string_view markdown);

  // Converts inline Markdown (code spans, bold, italic, strikethrough, links) to escaped Pango markup.
  std::string inlineMarkdownToMarkup(std::string_view text);

} // namespace luciole::ui
