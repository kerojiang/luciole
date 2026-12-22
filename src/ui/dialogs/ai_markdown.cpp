#include "ui/dialogs/ai_markdown.h"

#include <cctype>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace luciole::ui {
  namespace {
    std::string_view trimView(std::string_view text) {
      while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
        text.remove_prefix(1);
      }
      while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) {
        text.remove_suffix(1);
      }
      return text;
    }

    std::string_view trimLeft(std::string_view text) {
      while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
        text.remove_prefix(1);
      }
      return text;
    }

    std::string joinLines(const std::vector<std::string>& lines) {
      std::string out;
      for (const auto& line : lines) {
        if (!out.empty()) {
          out.push_back('\n');
        }
        out += line;
      }
      return out;
    }

    void appendEscaped(std::string& out, char c) {
      switch (c) {
      case '&':
        out += "&amp;";
        break;
      case '<':
        out += "&lt;";
        break;
      case '>':
        out += "&gt;";
        break;
      case '"':
        out += "&quot;";
        break;
      default:
        out.push_back(c);
        break;
      }
    }

    std::string escapePango(std::string_view text) {
      std::string out;
      out.reserve(text.size() + 16);
      for (const char c : text) {
        appendEscaped(out, c);
      }
      return out;
    }

    // Finds a closing inline marker, skipping backslash-escaped occurrences.
    std::size_t findMarker(std::string_view text, std::size_t from, std::string_view marker) {
      for (std::size_t pos = from; (pos = text.find(marker, pos)) != std::string_view::npos; pos += marker.size()) {
        std::size_t backslashes = 0;
        for (std::size_t i = pos; i > 0 && text[i - 1] == '\\'; --i) {
          ++backslashes;
        }
        if (backslashes % 2 == 0) {
          return pos;
        }
      }
      return std::string_view::npos;
    }

    std::size_t findSingleAsterisk(std::string_view text, std::size_t from) {
      for (std::size_t pos = from; pos < text.size(); ++pos) {
        if (text[pos] != '*') {
          continue;
        }
        if (pos > 0 && text[pos - 1] == '\\') {
          continue;
        }
        if (pos > 0 && text[pos - 1] == '*') {
          continue;
        }
        if (pos + 1 < text.size() && text[pos + 1] == '*') {
          ++pos;
          continue;
        }
        if (pos > from && std::isspace(static_cast<unsigned char>(text[pos - 1]))) {
          continue;
        }
        return pos;
      }
      return std::string_view::npos;
    }

    std::string inlineToMarkup(std::string_view text, int depth);

    std::string inlinePlainToMarkup(std::string_view text, int depth) {
      std::string out;
      out.reserve(text.size() + 16);
      std::size_t i = 0;
      while (i < text.size()) {
        const char c = text[i];

        // Inline code spans: `code` or ``code with ` inside``.
        if (c == '`') {
          std::size_t run = 1;
          while (i + run < text.size() && text[i + run] == '`') {
            ++run;
          }
          const std::string_view marker = text.substr(i, run);
          const std::size_t close = text.find(marker, i + run);
          out += "<tt>";
          if (close == std::string_view::npos) {
            out += escapePango(text.substr(i + run));
            out += "</tt>";
            break;
          }
          out += escapePango(text.substr(i + run, close - (i + run)));
          out += "</tt>";
          i = close + run;
          continue;
        }

        if (depth < 4) {
          // Bold + italic: ***text*** or ___text___
          if (c == '*' && i + 2 < text.size() && text[i + 1] == '*' && text[i + 2] == '*') {
            const std::size_t close = findMarker(text, i + 3, "***");
            if (close != std::string_view::npos && close > i + 3) {
              out += "<b><i>";
              out += inlineToMarkup(text.substr(i + 3, close - (i + 3)), depth + 1);
              out += "</i></b>";
              i = close + 3;
              continue;
            }
          }
          // Bold: **text**
          if (c == '*' && i + 1 < text.size() && text[i + 1] == '*') {
            const std::size_t close = findMarker(text, i + 2, "**");
            if (close != std::string_view::npos && close > i + 2) {
              out += "<b>";
              out += inlineToMarkup(text.substr(i + 2, close - (i + 2)), depth + 1);
              out += "</b>";
              i = close + 2;
              continue;
            }
          }
          // Bold: __text__ (only at word boundaries so snake_case survives).
          if (c == '_'
              && i + 1 < text.size()
              && text[i + 1] == '_'
              && (i == 0 || !std::isalnum(static_cast<unsigned char>(text[i - 1])))) {
            const std::size_t close = findMarker(text, i + 2, "__");
            if (close != std::string_view::npos
                && close > i + 2
                && (close + 2 >= text.size() || !std::isalnum(static_cast<unsigned char>(text[close + 2])))) {
              out += "<b>";
              out += inlineToMarkup(text.substr(i + 2, close - (i + 2)), depth + 1);
              out += "</b>";
              i = close + 2;
              continue;
            }
          }
          // Italic: *text* (single asterisk, not adjacent to another asterisk or whitespace).
          if (c == '*'
              && i + 1 < text.size()
              && text[i + 1] != '*'
              && !std::isspace(static_cast<unsigned char>(text[i + 1]))
              && (i == 0 || text[i - 1] != '\\')) {
            const std::size_t close = findSingleAsterisk(text, i + 1);
            if (close != std::string_view::npos && close > i + 1) {
              out += "<i>";
              out += inlineToMarkup(text.substr(i + 1, close - (i + 1)), depth + 1);
              out += "</i>";
              i = close + 1;
              continue;
            }
          }
          // Strikethrough: ~~text~~
          if (c == '~' && i + 1 < text.size() && text[i + 1] == '~') {
            const std::size_t close = findMarker(text, i + 2, "~~");
            if (close != std::string_view::npos && close > i + 2) {
              out += "<s>";
              out += inlineToMarkup(text.substr(i + 2, close - (i + 2)), depth + 1);
              out += "</s>";
              i = close + 2;
              continue;
            }
          }
          // Link: [label](url) - show the label underlined (or the url when the label is empty).
          if (c == '[') {
            const std::size_t textEnd = text.find("](", i + 1);
            if (textEnd != std::string_view::npos) {
              const std::size_t urlEnd = text.find(')', textEnd + 2);
              if (urlEnd != std::string_view::npos) {
                const std::string_view label = text.substr(i + 1, textEnd - (i + 1));
                const std::string_view url = text.substr(textEnd + 2, urlEnd - (textEnd + 2));
                if (!url.empty() && url.find_first_of(" \t\n") == std::string_view::npos) {
                  const std::string_view shown = label.empty() ? url : label;
                  out += "<u>";
                  out += inlineToMarkup(shown, depth + 1);
                  out += "</u>";
                  i = urlEnd + 1;
                  continue;
                }
              }
            }
          }
        }

        appendEscaped(out, c);
        ++i;
      }
      return out;
    }

    std::string inlineToMarkup(std::string_view text, int depth) { return inlinePlainToMarkup(text, depth); }

    // Fence marker: ``` or ~~~ (3+), optionally indented up to 3 spaces.
    bool fenceOpening(std::string_view line, char& fenceChar, std::size_t& fenceLength, std::string& info) {
      std::size_t indent = 0;
      while (indent < line.size() && indent < 4 && line[indent] == ' ') {
        ++indent;
      }
      const std::string_view rest = line.substr(indent);
      if (rest.size() < 3 || (rest[0] != '`' && rest[0] != '~')) {
        return false;
      }
      fenceChar = rest[0];
      fenceLength = 0;
      while (fenceLength < rest.size() && rest[fenceLength] == fenceChar) {
        ++fenceLength;
      }
      if (fenceLength < 3) {
        return false;
      }
      info = std::string(trimView(rest.substr(fenceLength)));
      return true;
    }

    bool fenceClosing(std::string_view line, char fenceChar, std::size_t fenceLength) {
      const std::string_view rest = trimLeft(line);
      if (rest.size() < fenceLength) {
        return false;
      }
      std::size_t count = 0;
      while (count < rest.size() && rest[count] == fenceChar) {
        ++count;
      }
      if (count < fenceLength) {
        return false;
      }
      return trimView(rest.substr(count)).empty();
    }

    // "# Heading", "## Heading ##": returns the heading level and its text.
    bool headingLine(std::string_view line, int& level, std::string& text) {
      std::size_t indent = 0;
      while (indent < line.size() && indent < 4 && line[indent] == ' ') {
        ++indent;
      }
      std::string_view rest = line.substr(indent);
      std::size_t hashes = 0;
      while (hashes < rest.size() && rest[hashes] == '#') {
        ++hashes;
      }
      if (hashes == 0 || hashes > 6) {
        return false;
      }
      if (hashes < rest.size() && rest[hashes] != ' ' && rest[hashes] != '\t') {
        return false;
      }
      std::string_view content = trimView(rest.substr(hashes));
      // Drop an optional closing sequence of hashes.
      std::size_t end = content.size();
      while (end > 0 && content[end - 1] == '#') {
        --end;
      }
      if (end < content.size() && (end == 0 || content[end - 1] == ' ' || content[end - 1] == '\t')) {
        content = trimView(content.substr(0, end));
      }
      level = static_cast<int>(hashes);
      text = std::string(content);
      return true;
    }

    bool horizontalRuleLine(std::string_view line) {
      const std::string_view rest = trimView(line);
      if (rest.size() < 3) {
        return false;
      }
      char marker = 0;
      std::size_t count = 0;
      for (const char c : rest) {
        if (c == ' ' || c == '\t') {
          continue;
        }
        if (c != '-' && c != '*' && c != '_') {
          return false;
        }
        if (marker == 0) {
          marker = c;
        } else if (c != marker) {
          return false;
        }
        ++count;
      }
      return count >= 3;
    }

    // Returns the content after "- " / "* " / "+ " (marker), or after "1. " / "1) " (ordered).
    bool listItemLine(std::string_view line, std::string& markerPrefix, std::string_view& content, bool& ordered) {
      std::size_t indent = 0;
      while (indent < line.size() && (line[indent] == ' ' || line[indent] == '\t')) {
        ++indent;
      }
      const std::string_view rest = line.substr(indent);
      if (rest.size() >= 2
          && (rest[0] == '-' || rest[0] == '*' || rest[0] == '+')
          && (rest[1] == ' ' || rest[1] == '\t')) {
        markerPrefix = std::string(line.substr(0, indent)) + "• ";
        content = trimView(rest.substr(2));
        ordered = false;
        return true;
      }
      std::size_t digits = 0;
      while (digits < rest.size() && std::isdigit(static_cast<unsigned char>(rest[digits]))) {
        ++digits;
      }
      if (digits > 0
          && digits < rest.size()
          && (rest[digits] == '.' || rest[digits] == ')')
          && digits + 1 < rest.size()
          && (rest[digits + 1] == ' ' || rest[digits + 1] == '\t')) {
        markerPrefix = std::string(line.substr(0, indent)) + std::string(rest.substr(0, digits)) + ". ";
        content = trimView(rest.substr(digits + 2));
        ordered = true;
        return true;
      }
      return false;
    }
  } // namespace

  std::string inlineMarkdownToMarkup(std::string_view text) { return inlineToMarkup(text, 0); }

  std::vector<AiMarkdownBlock> parseAiMarkdown(std::string_view markdown) {
    std::vector<AiMarkdownBlock> blocks;
    std::vector<std::string> paragraphLines;
    std::vector<std::string> listLines;
    std::vector<std::string> quoteLines;

    const auto flushParagraph = [&] {
      if (paragraphLines.empty()) {
        return;
      }
      AiMarkdownBlock block;
      block.kind = AiMarkdownBlockKind::Paragraph;
      block.text = joinLines(paragraphLines);
      blocks.push_back(std::move(block));
      paragraphLines.clear();
    };
    const auto flushList = [&] {
      if (listLines.empty()) {
        return;
      }
      AiMarkdownBlock block;
      block.kind = AiMarkdownBlockKind::List;
      block.text = joinLines(listLines);
      blocks.push_back(std::move(block));
      listLines.clear();
    };
    const auto flushQuote = [&] {
      if (quoteLines.empty()) {
        return;
      }
      AiMarkdownBlock block;
      block.kind = AiMarkdownBlockKind::Quote;
      block.text = joinLines(quoteLines);
      blocks.push_back(std::move(block));
      quoteLines.clear();
    };
    const auto flushAll = [&] {
      flushParagraph();
      flushList();
      flushQuote();
    };

    std::vector<std::string> lines;
    {
      std::size_t start = 0;
      while (start <= markdown.size()) {
        const std::size_t newline = markdown.find('\n', start);
        std::string_view line =
            newline == std::string_view::npos ? markdown.substr(start) : markdown.substr(start, newline - start);
        if (!line.empty() && line.back() == '\r') {
          line.remove_suffix(1);
        }
        lines.emplace_back(line);
        if (newline == std::string_view::npos) {
          break;
        }
        start = newline + 1;
      }
      if (lines.size() > 1 && lines.back().empty() && !markdown.empty() && markdown.back() == '\n') {
        lines.pop_back();
      }
    }

    for (std::size_t index = 0; index < lines.size(); ++index) {
      const std::string& line = lines[index];

      char fenceChar = 0;
      std::size_t fenceLength = 0;
      std::string fenceInfo;
      if (fenceOpening(line, fenceChar, fenceLength, fenceInfo)) {
        flushAll();
        std::vector<std::string> codeLines;
        while (++index < lines.size()) {
          if (fenceClosing(lines[index], fenceChar, fenceLength)) {
            break;
          }
          codeLines.push_back(lines[index]);
        }
        AiMarkdownBlock block;
        block.kind = AiMarkdownBlockKind::Code;
        block.language = fenceInfo;
        block.text = joinLines(codeLines);
        if (!trimView(block.text).empty()) {
          blocks.push_back(std::move(block));
        }
        continue;
      }

      if (trimView(line).empty()) {
        flushAll();
        continue;
      }

      int headingLevel = 0;
      std::string headingText;
      if (headingLine(line, headingLevel, headingText)) {
        flushAll();
        AiMarkdownBlock block;
        block.kind = AiMarkdownBlockKind::Heading;
        block.level = headingLevel;
        block.text = std::move(headingText);
        blocks.push_back(std::move(block));
        continue;
      }

      if (horizontalRuleLine(line)) {
        flushAll();
        AiMarkdownBlock block;
        block.kind = AiMarkdownBlockKind::Separator;
        blocks.push_back(std::move(block));
        continue;
      }

      // Table rows are rendered as a monospace block so columns stay aligned.
      if (trimLeft(line).starts_with('|')) {
        flushAll();
        std::vector<std::string> tableLines;
        tableLines.push_back(line);
        while (index + 1 < lines.size() && trimLeft(lines[index + 1]).starts_with('|')) {
          ++index;
          tableLines.push_back(lines[index]);
        }
        AiMarkdownBlock block;
        block.kind = AiMarkdownBlockKind::Code;
        block.text = joinLines(tableLines);
        blocks.push_back(std::move(block));
        continue;
      }

      // Blockquote: collect consecutive "> " lines, stripping one quote level.
      {
        std::string_view rest = trimLeft(line);
        if (rest.starts_with('>')) {
          flushParagraph();
          flushList();
          rest.remove_prefix(1);
          if (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) {
            rest.remove_prefix(1);
          }
          quoteLines.emplace_back(rest);
          continue;
        }
      }

      std::string markerPrefix;
      std::string_view listContent;
      bool ordered = false;
      if (listItemLine(line, markerPrefix, listContent, ordered)) {
        (void)ordered;
        flushParagraph();
        flushQuote();
        listLines.push_back(markerPrefix + std::string(listContent));
        continue;
      }

      flushList();
      flushQuote();
      paragraphLines.push_back(line);
    }

    flushAll();
    return blocks;
  }

} // namespace luciole::ui
