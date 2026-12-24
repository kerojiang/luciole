<p align="center">
  <img src="assets/icons/dev.noctalia.luciole.svg" alt="Luciole 图标" width="192" />
</p>

<p align="center">
  <a href="https://github.com/noctalia-dev/luciole/commits">
    <img src="https://img.shields.io/github/last-commit/noctalia-dev/luciole?style=for-the-badge&labelColor=FFF59B&color=FFF59B&logo=git&logoColor=070722&label=commit" alt="最近提交" />
  </a>
  <a href="https://github.com/noctalia-dev/luciole/releases/latest">
    <img src="https://img.shields.io/github/v/release/noctalia-dev/luciole?style=for-the-badge&labelColor=FFF59B&color=FFF59B&logo=github&logoColor=070722&label=release" alt="最新版本" />
  </a>
  <a href="https://github.com/noctalia-dev/luciole/stargazers">
    <img src="https://img.shields.io/github/stars/noctalia-dev/luciole?style=for-the-badge&labelColor=FFF59B&color=FFF59B&logo=github&logoColor=070722" alt="GitHub 星标" />
  </a>
  <a href="https://docs.noctalia.dev/luciole/">
    <img src="https://img.shields.io/badge/docs-FFF59B?style=for-the-badge&logo=gitbook&logoColor=070722&labelColor=FFF59B" alt="文档" />
  </a>
  <a href="https://discord.noctalia.dev">
    <img src="https://img.shields.io/badge/discord-FFF59B?style=for-the-badge&labelColor=FFF59B&logo=discord&logoColor=070722" alt="Discord" />
  </a>
</p>

# Luciole

[中文](README.md) · [English](README.en.md)

一款以流畅为设计目标的原生 Wayland 文件管理器：启动迅速，滚动浏览大型文件夹顺滑，预览从不阻塞窗口。

它提供网格、列表和 Miller 分栏视图，支持标签页、分屏和丰富的文件预览，可运行于任意 Wayland 合成器之上。它还通过 xdg-desktop-portal 为其他应用提供「打开」和「保存」文件选择器。与 [Noctalia](https://github.com/noctalia-dev/noctalia) 和 [Umbriel](https://github.com/noctalia-dev/umbriel) 天然搭配。底层采用 C++23、直接调用 Wayland 与 OpenGL ES，不依赖 Qt 或 GTK。

Luciole plus 基于上游 Luciole 1.3.0，新增集成 AI 助手、SMB 文件夹共享、带主动局域网发现的 FTP/FTPS 与 NFS 网络位置、文档文本预览、窗口内音视频播放以及 RAR 压缩包创建；详见 [Luciole plus 新增功能](#luciole-plus-新增功能)。

<table>
  <tr>
    <td><a href="assets/screenshots/quick-look.png"><img src="assets/screenshots/quick-look.png" alt="快速查看对话框在网格视图上预览壁纸" width="440" /></a></td>
    <td><a href="assets/screenshots/list-grouped.png"><img src="assets/screenshots/list-grouped.png" alt="列表视图中按类型分组的下载目录及预览窗格" width="440" /></a></td>
  </tr>
  <tr>
    <td><a href="assets/screenshots/columns-text-preview.png"><img src="assets/screenshots/columns-text-preview.png" alt="分栏视图中以文本方式预览 Markdown 文件" width="440" /></a></td>
    <td><a href="assets/screenshots/split-view.png"><img src="assets/screenshots/split-view.png" alt="分屏视图：左侧壁纸网格，右侧下载目录列表" width="440" /></a></td>
  </tr>
</table>

## 为什么选择 Luciole？

我们希望文件管理器的响应速度跟得上手的动作：包含数千个文件的文件夹应当打开和滚动都不卡顿，缩略图应当边浏览边填充而不是冻结界面，再开一个窗口也不该等于再启动一个应用。

这决定了 Luciole 的实现方式：

- **GPU 渲染：** 界面直接通过 OpenGL ES 绘制，即使屏幕上有很多缩略图，滚动、缩放和调整窗口大小依然顺滑。
- **不阻塞窗口：** 目录列举、文件操作和缩略图解码都在后台执行，图像解码在沙箱辅助进程中进行。
- **单进程、多窗口：** 所有窗口共享同一个进程，额外打开窗口和标签页的内存开销很小。
- **共享缓存：** 缩略图复用标准的 freedesktop 缓存，因此其他文件管理器中浏览过的文件夹在这里也能立即显示。

同时，它足以胜任日常使用中的压缩包、网络共享和大型照片目录管理，并与 Noctalia 家族保持一致的体验。

要了解项目背后的理念与价值观，请阅读我们的 [ethos](https://noctalia.dev/ethos)。

## 功能特性

- **浏览：** 网格、列表和可选的 Miller 分栏视图，支持标签页、独立窗口、分屏、缩放调节、可排序的详情列，以及网格和列表视图中的按类型/修改时间分组
- **导航与搜索：** 可点击的路径导航条、路径自动补全、递归文件名搜索以及当前文件夹的即时过滤
- **缩略图与预览：** 图片、视频、文本和 PDF 页面预览；DOC、DOCX、ODT 与 EPUB 文档的文本预览；窗口内音视频播放（播放/暂停与进度跳转）；以及文件与媒体元数据
- **文件操作：** 复制、移动、链接、批量重命名、文件夹合并、冲突处理选项、回收站与还原，大多数操作支持[撤销和重做](docs/user/undo-redo.md)
- **压缩包：** 浏览、创建和解压 ZIP、TAR、7z 与 RAR 压缩包，支持分卷 RAR 以及[加密格式](docs/user/archives.md#supported-inputs)的密码输入
- **位置：** 自适应侧边栏，包含共享书签、已挂载磁盘、LUKS 解锁提示和可选的文件夹树
- **网络位置：** 将 SFTP、SMB、FTP/FTPS、WebDAV 和 NFS 目录当作普通文件夹使用，包括 SMB 服务器共享列表、自动发现（WS-Discovery、DNS-SD 以及标准端口的本地子网探测）和服务端重命名、复制、移动
- **文件夹共享：** 通过 Samba usershares 以 SMB 方式共享本地文件夹，支持备注、可写和访客选项
- **AI 助手：** 可选的自绘面板，对接 OpenAI 兼容接口，支持 Markdown 回复、SSE 流式输出、多会话与导出、当前目录与选中项上下文、可撤销的文件操作（新建、编辑、移动、复制、重命名、创建目录、搜索、删除）、文本与图片读取、文档文本附件，以及经风险评估与可选 bubblewrap 沙箱的 Bash/Python 脚本执行
- **文件选择器：** 通过 [portal 后端](docs/user/file-picker.md) 向其他应用提供 Luciole 的「打开」和「保存」对话框
- **桌面集成：** SFTP、SMB、FTP/FTPS、WebDAV 与 NFS 位置、打开方式、终端操作以及[自定义脚本](docs/user/scripts.md)
- **配置：** 内置设置（含 AI 助手）、热重载 TOML、图标主题和可自定义配色

## Luciole plus 新增功能

Luciole plus 基于上游 Luciole 1.3.0（包含 #542 解压冲突修复）。以下改动于 2026-12-22 加入：

- **AI 助手**
  - 新增可选面板，可通过工具栏 AI 按钮或右键菜单中的 **AI Assistant** 条目打开，使用 Luciole 自研 C++ UI 工具包绘制（不依赖 GTK 或 Qt）。
  - 对接 OpenAI 兼容的 `/chat/completions` 接口（例如 OpenAI、OpenRouter 或 Ollama），在 **设置 → AI** 或 `config.toml` 的 `[ai]` / `[ai.safety]` 表中配置；API 密钥保存在 `config.toml` 中，不使用环境变量。
  - 在本地文件夹中工作，以当前目录和选中项为上下文（每次请求前刷新）。模型可以列举目录、搜索文件（文件名通配符与内容关键词）、分页读取文本、读取图片、新建/编辑文件、移动/复制/重命名文件或目录、创建目录、删除文件（移入回收站），以及提出 Bash 或 Python 脚本。文件操作全部通过 Luciole 原生事务栈执行，可按 Ctrl+Z 撤销；`read_image` 会把当前工作目录内的 PNG/JPEG/WebP/GIF 图片作为视觉附件加入上下文，配合 `run_script` 调用截图工具（例如 Wayland 下的 `grim` 或 X11 下的 `import`）即可查看当前桌面画面并按截图结果继续操作。
  - 脚本在运行前经过本地静态风险评估：只读且路径位于工作目录内的脚本直接执行；有风险的脚本列出具体风险点并在 **Require confirmation** 开启时等待显式点击 **Run**/**Cancel** 确认；包含提权或系统破坏操作的脚本直接拒绝。禁用命令列表可在 `[ai.safety]` 的 `blocked_commands` 中配置，支持 `mkfs*` 这样的前缀通配。开启 `sandbox` 时通过 bubblewrap 在只读根文件系统、临时 `/tmp` 和仅可写工作目录的沙箱中运行脚本，缺少 `bwrap` 时自动回退并在输出中提示。
  - 支持 SSE 流式输出与失败重试（已输出部分内容后不重试）；请求前按 `context_budget` 估算 token 并裁剪最早的历史消息，工具调用与结果成组保留。会话按工作目录保存在 `$XDG_CONFIG_HOME/luciole/ai-sessions`，面板可切换、新建、删除和导出为 Markdown。`tool_mode` 可选择 `prompt`（JSON 动作协议）或 `native`（OpenAI tools/function calling）。支持上传图片与文本文件，DOC、DOCX、ODT、EPUB 与 PDF 附件会提取文本（PDF 依赖 `pdftotext`）；输入区的翻译按钮可翻译输入框中的文字或待发送的图片/文件附件，由模型自行判断原文语言并翻译；多步批量操作执行前会先显示执行计划；**设置 → AI** 提供模型连接测试。
  - 回复以 Markdown 渲染：标题、段落、列表、引用、围栏代码块、表格、分隔线、粗体、斜体、删除线、行内代码和链接；长回复自动换行并滚动，不会被截断。
  - 输入法候选窗跟随 AI 面板中的光标位置。
  - 可随时点击「停止」按钮打断正在生成的回复（只有用户点「停止」或取消确认才会放弃未完成的任务）；输入框保持可用，回复期间发送新消息不会等待上一轮结束：模型正在生成回复时会立即并入并一起回答，模型正在执行脚本、写文件或等待确认时会并行先回答新问题，原任务继续执行并在回答后自动接着完成（繁忙时输入框有文字会同时显示「发送」与「停止」按钮）。
- **右键菜单**
  - 将 AI 子菜单替换为直接打开面板的 **AI Assistant** 条目。
  - 当系统具备 Samba usershare 工具时，为本地文件夹新增 **Share This Folder**。
- **文件夹共享（SMB）**
  - 通过 Samba usershares 共享、更新或停止共享本地文件夹，支持共享名、备注、可写和访客选项；自动检测该文件夹已有的共享，仅在 Samba 允许时提供访客访问选项。
- **网络位置与发现**
  - 新增 NFS（`nfs://server/export/path`）、显式 FTPS（`ftps://`，默认端口 21）、隐式 FTPS（`ftpis://`，默认端口 990）以及 `webdav://` / `webdavs://` 别名（对应 `dav://` / `davs://`）。
  - DNS-SD 发现会列出广播的 SMB、SFTP、FTP、FTPS、WebDAV 与 NFS 文件服务；带共享路径的 NFS 广播服务也会显示。
  - 新增本地子网探测，扫描每个活动 IPv4 接口的 /24 网段以发现不主动广播的服务器：SMB 445、FTP 21、SFTP 22（需有 `SSH-` 标识）、WebDAV 80/443（`OPTIONS /` 响应带 `DAV:` 头，含 401/403 响应）以及 NFS 2049（通过 rpcbind/mount 查询导出路径）。仅探测标准端口，非标准端口需直接打开。探测结果与 WS-Discovery、DNS-SD 合并去重，并在关闭「网络」视图时停止。
- **压缩包**
  - 通过 `rar` 命令行创建 RAR 压缩包，支持密码和可选分卷（大小以 KB/MB/GB 指定，输出为 `name.part1.rar`、`name.part2.rar` 等）。
  - 符号链接在 RAR 压缩包中以链接形式保存（`rar -ol`），不再跟随链接。
  - 识别并浏览 RAR `.partN.rar` 分卷集，从 `part1` 开始按顺序读取；`.rar.NNN`、`.rNN` 和 `.sNN` 命名不被视为 RAR 分卷。已知总字节数和条目数时，解压进度会一并显示。
- **预览与媒体**
  - 在原有的纯文本和 PDF 预览之外，新增 DOC、DOCX、ODT 和 EPUB 文档的文本预览。
  - 使用 FFmpeg 解码并通过 PulseAudio 在窗口内播放音视频，支持播放/暂停与进度跳转，直接渲染在预览区域中。
- **安装与集成**
  - 新增 `scripts/install-luciole.sh`，提供 `install`、`uninstall` 和 `status` 命令，以及 `--prefix`、`--binary`、`--no-themes` 选项；将安装的文件、链接和 MIME 关联记录到清单，升级时保留旧记录，卸载时清理遗留空目录，且从不修改 `~/.icons`。
  - 桌面入口使用 `Icon=dev.noctalia.luciole`，使程序坞和应用菜单显示 Luciole 图标。
  - 为新增的网络协议、共享、压缩包和预览更新了协议文档、GVfs 后端要求、翻译和测试。

## 安装与运行

Arch Linux、Fedora、Debian 和 Ubuntu 的软件包、源码编译及 Nix 安装方式，请参见[安装指南](docs/user/installation.md)。签名发布产物位于[发布页面](https://github.com/noctalia-dev/luciole/releases)；[MAINTAINERS.md](MAINTAINERS.md) 列出了可信签名者与签名策略。随后可从应用菜单启动 Luciole，或在终端运行：

```sh
luciole
luciole ~/Downloads
```

对于源码检出，Luciole plus 还提供一个基于前缀的安装辅助脚本：

```sh
./scripts/install-luciole.sh install --prefix /usr/local   # 或 ~/.local（默认）
./scripts/install-luciole.sh status --prefix /usr/local
./scripts/install-luciole.sh uninstall --prefix /usr/local
```

它会安装二进制、两个桌面入口、翻译、字体和图标，设置 `inode/directory` 默认程序并刷新桌面与图标缓存，同时记录所创建的内容以便卸载时清理。使用 `--no-themes` 可跳过图标主题同步，使用 `--binary PATH` 可安装指定的构建产物。如需以发行版方式安装到 `/usr`，请按[安装指南](docs/user/installation.md)所述使用 `meson install -C <builddir>`。

## 配置

按 Ctrl+, 或从主菜单打开设置，改动立即生效。**设置 → AI** 用于配置 AI 助手（启用、多配置与模型、工具协议 prompt/native、上下文预算、连接测试、确认策略、bwrap 沙箱与禁用命令）。手动配置可编辑 `~/.config/luciole/config.toml` 的 `[ai]` 与 `[ai.safety]` 表。[配置指南](docs/user/configuration.md) 涵盖全部首选项。

## 参与贡献

开发构建、代码风格、架构与检查项请参见 [CONTRIBUTING.md](CONTRIBUTING.md)。错误报告和问题请提交到[议题跟踪器](https://github.com/noctalia-dev/luciole/issues)；[Discord](https://discord.noctalia.dev) 用于社区交流，不提供技术支持。

欢迎通过 [Noctalia Translate](https://i18n.noctalia.dev) 贡献翻译。

## 捐赠

欢迎捐赠，但完全出于自愿。

<p>
  <a href="https://www.buymeacoffee.com/noctalia">
    <img src="https://img.shields.io/badge/Buy_Me_a_Coffee-FFF59B?style=for-the-badge&logo=buymeacoffee&logoColor=070722&labelColor=FFF59B" alt="Buy Me a Coffee">
  </a>
  <a href="https://ko-fi.com/noctaliadev">
    <img src="https://img.shields.io/badge/Ko--fi-FFF59B?style=for-the-badge&logo=kofi&logoColor=070722&labelColor=FFF59B" alt="Ko-fi">
  </a>
</p>

## 许可证

MIT 许可证，详情见 [LICENSE](LICENSE)。

## 星标历史

<p align="center">
  <a href="https://noctalia.dev/luciole">
    <img src="https://api.noctalia.dev/stars-animated/luciole" alt="星标历史" />
  </a>
</p>
