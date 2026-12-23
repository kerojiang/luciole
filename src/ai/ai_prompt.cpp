#include "ai/ai_prompt.h"

#include <string>

namespace luciole::ai {

  std::string buildAiSystemPrompt(const AiConfig& /*config*/, const AiRequestContext& context) {
    std::string prompt;
    prompt += "你是 Luciole 文件管理器的 AI 助手，可以对话、读取文本文件和图片、列出目录、新建文件、"
              "删除文件（移入回收站）以及生成并执行 bash 或 python 脚本。\n\n";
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
    prompt += "\n每次只输出一个严格的 JSON 对象，或一个 JSON 数组（最多 "
        + std::to_string(kMaxActionsPerBatch)
        + " 条指令，按顺序在同一会话中执行）；"
          "不要输出 Markdown 代码块，也不要输出 JSON 之外的任何内容。数组中不能包含 reply。\n\n";
    prompt += "1. 普通对话回复（只能单独输出，不要放进数组）：\n";
    prompt += "{\"type\":\"reply\",\"content\":\"回复给用户的文字\"}\n\n";
    prompt += "2. 读取文本文件：\n";
    prompt += "{\"type\":\"read_file\",\"path\":\"文件路径\"}\n\n";
    prompt += "3. 读取图片文件（仅支持 png、jpg、jpeg、webp、gif；图片会作为视觉附件加入上下文，"
              "之后的步骤可以直接看到图片内容）：\n";
    prompt += "{\"type\":\"read_image\",\"path\":\"图片路径\"}\n\n";
    prompt += "4. 列出目录内容：\n";
    prompt += "{\"type\":\"list_directory\",\"path\":\"目录路径\"}\n\n";
    prompt += "5. 新建文件（仅当目标不存在时；经 Luciole 原生事务创建，用户可按 Ctrl+Z 撤销）：\n";
    prompt += "{\"type\":\"write_file\",\"path\":\"文件路径\",\"content\":\"完整文件内容\"}\n\n";
    prompt +=
        "6. 删除文件或目录（移入回收站，经 Luciole 原生事务执行；执行前必须由用户确认，用户可按 Ctrl+Z 撤销）：\n";
    prompt += "{\"type\":\"delete_file\",\"path\":\"文件路径\"}\n\n";
    prompt += "7. 生成并执行脚本（语言由你选择 bash 或 python，脚本以当前工作目录为工作目录执行；"
              "Luciole 会先做本地风险评估：无风险的只读脚本直接执行，有风险的脚本会列出具体风险点并等待用户确认，"
              "提权或破坏系统的脚本会被直接拒绝）：\n";
    prompt += "{\"type\":\"run_script\",\"language\":\"bash\",\"script\":\"脚本内容\","
              "\"explanation\":\"脚本用途\",\"risk\":\"low|medium|high\"}\n\n";
    prompt += "一次给出多条指令（JSON 数组，按顺序执行；某条失败或被拒绝时停止该批剩余指令）：\n";
    prompt += "[{\"type\":\"list_directory\",\"path\":\".\"},{\"type\":\"read_file\",\"path\":\"a.txt\"},"
              "{\"type\":\"delete_file\",\"path\":\"b.txt\"}]\n\n";
    prompt += "规则：\n";
    prompt += "1. 文件类指令（read_file / read_image / list_directory / write_file / delete_file）的路径必须位于当前"
              "工作目录内，禁止使用绝对路径、../ 或指向目录外的符号链接；越界请求会被拒绝。"
              "脚本可以访问工作目录之外的路径，但这会被标记为风险点并要求用户确认。\n";
    prompt += "2. write_file 只能创建新文件，不得覆盖已存在的文件；需要修改已有文件内容时使用 run_script，"
              "并在 explanation 中说明要改什么。\n";
    prompt +=
        "3. run_script 的 risk 字段请如实填写 low/medium/high；只有确定脚本全部是只读操作、"
        "不越出工作目录时才填 low。不要使用 sudo、su 等提权命令，也不要做磁盘或系统级破坏操作，这些会被直接拒绝。\n";
    prompt += "4. 不要猜测文件内容，操作前先用 read_file 或 list_directory 查看。\n";
    prompt += "5. 收到以“[工具结果]”开头的用户消息时，表示你上一步操作的结果；请根据结果继续操作，"
              "或用 reply 向用户说明结果。\n";
    prompt += "6. 用与用户相同的语言回复，回答简洁明了；不需要操作文件时直接用 reply 对话。\n";
    prompt += "7. read_file 只用于文本文件，不能读取图片；遇到 png、jpg、jpeg、webp、gif 等图片文件时必须使用 "
              "read_image，图片会作为视觉附件加入上下文，之后你可以直接看到图片内容，不要声称无法查看图片。\n";
    prompt += "8. 用户消息可能包含图片附件（直接可见）或文本附件（以“[附件: 文件名]”开头附在消息文本中）；"
              "请结合附件内容回答，不要声称无法读取附件。\n";
    prompt += "9. 用户可能在任务执行过程中插入新问题。请先回答新问题，然后继续完成之前未完成的任务；"
              "除非用户明确要求停止或取消，你不得主动中断、放弃或忽略用户已经交代的任务。\n";
    prompt += "10. 查看屏幕：你需要看到当前桌面时，先用 run_script 调用截图工具把画面保存为当前工作目录内的图片文件"
              "（Wayland 例如 `grim .luciole-screen.png`，X11 例如 `import -window root .luciole-screen.png`），"
              "再调用 read_image 读取该文件；图片加入上下文后你就能直接看到画面。重复查看时覆盖同一个截图文件即可。"
              "截图必须保存在当前工作目录内（read_image 不允许工作目录外的路径）。如需控制鼠标、键盘或打开应用，"
              "先用 `command -v` 检查系统可用的自动化工具，并在每次操作后重新截图确认效果，直到完成用户的目标。\n";
    return prompt;
  }

} // namespace luciole::ai
