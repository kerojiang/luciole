#include "ai/ai_safety_checker.h"

#include "i18n/i18n.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <optional>
#include <regex>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace luciole::ai {
  namespace {
    std::string lower(std::string value) {
      std::ranges::transform(value, value.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
      return value;
    }

    std::string trim(std::string_view text) {
      while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
        text.remove_prefix(1);
      }
      while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) {
        text.remove_suffix(1);
      }
      return std::string(text);
    }

    bool regexSearch(const std::string& pattern, const std::string& text) {
      try {
        return std::regex_search(text, std::regex(pattern, std::regex::ECMAScript | std::regex::icase));
      } catch (const std::regex_error&) {
        return false;
      }
    }

    void addUnique(std::vector<std::string>& list, std::string value) {
      if (!value.empty() && std::ranges::find(list, value) == list.end()) {
        list.push_back(std::move(value));
      }
    }

    bool isAssignmentWord(const std::string& word);

    // Splits a Bash script into simple-command segments (separators: newline, ;, &&, ||, |, &, subshells).
    std::vector<std::vector<std::string>> splitBashSegments(const std::string& script) {
      std::vector<std::vector<std::string>> segments;
      std::vector<std::string> current;
      std::string word;
      bool inWord = false;
      const auto flushWord = [&] {
        if (inWord) {
          current.push_back(word);
          word.clear();
          inWord = false;
        }
      };
      const auto flushSegment = [&] {
        flushWord();
        if (!current.empty()) {
          segments.push_back(std::move(current));
          current.clear();
        }
      };
      for (std::size_t i = 0; i < script.size(); ++i) {
        const char c = script[i];
        if (c == '#'
            && !inWord
            && (i == 0
                || std::isspace(static_cast<unsigned char>(script[i - 1]))
                || script[i - 1] == ';'
                || script[i - 1] == '|'
                || script[i - 1] == '&')) {
          while (i < script.size() && script[i] != '\n') {
            ++i;
          }
          flushSegment();
          continue;
        }
        if (c == '\'') {
          inWord = true;
          for (++i; i < script.size() && script[i] != '\''; ++i) {
            word.push_back(script[i]);
          }
          continue;
        }
        if (c == '"') {
          inWord = true;
          bool escaped = false;
          for (++i; i < script.size(); ++i) {
            const char q = script[i];
            if (escaped) {
              word.push_back(q);
              escaped = false;
            } else if (q == '\\') {
              escaped = true;
            } else if (q == '"') {
              break;
            } else {
              word.push_back(q);
            }
          }
          continue;
        }
        if (c == '\\' && i + 1 < script.size()) {
          inWord = true;
          word.push_back(script[++i]);
          continue;
        }
        if (std::isspace(static_cast<unsigned char>(c))) {
          flushWord();
          if (c == '\n') {
            flushSegment();
          }
          continue;
        }
        // A ">&2" / "2>&1" redirection belongs to the current command, not a separator.
        if (c == '&' && !word.empty() && word.back() == '>') {
          word.push_back(c);
          inWord = true;
          continue;
        }
        if (c == '(' && inWord && !word.empty()) {
          if (i + 1 < script.size() && script[i + 1] == ')') {
            // Function definition "name() {": the name is not a command; the body is parsed on its own lines.
            word.clear();
            inWord = false;
            ++i;
            continue;
          }
          if (word.back() == '=' && isAssignmentWord(word)) {
            // Array assignment "name=( ... )": inspect the elements as echo arguments so globs are not mistaken
            // for commands while command substitutions and backticks inside are still extracted.
            std::size_t close = i + 1;
            int depth = 1;
            bool singleQ = false;
            bool doubleQ = false;
            bool escaped = false;
            for (; close < script.size() && depth > 0; ++close) {
              const char q = script[close];
              if (escaped) {
                escaped = false;
                continue;
              }
              if (q == '\\' && !singleQ) {
                escaped = true;
                continue;
              }
              if (q == '\'' && !doubleQ) {
                singleQ = !singleQ;
                continue;
              }
              if (q == '"' && !singleQ) {
                doubleQ = !doubleQ;
                continue;
              }
              if (singleQ || doubleQ) {
                continue;
              }
              if (q == '(') {
                ++depth;
              } else if (q == ')') {
                --depth;
              }
            }
            if (depth == 0) {
              const std::size_t closeIndex = close - 1;
              const std::string inner = script.substr(i + 1, closeIndex - (i + 1));
              flushSegment();
              auto nested = splitBashSegments("echo " + inner);
              for (auto& segment : nested) {
                segments.push_back(std::move(segment));
              }
              i = closeIndex;
              continue;
            }
          }
        }
        if (c == ';' || c == '|' || c == '&' || c == '(' || c == ')' || c == '`') {
          flushSegment();
          if ((c == '|' || c == '&') && i + 1 < script.size() && script[i + 1] == c) {
            ++i;
          }
          continue;
        }
        word.push_back(c);
        inWord = true;
      }
      flushSegment();
      return segments;
    }

    bool isAssignmentWord(const std::string& word) {
      const auto eq = word.find('=');
      if (eq == std::string::npos || eq == 0) {
        return false;
      }
      if (!std::isalpha(static_cast<unsigned char>(word[0])) && word[0] != '_') {
        return false;
      }
      for (std::size_t i = 1; i < eq; ++i) {
        const char c = word[i];
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_') {
          return false;
        }
      }
      return true;
    }

    bool isRedirectionWord(const std::string& word) {
      std::size_t i = 0;
      while (i < word.size() && std::isdigit(static_cast<unsigned char>(word[i]))) {
        ++i;
      }
      if (i < word.size() && (word[i] == '>' || word[i] == '<')) {
        return true;
      }
      return word == "&>" || word == "&>>";
    }

    std::vector<std::string> extractBashCommands(const std::string& script) {
      static const std::unordered_set<std::string> keywords{
          "if",   "then", "elif",   "else",     "fi",   "while",  "until", "do", "done", "for", "in",
          "case", "esac", "select", "function", "time", "coproc", "{",     "}",  "!",    "]]",
      };
      static const std::unordered_set<std::string> skipRemainder{"for", "case", "select", "function", "in"};
      // Functions defined in the script itself may be called like builtins: "name() {" or "function name {".
      std::unordered_set<std::string> definedFunctions;
      try {
        const std::regex definition(R"((?:^|[\s;|&])(?:function\s+)?([A-Za-z_][A-Za-z0-9_]*)\s*\(\s*\)\s*\{)");
        for (std::sregex_iterator it(script.begin(), script.end(), definition), end; it != end; ++it) {
          definedFunctions.insert((*it)[1].str());
        }
      } catch (const std::regex_error&) {
      }
      std::vector<std::string> commands;
      for (const auto& segment : splitBashSegments(script)) {
        for (const auto& token : segment) {
          if (token.empty() || isAssignmentWord(token) || isRedirectionWord(token)) {
            continue;
          }
          if (skipRemainder.contains(token)) {
            break;
          }
          if (keywords.contains(token)) {
            continue;
          }
          if (!definedFunctions.contains(token)) {
            commands.push_back(token);
          }
          break;
        }
      }
      return commands;
    }

    bool isShellInterpreter(const std::string& baseLower) {
      return baseLower == "sh" || baseLower == "bash" || baseLower == "dash" || baseLower == "zsh";
    }

    std::string joinWords(const std::vector<std::string>& tokens, std::size_t from) {
      std::string out;
      for (std::size_t i = from; i < tokens.size(); ++i) {
        if (!out.empty()) {
          out.push_back(' ');
        }
        out += tokens[i];
      }
      return out;
    }

    // 返回一个 Bash 片段中实际作为命令的 token 下标（跳过变量赋值、重定向与 shell 关键字）。
    std::size_t commandTokenIndex(const std::vector<std::string>& segment) {
      static const std::unordered_set<std::string> keywords{
          "if",   "then", "elif",   "else",     "fi",   "while",  "until", "do", "done", "for", "in",
          "case", "esac", "select", "function", "time", "coproc", "{",     "}",  "!",    "]]",
      };
      static const std::unordered_set<std::string> skipRemainder{"for", "case", "select", "function", "in"};
      std::size_t index = 0;
      while (index < segment.size()) {
        const std::string& token = segment[index];
        if (token.empty() || isAssignmentWord(token) || isRedirectionWord(token)) {
          ++index;
          continue;
        }
        if (skipRemainder.contains(token)) {
          return segment.size();
        }
        if (keywords.contains(token)) {
          ++index;
          continue;
        }
        return index;
      }
      return segment.size();
    }

    // 收集一段 shell 命令文本中实际执行的命令：包括 sh/bash -c 内嵌命令，
    // 以及 env/nohup/timeout/xargs/eval 等包装命令后真正执行的命令。
    void collectShellCommands(
        const std::string& text, std::vector<std::string>& out, int depth = 0,
        std::vector<std::string>* payloads = nullptr
    ) {
      if (depth > 4) {
        return;
      }
      const auto recurse = [&](const std::string& payload) {
        if (payload.empty()) {
          return;
        }
        if (payloads != nullptr && std::ranges::find(*payloads, payload) == payloads->end()) {
          payloads->push_back(payload);
        }
        collectShellCommands(payload, out, depth + 1, payloads);
      };
      for (const auto& command : extractBashCommands(text)) {
        out.push_back(command);
        const std::string base = lower(std::filesystem::path(command).filename().string());
        if (!isShellInterpreter(base)) {
          continue;
        }
        for (const auto& segment : splitBashSegments(text)) {
          const std::size_t index = commandTokenIndex(segment);
          if (index >= segment.size()
              || !isShellInterpreter(lower(std::filesystem::path(segment[index]).filename().string()))) {
            continue;
          }
          for (std::size_t i = index + 1; i + 1 < segment.size(); ++i) {
            const std::string& option = segment[i];
            if (!option.empty() && option.front() != '-') {
              break;
            }
            const bool commandOption = option == "-c"
                || (option.size() >= 2 && option.front() == '-' && option[1] != '-' && option.contains('c'));
            if (commandOption) {
              recurse(segment[i + 1]);
              break;
            }
          }
        }
      }
      for (const auto& segment : splitBashSegments(text)) {
        const std::size_t index = commandTokenIndex(segment);
        if (index >= segment.size()) {
          continue;
        }
        const std::string base = lower(std::filesystem::path(segment[index]).filename().string());
        if (base == "eval") {
          if (index + 1 < segment.size()) {
            recurse(joinWords(segment, index + 1));
          }
          continue;
        }
        std::size_t commandIndex = segment.size();
        if (base == "env") {
          std::size_t i = index + 1;
          while (i < segment.size()) {
            const std::string& token = segment[i];
            if (token == "-u"
                || token == "--unset"
                || token == "-C"
                || token == "--chdir"
                || token == "-S"
                || token == "--split-string") {
              i += 2;
              continue;
            }
            if (!token.empty() && token.front() == '-') {
              ++i;
              continue;
            }
            if (isAssignmentWord(token)) {
              ++i;
              continue;
            }
            break;
          }
          commandIndex = i;
        } else if (base == "timeout") {
          std::size_t i = index + 1;
          while (i < segment.size()) {
            const std::string& token = segment[i];
            if (token == "-s" || token == "--signal" || token == "-k" || token == "--kill-after") {
              i += 2;
              continue;
            }
            if (!token.empty() && token.front() == '-') {
              ++i;
              continue;
            }
            break;
          }
          commandIndex = i + 1; // 跳过时长参数
        } else if (base == "xargs") {
          static const std::unordered_set<std::string> withValue{
              "-n",        "-N",          "-P",          "-I",          "-L",         "-s",
              "-d",        "-E",          "-a",          "-R",          "--max-args", "--max-procs",
              "--replace", "--max-lines", "--max-chars", "--delimiter", "--eof",      "--arg-file",
          };
          std::size_t i = index + 1;
          while (i < segment.size()) {
            const std::string& token = segment[i];
            if (token == "--") {
              ++i;
              break;
            }
            if (!token.empty() && token.front() == '-') {
              i += withValue.contains(token) ? 2 : 1;
              continue;
            }
            break;
          }
          commandIndex = i;
        } else if (
            base == "nohup"
            || base == "command"
            || base == "exec"
            || base == "builtin"
            || base == "setsid"
            || base == "stdbuf"
            || base == "watch"
            || base == "nice"
            || base == "ionice"
        ) {
          std::unordered_set<std::string> withValue;
          if (base == "exec") {
            withValue = {"-a"};
          } else if (base == "stdbuf") {
            withValue = {"-i", "-o", "-e", "--input", "--output", "--error"};
          } else if (base == "watch") {
            withValue = {"-n", "--interval"};
          } else if (base == "nice") {
            withValue = {"-n", "--adjustment"};
          } else if (base == "ionice") {
            withValue = {"-c", "--class", "-n", "--classdata", "-p", "--pid", "-P", "--pgid", "-u", "--uid"};
          }
          std::size_t i = index + 1;
          while (i < segment.size()) {
            const std::string& token = segment[i];
            if (token == "--") {
              ++i;
              break;
            }
            if (!token.empty() && token.front() == '-' && token != "-") {
              i += withValue.contains(token) ? 2 : 1;
              continue;
            }
            break;
          }
          commandIndex = i;
        }
        if (commandIndex < segment.size()) {
          recurse(joinWords(segment, commandIndex));
        }
      }
    }

    struct PythonStringLiteral {
      std::string value;
      std::size_t end = 0;
    };

    // 读取从 position 处（必须为引号）开始的 Python 字符串字面量。
    std::optional<PythonStringLiteral> readPythonString(const std::string& text, std::size_t position) {
      if (position >= text.size() || (text[position] != '\'' && text[position] != '"')) {
        return std::nullopt;
      }
      const char quote = text[position];
      const bool triple = position + 2 < text.size() && text[position + 1] == quote && text[position + 2] == quote;
      std::size_t index = position + (triple ? 3 : 1);
      std::string value;
      while (index < text.size()) {
        if (triple) {
          if (index + 2 < text.size() && text[index] == quote && text[index + 1] == quote && text[index + 2] == quote) {
            return PythonStringLiteral{std::move(value), index + 3};
          }
        } else if (text[index] == quote) {
          return PythonStringLiteral{std::move(value), index + 1};
        } else if (text[index] == '\n' || text[index] == '\r') {
          return std::nullopt;
        }
        if (text[index] == '\\' && index + 1 < text.size()) {
          const char escaped = text[index + 1];
          switch (escaped) {
          case 'n':
            value.push_back('\n');
            break;
          case 't':
            value.push_back('\t');
            break;
          case 'r':
            value.push_back('\r');
            break;
          case '\\':
            value.push_back('\\');
            break;
          case '\'':
            value.push_back('\'');
            break;
          case '"':
            value.push_back('"');
            break;
          default:
            value.push_back(escaped);
            break;
          }
          index += 2;
          continue;
        }
        value.push_back(text[index]);
        ++index;
      }
      return std::nullopt;
    }

    // 返回 openParen 指向的左括号所对应的括号内部文本。
    std::optional<std::string> callArguments(const std::string& script, std::size_t openParen) {
      int depth = 0;
      char quote = 0;
      bool triple = false;
      for (std::size_t index = openParen; index < script.size(); ++index) {
        const char c = script[index];
        if (quote != 0) {
          if (c == '\\' && index + 1 < script.size()) {
            ++index;
            continue;
          }
          if (triple) {
            if (c == quote && index + 2 < script.size() && script[index + 1] == quote && script[index + 2] == quote) {
              quote = 0;
              index += 2;
            }
          } else if (c == quote) {
            quote = 0;
          }
          continue;
        }
        if (c == '#') {
          while (index < script.size() && script[index] != '\n') {
            ++index;
          }
          continue;
        }
        if (c == '\'' || c == '"') {
          quote = c;
          triple = index + 2 < script.size() && script[index + 1] == c && script[index + 2] == c;
          if (triple) {
            index += 2;
          }
          continue;
        }
        if (c == '(' || c == '[' || c == '{') {
          ++depth;
        } else if (c == ')' || c == ']' || c == '}') {
          --depth;
          if (depth == 0) {
            return script.substr(openParen + 1, index - openParen - 1);
          }
        }
      }
      return std::nullopt;
    }

    std::vector<std::string> splitPythonCallArgs(const std::string& args) {
      std::vector<std::string> parts;
      std::string current;
      int depth = 0;
      char quote = 0;
      bool triple = false;
      for (std::size_t index = 0; index < args.size(); ++index) {
        const char c = args[index];
        if (quote != 0) {
          current.push_back(c);
          if (c == '\\' && index + 1 < args.size()) {
            current.push_back(args[++index]);
            continue;
          }
          if (triple) {
            if (c == quote && index + 2 < args.size() && args[index + 1] == quote && args[index + 2] == quote) {
              current.push_back(args[index + 1]);
              current.push_back(args[index + 2]);
              index += 2;
              quote = 0;
            }
          } else if (c == quote) {
            quote = 0;
          }
          continue;
        }
        if (c == '\'' || c == '"') {
          quote = c;
          triple = index + 2 < args.size() && args[index + 1] == c && args[index + 2] == c;
          current.push_back(c);
          if (triple) {
            current.push_back(args[++index]);
            current.push_back(args[++index]);
          }
          continue;
        }
        if (c == '(' || c == '[' || c == '{') {
          ++depth;
        } else if (c == ')' || c == ']' || c == '}') {
          --depth;
        }
        if (c == ',' && depth == 0) {
          parts.push_back(trim(current));
          current.clear();
          continue;
        }
        current.push_back(c);
      }
      parts.push_back(trim(current));
      return parts;
    }

    // 从 Python 执行调用的一个参数中提取命令：字符串字面量（shell 命令）或列表/元组首项（可执行文件）。
    void collectPythonArgumentCommands(std::string arg, std::vector<std::string>& out) {
      arg = trim(arg);
      const auto eq = arg.find('=');
      if (eq != std::string::npos && eq > 0 && eq < 24) {
        bool identifier = true;
        for (std::size_t i = 0; i < eq; ++i) {
          const auto c = static_cast<unsigned char>(arg[i]);
          if (!std::isalnum(c) && c != '_') {
            identifier = false;
            break;
          }
        }
        if (identifier) {
          arg = trim(arg.substr(eq + 1));
        }
      }
      if (arg.empty()) {
        return;
      }
      std::size_t start = 0;
      while (start < arg.size() && start < 2 && std::isalpha(static_cast<unsigned char>(arg[start]))) {
        ++start;
      }
      if (start < arg.size() && (arg[start] == '\'' || arg[start] == '"')) {
        if (const auto literal = readPythonString(arg, start)) {
          collectShellCommands(literal->value, out);
        }
        return;
      }
      if (arg.front() == '[' || arg.front() == '(') {
        for (std::size_t index = 1; index < arg.size(); ++index) {
          const char c = arg[index];
          if (c == '"' || c == '\'') {
            if (const auto literal = readPythonString(arg, index)) {
              collectShellCommands(literal->value, out);
            }
            return;
          }
          if (c == ']' || c == ')') {
            return;
          }
        }
      }
    }

    // 把 Python 字符串与注释内容替换为空格（保留长度与换行），避免在文本里误匹配执行调用。
    std::string maskPythonStringsAndComments(const std::string& script) {
      std::string masked = script;
      const auto blank = [&](std::size_t from, std::size_t to) {
        for (std::size_t i = from; i < to && i < masked.size(); ++i) {
          if (masked[i] != '\n') {
            masked[i] = ' ';
          }
        }
      };
      for (std::size_t index = 0; index < script.size(); ++index) {
        const char c = script[index];
        if (c == '#') {
          std::size_t end = index;
          while (end < script.size() && script[end] != '\n') {
            ++end;
          }
          blank(index, end);
          index = end;
          continue;
        }
        if (c == '\'' || c == '"') {
          const bool triple = index + 2 < script.size() && script[index + 1] == c && script[index + 2] == c;
          std::size_t end = index + (triple ? 3 : 1);
          while (end < script.size()) {
            if (script[end] == '\\' && end + 1 < script.size()) {
              end += 2;
              continue;
            }
            if (triple) {
              if (script[end] == c && end + 2 < script.size() && script[end + 1] == c && script[end + 2] == c) {
                end += 3;
                break;
              }
            } else if (script[end] == c) {
              ++end;
              break;
            } else if (script[end] == '\n') {
              break;
            }
            ++end;
          }
          blank(index, end);
          index = end - 1;
        }
      }
      return masked;
    }

    // 从 Python 脚本中提取通过 subprocess/os.system/os.exec*/os.spawn*/pty.spawn 等执行的外部命令。
    std::vector<std::string> extractPythonCommands(const std::string& script) {
      std::vector<std::string> commands;
      static const std::regex callPattern(
          R"((?:^|[^A-Za-z0-9_.])((?:subprocess\.(?:run|call|check_call|check_output|Popen|getoutput|getstatusoutput))|(?:os\.(?:system|popen|exec[a-z]*|spawn[a-z]*))|(?:pty\.spawn)|(?:asyncio\.create_subprocess_(?:exec|shell))|(?:commands\.(?:getoutput|getstatusoutput)))\s*\()"
      );
      const std::string masked = maskPythonStringsAndComments(script);
      for (std::sregex_iterator it(masked.begin(), masked.end(), callPattern), end; it != end; ++it) {
        const std::string function = (*it)[1].str();
        const auto openParen = static_cast<std::size_t>(it->position(0) + it->length(0) - 1);
        const auto args = callArguments(script, openParen);
        if (!args) {
          continue;
        }
        const auto parts = splitPythonCallArgs(*args);
        std::size_t index = 0;
        if (function.starts_with("os.spawn") && parts.size() > 1) {
          index = 1;
        }
        if (index < parts.size()) {
          collectPythonArgumentCommands(parts[index], commands);
        }
      }
      return commands;
    }

    bool hasWriteRedirection(const std::string& script) {
      bool single = false;
      bool dbl = false;
      bool escaped = false;
      for (std::size_t i = 0; i < script.size(); ++i) {
        const char c = script[i];
        if (escaped) {
          escaped = false;
          continue;
        }
        if (c == '\\' && !single) {
          escaped = true;
          continue;
        }
        if (c == '\'' && !dbl) {
          single = !single;
          continue;
        }
        if (c == '"' && !single) {
          dbl = !dbl;
          continue;
        }
        if (single || dbl) {
          continue;
        }
        if (c == '#') {
          while (i < script.size() && script[i] != '\n') {
            ++i;
          }
          continue;
        }
        if (c == '>' && i > 0 && script[i - 1] == '-') {
          continue;
        }
        if (c == '>') {
          if (i + 1 < script.size() && script[i + 1] == '&') {
            ++i;
            continue;
          }
          if (i > 0 && script[i - 1] == '&') {
            return true;
          }
          return true;
        }
      }
      return false;
    }

    bool isBlockedCommand(const std::string& baseLower, const AiSafetyConfig& safety) {
      for (const auto& raw : safety.blockedCommands) {
        std::string entry = lower(raw);
        entry = trim(entry);
        if (entry.empty()) {
          continue;
        }
        if (entry.back() == '*') {
          entry.pop_back();
          if (!entry.empty() && baseLower.starts_with(entry)) {
            return true;
          }
        } else if (baseLower == entry) {
          return true;
        }
      }
      return false;
    }

    bool isNetworkCommand(const std::string& baseLower) {
      static const std::unordered_set<std::string> network{
          "curl", "wget",   "nc",    "ncat",  "netcat", "ssh", "scp",      "sftp",
          "ftp",  "telnet", "rsync", "socat", "ping",   "dig", "nslookup", "host",
      };
      return network.contains(baseLower);
    }

    // Commands that neither modify files nor execute other programs. Only scripts built exclusively from
    // these (with paths inside the working directory and no dynamic shell syntax) can be Safe.
    bool isReadOnlyCommand(const std::string& baseLower) {
      static const std::unordered_set<std::string> allowed{
          "cat",  "head",    "tail",     "ls",        "pwd",       "echo",      "printf",    "wc",    "sort",
          "uniq", "grep",    "egrep",    "fgrep",     "rg",        "find",      "stat",      "file",  "du",
          "df",   "tree",    "basename", "dirname",   "realpath",  "readlink",  "which",     "type",  "date",
          "id",   "whoami",  "uname",    "hostname",  "cut",       "tr",        "sed",       "jq",    "diff",
          "cmp",  "md5sum",  "sha1sum",  "sha224sum", "sha256sum", "sha384sum", "sha512sum", "cksum", "nl",
          "tac",  "rev",     "comm",     "join",      "paste",     "expand",    "unexpand",  "fold",  "column",
          "od",   "hexdump", "strings",  "seq",       "yes",       "true",      "false",     "test",  "exit",
          "set",  "shopt",   "export",   "unset",     "cd",        "read",      "sleep",     ":",
      };
      return allowed.contains(baseLower);
    }

    // Replaces shell comments and quoted literals (single-quoted strings, and double-quoted strings without
    // expansions) with spaces so scans of "executable" text ignore documentation and literal messages. The
    // shebang line is a comment.
    std::string bashExecutableText(const std::string& script) {
      std::string out;
      out.reserve(script.size());
      bool single = false;
      bool escaped = false;
      bool wordStart = true;
      for (std::size_t i = 0; i < script.size(); ++i) {
        const char c = script[i];
        if (escaped) {
          out.push_back(single ? ' ' : c);
          escaped = false;
          wordStart = false;
          continue;
        }
        if (c == '\\' && !single) {
          escaped = true;
          out.push_back(' ');
          continue;
        }
        if (c == '\'') {
          single = !single;
          out.push_back(' ');
          wordStart = false;
          continue;
        }
        if (single) {
          out.push_back(c == '\n' ? '\n' : ' ');
          continue;
        }
        if (c == '"') {
          // A double-quoted string is literal text unless it contains an expansion ($ or a backtick).
          std::size_t end = i + 1;
          bool innerEscaped = false;
          bool expands = false;
          for (; end < script.size(); ++end) {
            const char q = script[end];
            if (innerEscaped) {
              innerEscaped = false;
              continue;
            }
            if (q == '\\') {
              innerEscaped = true;
              continue;
            }
            if (q == '"') {
              break;
            }
            if (q == '$' || q == '`') {
              expands = true;
            }
          }
          if (end >= script.size()) {
            out.push_back(c);
            wordStart = false;
            continue;
          }
          if (expands) {
            for (std::size_t j = i; j <= end; ++j) {
              out.push_back(script[j]);
            }
          } else {
            for (std::size_t j = i; j <= end; ++j) {
              out.push_back(script[j] == '\n' ? '\n' : ' ');
            }
          }
          i = end;
          wordStart = false;
          continue;
        }
        if (c == '#' && wordStart) {
          while (i < script.size() && script[i] != '\n') {
            ++i;
          }
          if (i < script.size()) {
            out.push_back('\n');
          }
          wordStart = true;
          continue;
        }
        out.push_back(c);
        wordStart = std::isspace(static_cast<unsigned char>(c)) || c == ';' || c == '|' || c == '&';
      }
      return out;
    }

    bool hasDynamicShellSyntax(const std::string& executable) {
      return executable.contains('$')
          || executable.contains('`')
          || executable.contains('*')
          || executable.contains('?');
    }

    bool hasDangerousPattern(const std::string& script) {
      return regexSearch(
                 R"(\brm\s+(?:(?:-[A-Za-z]+|--[A-Za-z][A-Za-z-]*)\s+)*(?:-[A-Za-z]*[rR][A-Za-z]*|--recursive)\s+(?:(?:-[A-Za-z]+|--[A-Za-z][A-Za-z-]*)\s+)*(?:--no-preserve-root\s+)?(?:/{1,}(?:\s|$|\*|[)'\";|&])|~(?:\s|$|/|[)'\";|&])))",
                 script
             )
          || regexSearch(R"(\(\)\s*\{\s*:\s*\|\s*:\s*&\s*\}\s*;\s*:)", script)
          || regexSearch(R"((?:>\s*|of=)/dev/(?:sd|nvme|mmcblk|hd|vd|disk)[A-Za-z0-9]*)", script)
          || regexSearch(R"(\bchmod\s+(?:-R\s+)?(?:777|666)\s+/(?:\s|$|\*))", script);
    }

    bool bashHasFindActions(const std::string& executable) {
      return regexSearch(
          R"(\bfind\b[^\n;|&]*\s(?:-delete|-exec|-execdir|-ok|-okdir|-fprint|-fprintf|-fls)\b)", executable
      );
    }

    bool bashHasSedInPlace(const std::string& executable) {
      return regexSearch(R"(\bsed\b[^\n;|&]*\s(?:-[A-Za-z]*i[A-Za-z]*\b|--in-place\b))", executable);
    }

    bool pathWithinBase(const std::filesystem::path& base, const std::filesystem::path& candidate) {
      auto basePart = base.begin();
      auto targetPart = candidate.begin();
      for (; basePart != base.end(); ++basePart, ++targetPart) {
        if (targetPart == candidate.end() || *basePart != *targetPart) {
          return false;
        }
      }
      return true;
    }

    void addOutsidePathToken(
        const std::string& token, const std::filesystem::path& base, std::vector<std::string>& outside
    ) {
      if (token.empty() || token.starts_with("/dev/null")) {
        return;
      }
      if (token.starts_with('~')) {
        addUnique(outside, token);
        return;
      }
      if (token.front() == '/') {
        if (!pathWithinBase(base, std::filesystem::path(token).lexically_normal())) {
          addUnique(outside, token);
        }
        return;
      }
      // Relative tokens only matter when they contain a path separator or are a bare "..".
      if (token == "..") {
        addUnique(outside, token);
        return;
      }
      if (!token.contains('/') || token.contains("://") || token.front() == '$') {
        return;
      }
      if (!pathWithinBase(base, (base / std::filesystem::path(token)).lexically_normal())) {
        addUnique(outside, token);
      }
    }

    // Bash path checks use the shell tokenizer so quoted paths keep their meaning while quoted prose
    // (for example an echo argument) is not mistaken for a path.
    void collectBashOutsidePaths(
        const std::string& script, const std::filesystem::path& base, std::vector<std::string>& outside
    ) {
      for (const auto& segment : splitBashSegments(script)) {
        for (const auto& token : segment) {
          std::size_t start = 0;
          while (start < token.size()
                 && (std::isdigit(static_cast<unsigned char>(token[start]))
                     || token[start] == '<'
                     || token[start] == '>'
                     || token[start] == '&')) {
            ++start;
          }
          std::string cleaned = token.substr(start);
          if (!cleaned.empty() && cleaned.front() == '-') {
            if (const auto eq = cleaned.find('='); eq != std::string::npos && eq + 1 < cleaned.size()) {
              cleaned = cleaned.substr(eq + 1);
            }
          }
          while (!cleaned.empty() && (cleaned.front() == '"' || cleaned.front() == '\'')) {
            cleaned.erase(cleaned.begin());
          }
          while (!cleaned.empty() && (cleaned.back() == '"' || cleaned.back() == '\'')) {
            cleaned.pop_back();
          }
          addOutsidePathToken(cleaned, base, outside);
        }
      }
    }

    // Collects path-like tokens that leave `baseDir`: absolute paths outside it, `..` traversal and `~`.
    void collectOutsidePaths(const std::string& text, const std::string& baseDir, std::vector<std::string>& outside) {
      const auto base = std::filesystem::path(baseDir).lexically_normal();
      static const std::regex tokenPattern(R"((?:^|[\s"'=:(,><;|&])([^\s"'`;|&)]+))");
      for (std::sregex_iterator it(text.begin(), text.end(), tokenPattern), end; it != end; ++it) {
        addOutsidePathToken((*it)[1].str(), base, outside);
      }
    }

    void addOutsidePathRisks(ScriptAssessment& result, const std::vector<std::string>& outside) {
      for (std::size_t i = 0; i < outside.size() && i < 3; ++i) {
        addUnique(result.riskPoints, i18n::tr("ai.safety.warning.outside-path", "path", outside[i]));
      }
    }
  } // namespace

  ScriptAssessment
  assessAiScript(const AiScriptResult& script, const std::string& workingDirectory, const AiSafetyConfig& safety) {
    ScriptAssessment result;
    if (script.language != "bash" && script.language != "python") {
      addUnique(result.blockers, i18n::tr("ai.safety.error.unsupported-language", "language", script.language));
      result.level = ScriptRiskLevel::Blocked;
      return result;
    }
    if (trim(script.script).empty()) {
      addUnique(result.blockers, i18n::tr("ai.error.empty-script"));
      result.level = ScriptRiskLevel::Blocked;
      return result;
    }
    // Bash dangerous patterns are checked on executable text so quoted messages and comments cannot trigger
    // them by accident; nested `sh -c` / `eval` payloads are checked too so quoting cannot hide them. Python has
    // no such masking and is scanned as written.
    std::vector<std::string> commands;
    std::vector<std::string> shellPayloads;
    if (script.language == "bash") {
      collectShellCommands(script.script, commands, 0, &shellPayloads);
    } else {
      commands = extractPythonCommands(script.script);
    }
    std::vector<std::string> bashTexts;
    if (script.language == "bash") {
      bashTexts.push_back(bashExecutableText(script.script));
      for (const auto& payload : shellPayloads) {
        std::string masked = bashExecutableText(payload);
        if (std::ranges::find(bashTexts, masked) == bashTexts.end()) {
          bashTexts.push_back(std::move(masked));
        }
      }
    }
    const bool dangerous = script.language == "bash"
        ? std::ranges::any_of(bashTexts, [](const std::string& text) { return hasDangerousPattern(text); })
        : hasDangerousPattern(script.script);
    if (dangerous) {
      addUnique(result.blockers, i18n::tr("ai.safety.error.dangerous"));
    }

    for (const auto& command : commands) {
      const std::string base = lower(std::filesystem::path(command).filename().string());
      if (isBlockedCommand(base, safety)) {
        addUnique(
            result.blockers,
            i18n::tr("ai.safety.error.forbidden", "command", std::filesystem::path(command).filename().string())
        );
      }
    }

    if (result.blockers.empty()) {
      std::error_code ec;
      const auto canonicalBase =
          std::filesystem::weakly_canonical(std::filesystem::absolute(std::filesystem::path(workingDirectory), ec), ec);
      const std::string baseDir = ec ? workingDirectory : canonicalBase.generic_string();
      std::vector<std::string> outside;

      if (script.language == "bash") {
        bool warnMove = false, warnCopy = false, warnDelete = false, warnCreate = false, warnPermission = false;
        for (const auto& command : commands) {
          const std::string base = lower(std::filesystem::path(command).filename().string());
          if (isBlockedCommand(base, safety)) {
            continue;
          }
          if (base == "mv") {
            warnMove = true;
          } else if (base == "cp") {
            warnCopy = true;
          } else if (base == "rm" || base == "rmdir") {
            warnDelete = true;
          } else if (base == "mkdir" || base == "touch" || base == "install" || base == "ln") {
            warnCreate = true;
          } else if (base == "chmod" || base == "chown" || base == "chgrp") {
            warnPermission = true;
          }
          if (isNetworkCommand(base)) {
            addUnique(result.riskPoints, i18n::tr("ai.safety.warning.network"));
          }
          if (!isReadOnlyCommand(base)) {
            addUnique(result.riskPoints, i18n::tr("ai.safety.warning.unknown-command", "command", base));
          }
        }
        if (warnDelete) {
          addUnique(result.riskPoints, i18n::tr("ai.safety.warning.delete"));
        }
        if (warnMove) {
          addUnique(result.riskPoints, i18n::tr("ai.safety.warning.move"));
        }
        if (warnCopy) {
          addUnique(result.riskPoints, i18n::tr("ai.safety.warning.copy"));
        }
        if (warnCreate) {
          addUnique(result.riskPoints, i18n::tr("ai.safety.warning.mkdir"));
        }
        if (warnPermission) {
          addUnique(result.riskPoints, i18n::tr("ai.safety.warning.permission"));
        }
        if (hasWriteRedirection(script.script) || std::ranges::any_of(shellPayloads, [](const std::string& payload) {
              return hasWriteRedirection(payload);
            })) {
          addUnique(result.riskPoints, i18n::tr("ai.safety.warning.write"));
        }
        for (const auto& executable : bashTexts) {
          if (bashHasFindActions(executable)) {
            addUnique(result.riskPoints, i18n::tr("ai.safety.warning.find-actions"));
          }
          if (bashHasSedInPlace(executable)) {
            addUnique(result.riskPoints, i18n::tr("ai.safety.warning.sed-inplace"));
          }
          if (hasDynamicShellSyntax(executable)) {
            addUnique(result.riskPoints, i18n::tr("ai.safety.warning.dynamic"));
          }
        }
        const auto basePath = std::filesystem::path(baseDir);
        collectBashOutsidePaths(script.script, basePath, outside);
        for (const auto& payload : shellPayloads) {
          collectBashOutsidePaths(payload, basePath, outside);
        }
        addOutsidePathRisks(result, outside);
      } else {
        addUnique(result.riskPoints, i18n::tr("ai.safety.warning.python-arbitrary"));
        if (regexSearch(
                R"((\bopen\s*\([^)]*['"](?:w|a|x|r\+|w\+|a\+)[^)]*\)|\.write_(?:text|bytes)\s*\(|\b(shutil\.(?:copy|copy2|copyfile|move|rmtree|copytree)|os\.(?:remove|unlink|rename|replace|mkdir|makedirs|rmdir|removedirs|chmod|chown|symlink|link|truncate))\s*\())",
                script.script
            )) {
          addUnique(result.riskPoints, i18n::tr("ai.safety.warning.write"));
        }
        if (regexSearch(
                R"((\bos\.(?:remove|unlink|rmdir|removedirs)\s*\(|\bshutil\.rmtree\s*\(|\.unlink\s*\())", script.script
            )) {
          addUnique(result.riskPoints, i18n::tr("ai.safety.warning.delete"));
        }
        if (regexSearch(
                R"(\b(?:import|from)\s+(?:socket|urllib|http|requests|ftplib|telnetlib|smtplib|paramiko)\b)",
                script.script
            )) {
          addUnique(result.riskPoints, i18n::tr("ai.safety.warning.network"));
        }
        collectOutsidePaths(script.script, baseDir, outside);
        addOutsidePathRisks(result, outside);
      }

      if (script.riskLevel == "high") {
        addUnique(result.riskPoints, i18n::tr("ai.safety.warning.risk-high"));
      } else if (script.riskLevel == "medium") {
        addUnique(result.riskPoints, i18n::tr("ai.safety.warning.risk-medium"));
      }
    }

    if (!result.blockers.empty()) {
      result.level = ScriptRiskLevel::Blocked;
    } else if (!result.riskPoints.empty()) {
      result.level = ScriptRiskLevel::Risky;
    } else {
      result.level = ScriptRiskLevel::Safe;
    }
    return result;
  }

} // namespace luciole::ai
