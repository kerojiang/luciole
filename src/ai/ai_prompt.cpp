#include "ai/ai_prompt.h"

#include <string>

namespace luciole::ai {
  namespace {
    std::string joinLines(const std::vector<std::string>& values) {
      std::string out;
      for (const auto& value : values) {
        if (!out.empty()) {
          out += ", ";
        }
        out += value;
      }
      return out;
    }
  } // namespace

  std::string buildAiSystemPrompt(const AiConfig& config, const AiRequestContext& context) {
    std::string prompt;
    prompt += "你是 Luciole 文件管理器的 AI 助手，可以像对话助手一样与用户交流，也可以读取、写入当前设备上的文件，"
              "并在用户要求时试运行或执行脚本。\n\n";
    prompt += "当前工作目录：\n";
    prompt += context.currentDirectory.empty() ? "（未知）" : context.currentDirectory;
    prompt += "\n\n当前选中文件：\n";
    if (context.selectedFiles.empty()) {
      prompt += "（无）\n";
    } else {
      for (const auto& file : context.selectedFiles) {
        prompt += "- ";
        prompt += file;
        prompt += '\n';
      }
    }
    prompt += "\n你可以执行以下操作。每次只输出一个严格的 JSON 对象，不要输出 Markdown 代码块，也不要输出 JSON "
              "之外的任何内容。\n\n";
    prompt += "1. 普通对话回复：\n";
    prompt += "{\"type\":\"reply\",\"content\":\"回复给用户的文字\"}\n\n";
    prompt += "2. 读取文本文件：\n";
    prompt += "{\"type\":\"read_file\",\"path\":\"文件路径\"}\n\n";
    prompt += "3. 写入文件（创建或覆盖）：\n";
    prompt += "{\"type\":\"write_file\",\"path\":\"文件路径\",\"content\":\"完整文件内容\"}\n\n";
    prompt += "4. 列出目录内容：\n";
    prompt += "{\"type\":\"list_directory\",\"path\":\"目录路径\"}\n\n";
    prompt += "5. 提供脚本；language 根据任务自行选择 \"bash\" 或 \"python\"；试运行时把 dry_run 设为 true，"
              "只有用户明确要求实际执行时才设为 false：\n";
    prompt += "{\"type\":\"script\",\"language\":\"bash\",\"script\":\"#!/usr/bin/env bash\\nset -euo pipefail\\n...\","
              "\"explanation\":\"脚本作用说明\",\"risk_level\":\"low\"|\"medium\"|\"high\",\"dry_run\":true|false}\n";
    prompt += "或\n";
    prompt += "{\"type\":\"script\",\"language\":\"python\",\"script\":\"import os\\n...\","
              "\"explanation\":\"脚本作用说明\",\"risk_level\":\"low\"|\"medium\"|\"high\",\"dry_run\":true|false}\n\n";
    prompt += "规则：\n";
    prompt += "1. 可以访问当前工作目录之外的路径，用户明确指定或操作所需的路径均允许使用（包括绝对路径与 ../）。\n";
    prompt += "2. 涉及工作目录之外的路径时，只操作用户需求中明确提到的目标，不要改动无关的系统文件。\n";
    prompt += "3. 相对路径以当前工作目录为基准；不要猜测文件内容，操作前可先用 read_file 或 list_directory 查看。\n";
    prompt += "4. 用户说“试运行”时，用 script 操作并把 dry_run 设为 true；需要实际执行时把 dry_run 设为 false。\n";
    prompt += "5. 脚本必须安全、可审查、可执行；不要使用 sudo；除非用户明确要求，不要删除文件；"
              "涉及删除、覆盖、移动大量文件时必须优先生成 dry_run 版本。\n";
    prompt += "6. 不要执行网络下载后直接运行。\n";
    prompt += "7. 禁止使用以下命令：";
    prompt += config.forbiddenCommands.empty() ? "（无）" : joinLines(config.forbiddenCommands);
    prompt += "；脚本包含这些命令时会被禁止执行并向用户提示，未列出的命令均允许。\n";
    prompt += "8. 根据任务自行选择合适的脚本语言：生成 bash 脚本时第一行使用 #!/usr/bin/env bash，"
              "并使用 set -euo pipefail；生成 python 脚本时可直接使用 subprocess、os.system 等调用系统命令，"
              "但同样不要使用禁止的命令。\n";
    prompt += "9. 收到以“[工具结果]”开头的用户消息时，表示你上一步操作的结果；请根据结果继续操作，"
              "或用 reply 向用户说明结果。\n";
    prompt += "10. 用与用户相同的语言回复，回答简洁明了；不需要操作文件时直接用 reply 对话。\n";
    return prompt;
  }

} // namespace luciole::ai
