<p align="center">
  <img src="assets/icons/dev.noctalia.luciole.svg" alt="Luciole Logo" width="192" />
</p>

<p align="center">
  <a href="https://github.com/noctalia-dev/luciole/commits">
    <img src="https://img.shields.io/github/last-commit/noctalia-dev/luciole?style=for-the-badge&labelColor=FFF59B&color=FFF59B&logo=git&logoColor=070722&label=commit" alt="Last commit" />
  </a>
  <a href="https://github.com/noctalia-dev/luciole/releases/latest">
    <img src="https://img.shields.io/github/v/release/noctalia-dev/luciole?style=for-the-badge&labelColor=FFF59B&color=FFF59B&logo=github&logoColor=070722&label=release" alt="Latest release" />
  </a>
  <a href="https://github.com/noctalia-dev/luciole/stargazers">
    <img src="https://img.shields.io/github/stars/noctalia-dev/luciole?style=for-the-badge&labelColor=FFF59B&color=FFF59B&logo=github&logoColor=070722" alt="GitHub stars" />
  </a>
  <a href="https://docs.noctalia.dev/luciole/">
    <img src="https://img.shields.io/badge/docs-FFF59B?style=for-the-badge&logo=gitbook&logoColor=070722&labelColor=FFF59B" alt="Documentation" />
  </a>
  <a href="https://discord.noctalia.dev">
    <img src="https://img.shields.io/badge/discord-FFF59B?style=for-the-badge&labelColor=FFF59B&logo=discord&logoColor=070722" alt="Discord" />
  </a>
</p>

# Luciole

[中文](README.md) · [English](README.en.md)

A native Wayland file manager built to stay smooth: quick to start, fluid when scrolling through large folders, and previews that never block the window.

It offers grid, list and Miller column views, tabs, split view and rich file previews, and runs on any Wayland compositor. It also serves as the Open and Save file picker for other applications through xdg-desktop-portal. It pairs naturally with [Noctalia](https://github.com/noctalia-dev/noctalia) and [Umbriel](https://github.com/noctalia-dev/umbriel). Under the hood: C++23, direct Wayland and OpenGL ES, with no Qt or GTK.

Luciole plus builds on upstream Luciole 1.3.0 and adds an integrated AI assistant, SMB folder sharing, FTP/FTPS and NFS locations with active LAN discovery, document text previews, in-window audio/video playback and RAR archive creation; see [What's new in Luciole plus](#whats-new-in-luciole-plus).

<table>
  <tr>
    <td><a href="assets/screenshots/quick-look.png"><img src="assets/screenshots/quick-look.png" alt="Quick Look dialog previewing a wallpaper over the grid view" width="440" /></a></td>
    <td><a href="assets/screenshots/list-grouped.png"><img src="assets/screenshots/list-grouped.png" alt="Downloads in list view, grouped by type, with the preview pane" width="440" /></a></td>
  </tr>
  <tr>
    <td><a href="assets/screenshots/columns-text-preview.png"><img src="assets/screenshots/columns-text-preview.png" alt="Column view with a Markdown file previewed as text" width="440" /></a></td>
    <td><a href="assets/screenshots/split-view.png"><img src="assets/screenshots/split-view.png" alt="Split view with a wallpaper grid and the Downloads list" width="440" /></a></td>
  </tr>
</table>

## Why Luciole?

We wanted a file manager that responds as fast as we can move. Folders with thousands of files should open and scroll without a stutter, thumbnails should fill in as you go instead of freezing the view, and a second window should not cost a second application.

That shaped how Luciole is built:

- **GPU rendering:** the interface draws directly through OpenGL ES, so scrolling, zooming and resizing stay fluid even with many thumbnails on screen.
- **Nothing blocks the window:** folder listing, file operations and thumbnail decoding run in the background, and image decoding happens in sandboxed helper processes.
- **One process, many windows:** every window shares a single process, so extra windows and tabs stay light on memory.
- **Shared caches:** thumbnails are reused from the standard freedesktop cache, so folders you have already browsed in other file managers appear instantly.

It also aims to be complete enough for everyday work with archives, network shares and large photo folders, while staying consistent with the rest of the Noctalia family.

To understand the values and philosophy guiding the project, read our [ethos](https://noctalia.dev/ethos).

## Features

- **Browsing:** grid, list and optional Miller columns, with tabs, separate windows, split view, adjustable zoom, sortable detail columns and Type/Date Modified grouping in Grid and List
- **Navigation and search:** clickable breadcrumbs, path completion, recursive filename search and instant filtering of the current folder
- **Thumbnails and previews:** images, video, text and PDF pages, text previews for DOC, DOCX, ODT and EPUB documents, in-window audio and video playback with play/pause and seeking, plus file and media metadata
- **File operations:** copy, move, links, batch rename, folder merging, conflict choices, Trash and restoration, with [Undo and Redo](docs/user/undo-redo.md) for most actions
- **Archives:** browse, create and extract ZIP, TAR, 7z and RAR archives, including split RAR volumes and password prompts for [encrypted formats](docs/user/archives.md#supported-inputs)
- **Places:** an adaptive sidebar with shared bookmarks, mounted drives, LUKS unlock prompts and optional folder trees
- **Network locations:** SFTP, SMB, FTP/FTPS, WebDAV and NFS folders as ordinary folders, including SMB server share listing, automatic discovery (WS-Discovery, DNS-SD and local subnet probing on standard ports) and server-side rename, copy and move
- **Folder sharing:** share local folders over SMB through Samba usershares, with comment, writable and guest options
- **AI assistant:** an optional, self-drawn panel for OpenAI-compatible endpoints, with Markdown replies, SSE streaming, multiple persisted sessions with Markdown export, live folder and selection context, undoable file operations (create, edit, move, copy, rename, make directory, search, delete), text and image reading, document text attachments, and Bash or Python script execution with local risk assessment and an optional bubblewrap sandbox
- **File picker:** a [portal backend](docs/user/file-picker.md) that provides Luciole's Open and Save dialogs to other applications
- **Desktop integration:** SFTP, SMB, FTP/FTPS, WebDAV and NFS locations, Open With, terminal actions and [custom scripts](docs/user/scripts.md)
- **Configuration:** built-in settings (including the AI assistant), live-reloaded TOML, icon themes and configurable colors

## What's new in Luciole plus

Luciole plus is based on upstream Luciole 1.3.0 (including the #542 extraction-conflict fix). The following changes were added on 2026-12-22:

- **AI assistant**
  - New optional panel, opened from the toolbar AI button or the **AI Assistant** context-menu entry, drawn with Luciole's own C++ UI toolkit (no GTK or Qt dependency).
  - Uses OpenAI-compatible `/chat/completions` endpoints (for example OpenAI, OpenRouter or Ollama) and is configured in **Settings → AI** or the `[ai]` / `[ai.safety]` tables of `config.toml`; the API key is stored in `config.toml` and environment variables are not used.
  - Works in local folders and uses the current folder and selection as context (refreshed before every request). The model can list folders, search files (filename glob and content substring), read text in pages, read images, create and edit files, move/copy/rename files or folders, make directories, delete files (to the Trash), and propose Bash or Python scripts. Every file operation runs through Luciole's native operation stack and can be undone with Ctrl+Z. `read_image` adds a PNG/JPEG/WebP/GIF image from the current folder to the context as a vision attachment; combined with a screenshot tool run through `run_script` (for example `grim` on Wayland or `import` on X11) the model can see the current desktop and keep acting on what it sees.
  - Scripts pass a local static risk assessment before running: read-only scripts whose paths stay inside the working directory run directly; risky scripts list concrete risk points and wait for explicit **Run**/**Cancel** confirmation when **Require confirmation** is on; privilege escalation and system-destruction operations are refused outright. The forbidden command list is configurable as `blocked_commands` under `[ai.safety]` and supports prefix wildcards such as `mkfs*`. With `sandbox` enabled, scripts run under bubblewrap with a read-only root filesystem, a temporary `/tmp` and a writable working directory only; when `bwrap` is unavailable, execution falls back and notes it in the output.
  - Supports SSE streaming and failure retries (no retry after deltas were delivered). Before each request the history is trimmed to `context_budget` estimated tokens, keeping tool calls and their results grouped. Sessions are stored per working directory under `$XDG_CONFIG_HOME/luciole/ai-sessions`, and the panel can switch, create, delete and export them as Markdown. `tool_mode` selects `prompt` (JSON action protocol) or `native` (OpenAI tools/function calling). Images and text files can be attached, and DOC, DOCX, ODT, EPUB and PDF attachments are extracted to text (PDF requires `pdftotext`); the translate button in the composer translates the typed text or pending image/file attachments, letting the model detect the source language and translate it by itself; multi-step batches show their execution plan before running; **Settings → AI** offers a model connection test.
  - Replies are rendered as Markdown: headings, paragraphs, lists, quotes, fenced code blocks, tables, horizontal rules, bold, italic, strikethrough, inline code and links; long replies wrap and scroll instead of being clipped.
  - The input-method candidate window follows the caret in the AI panel.
  - A running turn can be interrupted at any time with the Stop button; only pressing Stop or cancelling a confirmation abandons an unfinished task. The input stays active: sending a new message never waits for the previous turn to finish: while the model is generating it is merged immediately and answered together, and while a script, file write or confirmation is in progress the new question is answered on the side while the original task keeps running and resumes automatically afterwards so it is completed unless you stop it (while busy, typing shows both Send and Stop).
- **Context menu**
  - Replaced the AI submenu with a direct **AI Assistant** entry that opens the panel.
  - Added **Share This Folder** for local folders when Samba usershare tooling is available.
- **Folder sharing (SMB)**
  - Share, update and stop sharing a local folder through Samba usershares, with share name, comment, writable and guest options; existing shares for the folder are detected, and guest access is only offered when Samba allows it.
- **Network locations and discovery**
  - Added NFS (`nfs://server/export/path`), explicit FTPS (`ftps://`, default port 21), implicit FTPS (`ftpis://`, default port 990) and the `webdav://` / `webdavs://` aliases (opening `dav://` / `davs://`).
  - DNS-SD discovery lists advertised SMB, SFTP, FTP, FTPS, WebDAV and NFS file services; advertised NFS services are shown when they include a share path.
  - New local subnet probe scans the /24 block of every active IPv4 interface for servers that do not advertise themselves: SMB 445, FTP 21, SFTP 22 (requires an `SSH-` banner), WebDAV 80/443 (`OPTIONS /` reply with a `DAV:` header, including 401/403 replies) and NFS 2049 (export paths queried through rpcbind/mount). Only standard ports are probed; non-standard ports must be opened directly. Probe results are merged and de-duplicated with WS-Discovery and DNS-SD, and stop when the Network view closes.
- **Archives**
  - Create RAR archives through the `rar` CLI, with password support and optional split volumes (size in KB/MB/GB, written as `name.part1.rar`, `name.part2.rar`, …).
  - Symbolic links are stored as links in RAR archives (`rar -ol`) instead of being followed.
  - RAR `.partN.rar` volume sets are recognized and browsable, read in order from `part1` onward; `.rar.NNN`, `.rNN` and `.sNN` names are not treated as RAR volumes. Extraction progress reports total bytes and items when known.
- **Previews and media**
  - Text preview for DOC, DOCX, ODT and EPUB documents alongside the existing plain-text and PDF previews.
  - In-window audio and video playback decoded with FFmpeg and played through PulseAudio, with play/pause and seeking, rendered in the preview area.
- **Installation and integration**
  - Added `scripts/install-luciole.sh` with `install`, `uninstall` and `status` commands, `--prefix`, `--binary` and `--no-themes` options; it records installed files, links and MIME associations in a manifest, keeps old records across upgrades, removes legacy empty directories on uninstall and never modifies `~/.icons`.
  - Desktop entries use `Icon=dev.noctalia.luciole` so the dock and application menu show the Luciole icon.
  - Updated protocol documentation, GVfs backend requirements, translations and tests for the new network protocols, sharing, archives and previews.

## Install and run

See the [installation guide](docs/user/installation.md) for Arch Linux, Fedora, Debian and Ubuntu packages, source builds and Nix. Signed release artifacts are on the [releases page](https://github.com/noctalia-dev/luciole/releases); [MAINTAINERS.md](MAINTAINERS.md) lists the trusted signers and the signature policy. Then launch Luciole from your application menu, or from a terminal:

```sh
luciole
luciole ~/Downloads
```

For a source checkout, Luciole plus also includes a prefix-based helper:

```sh
./scripts/install-luciole.sh install --prefix /usr/local   # or ~/.local, the default
./scripts/install-luciole.sh status --prefix /usr/local
./scripts/install-luciole.sh uninstall --prefix /usr/local
```

It installs the binary, both desktop entries, translations, fonts and icons, sets the `inode/directory` default and refreshes desktop/icon caches, recording what it created so uninstall can clean it up. Use `--no-themes` to skip icon-theme syncing, or `--binary PATH` to install a specific build. For a distribution-style install to `/usr`, use `meson install -C <builddir>` as described in the [installation guide](docs/user/installation.md).

## Configuration

Open Settings with Ctrl+, or from the main menu; changes apply immediately. **Settings → AI** configures the AI assistant (enabled, profiles and models, prompt/native tool protocol, context budget, connection test, confirmation policy, bubblewrap sandbox and forbidden commands). For manual configuration, edit the `[ai]` and `[ai.safety]` tables in `~/.config/luciole/config.toml`. The [configuration guide](docs/user/configuration.md) covers every preference.

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md) for development builds, code style, architecture and checks. Bug reports and questions go to the [issue tracker](https://github.com/noctalia-dev/luciole/issues); [Discord](https://discord.noctalia.dev) is for community chat, not support.

Translations are welcome on [Noctalia Translate](https://i18n.noctalia.dev).

## Donations

Donations are appreciated but completely optional.

<p>
  <a href="https://www.buymeacoffee.com/noctalia">
    <img src="https://img.shields.io/badge/Buy_Me_a_Coffee-FFF59B?style=for-the-badge&logo=buymeacoffee&logoColor=070722&labelColor=FFF59B" alt="Buy Me a Coffee">
  </a>
  <a href="https://ko-fi.com/noctaliadev">
    <img src="https://img.shields.io/badge/Ko--fi-FFF59B?style=for-the-badge&logo=kofi&logoColor=070722&labelColor=FFF59B" alt="Ko-fi">
  </a>
</p>

## License

MIT License. See [LICENSE](LICENSE) for details.

## Star History

<p align="center">
  <a href="https://noctalia.dev/luciole">
    <img src="https://api.noctalia.dev/stars-animated/luciole" alt="Star History" />
  </a>
</p>
