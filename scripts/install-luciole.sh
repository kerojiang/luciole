#!/usr/bin/env bash
# Luciole 安装 / 卸载脚本
#
#   install   安装程序、桌面项、运行时资源（翻译与字体）、hicolor 图标，
#             并把应用图标同步进已安装的图标主题（前缀 share/icons 与
#             /usr/share/icons 下的可写主题；system-file-manager 图标优先
#             使用主题自带图标（system-file-manager / file-manager / 常见文件管理器
#             图标），主题完全没有时才回退指向 luciole 应用图标。当前安装不覆盖主题
#             原图标，因此不再新建备份；只同步前缀内与 /usr/share/icons 下的可写主题，
#             不读取、不修改用户家目录下的 ~/.icons（避免切换主题时改动用户图标）。
#   uninstall 按安装记录清理上述文件，兼容恢复旧版脚本留下的主题图标备份，并撤销 MIME 关联。
#   status    显示当前前缀下的安装记录概要。
#
# 用法:
#   ./scripts/install-luciole.sh install   [--prefix DIR] [--binary PATH] [--no-themes]
#   ./scripts/install-luciole.sh uninstall [--prefix DIR]
#   ./scripts/install-luciole.sh status    [--prefix DIR]
#
# 选项:
#   --prefix DIR   安装前缀，默认 $HOME/.local（用户级，无需 root）
#                  系统级安装：sudo ./scripts/install-luciole.sh install --prefix /usr/local
#   --binary PATH  指定要安装的 luciole 可执行文件
#                  默认依次查找 build-ftp/luciole、build/luciole
#   --no-themes    不向图标主题写入图标（仍安装 hicolor 图标）
#   -h, --help     显示本帮助
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd -- "$SCRIPT_DIR/.." && pwd)"

COMMAND="install"
PREFIX="${HOME}/.local"
PREFIX_EXPLICIT=0
BINARY_SRC=""
INSTALL_THEMES=1

usage() {
  cat <<'USAGE'
用法:
  ./scripts/install-luciole.sh install   [--prefix DIR] [--binary PATH] [--no-themes]
  ./scripts/install-luciole.sh uninstall [--prefix DIR]
  ./scripts/install-luciole.sh status    [--prefix DIR]

选项:
  --prefix DIR   安装前缀，默认 $HOME/.local（用户级，无需 root）
                 系统级安装: sudo ./scripts/install-luciole.sh install --prefix /usr/local
  --binary PATH  指定要安装的 luciole 可执行文件
                 默认依次查找 build-ftp/luciole、build/luciole
  --no-themes    不向图标主题写入图标（仍安装 hicolor 图标）
  -h, --help     显示本帮助
USAGE
}

die() {
  printf '错误: %s\n' "$*" >&2
  exit 1
}

log() {
  printf '  %s\n' "$*"
}

step() {
  printf '\n==> %s\n' "$*"
}

if [ $# -gt 0 ]; then
  case "$1" in
    install | uninstall | status)
      COMMAND="$1"
      shift
      ;;
    -h | --help)
      usage
      exit 0
      ;;
  esac
fi

while [ $# -gt 0 ]; do
  case "$1" in
    --prefix)
      [ $# -ge 2 ] || die "--prefix 需要一个目录参数"
      PREFIX="$2"
      PREFIX_EXPLICIT=1
      shift 2
      ;;
    --prefix=*)
      PREFIX="${1#*=}"
      PREFIX_EXPLICIT=1
      shift
      ;;
    --binary)
      [ $# -ge 2 ] || die "--binary 需要一个文件参数"
      BINARY_SRC="$2"
      shift 2
      ;;
    --binary=*)
      BINARY_SRC="${1#*=}"
      shift
      ;;
    --no-themes)
      INSTALL_THEMES=0
      shift
      ;;
    -h | --help)
      usage
      exit 0
      ;;
    *)
      usage >&2
      die "未知参数: $1"
      ;;
  esac
done

case "$PREFIX" in
  /*) ;;
  *) PREFIX="$PWD/$PREFIX" ;;
esac
PREFIX="${PREFIX%/}"
[ -n "$PREFIX" ] || die "无效的安装前缀"

BIN_DIR="$PREFIX/bin"
APP_DIR="$PREFIX/share/applications"
HICOLOR_DIR="$PREFIX/share/icons/hicolor"
HICOLOR_APPS="$HICOLOR_DIR/scalable/apps"
DATA_DIR="$PREFIX/share/luciole"
ASSETS_DIR="$DATA_DIR/assets"
STATE_DIR="$DATA_DIR/install-state"
MANIFEST="$STATE_DIR/manifest.tsv"
NEW_MANIFEST="$STATE_DIR/manifest.tsv.new"
BACKUP_DIR="$STATE_DIR/backups"

SOURCE_ICON="$REPO_ROOT/assets/icons/dev.noctalia.luciole.svg"
DESKTOP_APP="$REPO_ROOT/assets/desktop/dev.noctalia.luciole.desktop"
DESKTOP_CHOOSER="$REPO_ROOT/assets/desktop/dev.noctalia.luciole-chooser.desktop"
TRANSLATIONS_SRC="$REPO_ROOT/assets/translations"
FONTS_SRC="$REPO_ROOT/lib/assets/fonts"

APP_ID="dev.noctalia.luciole"
DESKTOP_ID="${APP_ID}.desktop"
SYSTEM_ICON="dev.noctalia.luciole.svg"
FM_LINK="system-file-manager.svg"
# 主题缺少 system-file-manager.svg 时依次查找的主题自带文件管理器图标（同一图标目录内）
FM_FALLBACKS=("file-manager.svg" "org.gnome.Nautilus.svg" "org.gnome.nautilus.svg" \
  "nautilus.svg" "org.kde.dolphin.svg" "dolphin.svg" "thunar.svg" "Thunar.svg")
MIME_TYPE="inode/directory"

MANIFEST_ADDED=0
declare -A MANIFEST_SEEN=()
declare -A SEEN_APP_DIR=()
declare -A SEEN_THEME=()
declare -A OLD_LINKS=()

# 找到最接近的已存在目录，判断是否有写权限。
check_prefix_writable() {
  local p="$PREFIX"
  while [ ! -d "$p" ] && [ "$p" != "/" ]; do
    p="$(dirname -- "$p")"
  done
  [ -d "$p" ] || die "无法定位安装前缀 $PREFIX"
  if [ ! -w "$p" ]; then
    die "没有写权限: $p（请用 sudo 运行，或使用默认 --prefix \"\$HOME/.local\"）"
  fi
}

manifest_add() {
  # 同一种类同一路径只记录一次，便于重复安装时保留旧记录而不产生重复行
  local key="$1:$2"
  if [ -n "${MANIFEST_SEEN[$key]:-}" ]; then
    return 0
  fi
  MANIFEST_SEEN["$key"]=1
  printf '%s' "$1" >>"$NEW_MANIFEST"
  shift
  local field
  for field in "$@"; do
    printf '\t%s' "$field" >>"$NEW_MANIFEST"
  done
  printf '\n' >>"$NEW_MANIFEST"
  MANIFEST_ADDED=$((MANIFEST_ADDED + 1))
}

# 逐级创建目录，并把本次新建的每一级目录按父到子的顺序记入 manifest。
ensure_dir() {
  local dir="$1"
  [ -d "$dir" ] && return 0
  local missing=()
  local p="$dir"
  while [ ! -d "$p" ] && [ "$p" != "/" ]; do
    missing=("$p" "${missing[@]}")
    p="$(dirname -- "$p")"
  done
  mkdir -p -- "$dir"
  local d
  for d in "${missing[@]}"; do
    manifest_add dir "$d"
  done
}

install_file() {
  local src="$1"
  local dst="$2"
  local mode="$3"
  [ -f "$src" ] || die "缺少源文件: $src"
  ensure_dir "$(dirname -- "$dst")"
  if [ -d "$dst" ] && [ ! -L "$dst" ]; then
    die "目标位置是目录，无法写入文件: $dst"
  fi
  install -m "$mode" -- "$src" "$dst"
  manifest_add file "$dst"
}

# 在目标位置创建指向应用图标的符号链接（仅在目标不存在时调用）。
install_icon_link() {
  local target="$1"
  local link_target="$2"
  ensure_dir "$(dirname -- "$target")"
  ln -sfn -- "$link_target" "$target"
  manifest_add link "$target"
}

# 判断主题目录树下是否自带 system-file-manager 图标（含 png/xpm/svg，
# 排除本应用创建的指向应用图标的符号链接）；有则输出第一个找到的路径。
theme_native_fm_icon() {
  local theme="$1"
  local f
  while IFS= read -r -d '' f; do
    if [ -L "$f" ] && [ "$(readlink -- "$f")" = "$SYSTEM_ICON" ]; then
      continue
    fi
    printf '%s\n' "$f"
    return 0
  done < <(find "$theme" -maxdepth 4 \( -type f -o -type l \) \
    \( -name 'system-file-manager.svg' -o -name 'system-file-manager.png' \
       -o -name 'system-file-manager.xpm' \) -print0 2>/dev/null)
  return 1
}

# 在一个图标主题目录中安装应用图标；仅当主题缺少 system-file-manager 图标时
# 才创建指向主题自带文件管理器图标或应用图标的链接，主题已有该图标时保留原图标。
install_theme_icons() {
  local theme="$1"
  local theme_real
  theme_real="$(realpath -m -- "$theme")"
  [ -n "${SEEN_THEME[$theme_real]:-}" ] && return 0

  local app_dirs=()
  if [ -d "$theme/scalable/apps" ]; then
    app_dirs=("$theme/scalable/apps")
  else
    # 尺寸目录本身可能是符号链接（如 Papirus 各变体共享 Papirus-MaceC 的尺寸目录），用 glob + -d 跟随判断
    local d
    local candidates=("$theme"/[0-9]*x[0-9]*/apps)
    for d in "${candidates[@]}"; do
      [ -d "$d" ] && app_dirs+=("$d")
    done
  fi

  if [ "${#app_dirs[@]}" -eq 0 ]; then
    log "跳过主题 $(basename -- "$theme")（没有可用的 apps 图标目录）"
    return 0
  fi

  local dir
  local dir_real
  local fm
  for dir in "${app_dirs[@]}"; do
    dir_real="$(realpath -m -- "$dir")"
    [ -n "${SEEN_APP_DIR[$dir_real]:-}" ] && continue
    SEEN_APP_DIR["$dir_real"]=1
    [ -w "$dir" ] || die "没有写权限: $dir（请用 sudo 运行）"
    install_file "$SOURCE_ICON" "$dir/$SYSTEM_ICON" 644
    fm="$dir/$FM_LINK"
    if [ -L "$fm" ] && { [ "$(readlink -- "$fm")" = "$SYSTEM_ICON" ] || [ -n "${OLD_LINKS[$fm]:-}" ]; }; then
      # 本应用之前创建的链接（重复安装）：继续记录，卸载时清理
      manifest_add link "$fm"
    elif [ -e "$fm" ] || [ -L "$fm" ]; then
      # 主题自带 system-file-manager 图标：直接使用主题原图标，不覆盖、不备份
      log "使用主题自带图标: $fm"
    else
      local native_fm=""
      native_fm="$(theme_native_fm_icon "$theme" || true)"
      if [ -n "$native_fm" ]; then
        # 主题在其他目录（如 legacy）已有 system-file-manager 图标：不再补链接
        log "使用主题自带图标: $native_fm"
        continue
      fi
      local theme_fm=""
      local cand
      for cand in "${FM_FALLBACKS[@]}"; do
        if [ -e "$dir/$cand" ] || [ -L "$dir/$cand" ]; then
          theme_fm="$cand"
          break
        fi
      done
      if [ -n "$theme_fm" ]; then
        # 主题没有 system-file-manager，但自带其他文件管理器图标：链接到主题自带图标
        install_icon_link "$fm" "$theme_fm"
        log "使用主题自带文件管理器图标: $fm -> $theme_fm"
      else
        # 主题没有任何文件管理器图标：回退到 luciole 应用图标
        install_icon_link "$fm" "$SYSTEM_ICON"
        log "主题无文件管理器图标，回退 luciole 图标: $fm"
      fi
    fi
  done
  # 即使 apps 目录与前面主题共享（如 Fluent / Fluent-dark / Fluent-light），也要刷新各自缓存
  SEEN_THEME["$theme_real"]=1
  manifest_add theme "$theme"
}

# 读取 mimeapps.list 中 [Default Applications] 下某 MIME 的当前默认程序（没有则输出空）。
get_mime_default() {
  local file="$1"
  local mime="$2"
  [ -f "$file" ] || return 0
  awk -v mime="$mime" '
    BEGIN { in_def = 0 }
    /^\[/ { in_def = ($0 == "[Default Applications]"); next }
    in_def && index($0, mime "=") == 1 { print substr($0, length(mime) + 2); exit }
  ' "$file"
}

# 设置默认程序：替换已有行，或在 [Default Applications] 节内补一行。
set_mime_default() {
  local file="$1"
  local mime="$2"
  local val="$3"
  ensure_dir "$(dirname -- "$file")"
  if [ ! -f "$file" ]; then
    : >"$file"
    manifest_add mime_created "$file"
  fi
  local tmp
  tmp="$(mktemp "$(dirname -- "$file")/.luciole-mime.XXXXXX")"
  awk -v mime="$mime" -v val="$val" '
    function flush_missing() {
      if (in_def && !found) {
        print mime "=" val
        found = 1
      }
    }
    BEGIN { in_def = 0; found = 0; seen = 0 }
    /^\[/ {
      if (in_def) {
        flush_missing()
        in_def = 0
      }
      if ($0 == "[Default Applications]") {
        seen = 1
      }
      print
      if ($0 == "[Default Applications]") {
        in_def = 1
      }
      next
    }
    in_def && index($0, mime "=") == 1 {
      if (!found) {
        print mime "=" val
        found = 1
      }
      next
    }
    { print }
    END {
      if (in_def) {
        flush_missing()
      }
      if (!seen) {
        print "[Default Applications]"
        print mime "=" val
      }
    }
  ' "$file" >"$tmp"
  cat -- "$tmp" >"$file"
  rm -f -- "$tmp"
}

# 撤销默认程序设置：仅当当前值仍是本应用的 desktop id 时，恢复旧值或删除该行。
restore_mime_default() {
  local file="$1"
  local mime="$2"
  local prev="$3"
  local own="$4"
  [ -f "$file" ] || return 0
  if [ "$(get_mime_default "$file" "$mime")" != "$own" ]; then
    return 0
  fi
  local tmp
  tmp="$(mktemp "$(dirname -- "$file")/.luciole-mime.XXXXXX")"
  if [ -n "$prev" ]; then
    awk -v mime="$mime" -v prev="$prev" -v own="$own" '
      BEGIN { in_def = 0; done = 0 }
      /^\[/ { in_def = ($0 == "[Default Applications]"); print; next }
      in_def && !done && index($0, mime "=") == 1 {
        if (substr($0, length(mime) + 2) == own) {
          print mime "=" prev
        } else {
          print
        }
        done = 1
        next
      }
      { print }
    ' "$file" >"$tmp"
  else
    awk -v mime="$mime" -v own="$own" '
      BEGIN { in_def = 0 }
      /^\[/ { in_def = ($0 == "[Default Applications]"); print; next }
      in_def && index($0, mime "=") == 1 && substr($0, length(mime) + 2) == own { next }
      { print }
    ' "$file" >"$tmp"
  fi
  cat -- "$tmp" >"$file"
  rm -f -- "$tmp"
}

mime_file_only_boilerplate() {
  local file="$1"
  ! grep -qvE '^[[:space:]]*$|^\[.*\][[:space:]]*$' "$file"
}

# 刷新图标缓存与桌面数据库（工具缺失或失败时忽略，不影响安装结果）。
refresh_caches() {
  local theme
  local -A done_themes=()
  for theme in "${THEMES[@]:-}"; do
    [ -n "$theme" ] || continue
    local real
    real="$(realpath -m -- "$theme")"
    [ -n "${done_themes[$real]:-}" ] && continue
    done_themes["$real"]=1
    [ -f "$theme/index.theme" ] || continue
    gtk-update-icon-cache -f -t -- "$theme" >/dev/null 2>&1 || true
  done
  if [ -d "$APP_DIR" ]; then
    update-desktop-database -- "$APP_DIR" >/dev/null 2>&1 || true
  fi
}

find_binary_source() {
  if [ -n "$BINARY_SRC" ]; then
    [ -x "$BINARY_SRC" ] || die "指定的可执行文件不存在或不可执行: $BINARY_SRC"
    return 0
  fi
  local cand
  for cand in "$REPO_ROOT/build-ftp/luciole" "$REPO_ROOT/build/luciole"; do
    if [ -x "$cand" ]; then
      BINARY_SRC="$cand"
      return 0
    fi
  done
  die "未找到构建产物 build-ftp/luciole 或 build/luciole；请先构建，或用 --binary PATH 指定"
}

install_all() {
  if [ "$(id -u)" -eq 0 ] && [ "$PREFIX_EXPLICIT" -eq 0 ]; then
    die "当前以 root 运行且未指定 --prefix；系统级安装请使用 --prefix /usr/local（或 /usr）"
  fi
  check_prefix_writable
  find_binary_source

  local src
  for src in "$SOURCE_ICON" "$DESKTOP_APP" "$DESKTOP_CHOOSER" "$TRANSLATIONS_SRC/en.json" \
    "$FONTS_SRC/noctalia-tabler.ttf" "$FONTS_SRC/tabler.json"; do
    [ -f "$src" ] || die "缺少安装资源: $src"
  done

  step "安装 Luciole 到 $PREFIX"

  # 先确定状态目录需要新建哪些层级，再清空新 manifest；避免记录被截断丢失
  local -a initial_dirs=()
  if [ ! -d "$STATE_DIR" ]; then
    local p="$STATE_DIR"
    while [ ! -d "$p" ] && [ "$p" != "/" ]; do
      initial_dirs=("$p" "${initial_dirs[@]}")
      p="$(dirname -- "$p")"
    done
  fi
  mkdir -p -- "$STATE_DIR"
  : >"$NEW_MANIFEST"
  MANIFEST_ADDED=0
  local created_dir
  for created_dir in "${initial_dirs[@]}"; do
    manifest_add dir "$created_dir"
  done

  local MIME_FILE
  if [ "$(id -u)" -eq 0 ]; then
    MIME_FILE="$APP_DIR/mimeapps.list"
  else
    MIME_FILE="${XDG_CONFIG_HOME:-$HOME/.config}/mimeapps.list"
  fi

  local OLD_MIME_PREV=""
  local OLD_MIME_SEEN=0
  local OLD_MIME_CREATED=0
  if [ -f "$MANIFEST" ]; then
    local kind a b c
    while IFS=$'\t' read -r kind a b c; do
      case "$kind" in
        dir)
          # 保留上次安装创建的目录记录：重复安装时这些目录已存在，不会再被 ensure_dir 记录
          manifest_add dir "$a"
          ;;
        file)
          # 保留旧文件记录：新版本不再安装的同名文件在卸载时仍能清理
          if [ -e "$a" ] || [ -L "$a" ]; then
            manifest_add file "$a"
          fi
          ;;
        theme)
          # 保留旧主题记录：升级后即使不再写入该主题，卸载时仍刷新它的缓存
          if [ -d "$a" ]; then
            manifest_add theme "$a"
          fi
          ;;
        backup_file)
          if [ -f "$b" ]; then
            manifest_add backup_file "$a" "$b"
          fi
          ;;
        backup_link)
          manifest_add backup_link "$a" "$b"
          ;;
        link)
          # 记录上次由本应用创建的图标链接；具体是否保留在 install_theme_icons 中判断
          OLD_LINKS["$a"]=1
          ;;
        mime)
          OLD_MIME_PREV="${c:-}"
          if [ "$a:$b" = "${MIME_FILE:-}:$MIME_TYPE" ]; then
            OLD_MIME_SEEN=1
          fi
          ;;
        mime_created)
          if [ "$a" = "${MIME_FILE:-}" ]; then
            OLD_MIME_CREATED=1
            manifest_add mime_created "$a"
          fi
          ;;
      esac
    done <"$MANIFEST"
  fi

  # 1) 可执行文件
  install_file "$BINARY_SRC" "$BIN_DIR/luciole" 755
  log "可执行文件: $BIN_DIR/luciole"

  # 2) 桌面项
  install_file "$DESKTOP_APP" "$APP_DIR/$DESKTOP_ID" 644
  install_file "$DESKTOP_CHOOSER" "$APP_DIR/${APP_ID}-chooser.desktop" 644
  log "桌面项: $APP_DIR/$DESKTOP_ID"
  log "桌面项: $APP_DIR/${APP_ID}-chooser.desktop"

  # 3) 运行时资源：翻译与字体
  local f
  for f in "$TRANSLATIONS_SRC"/*.json; do
    install_file "$f" "$ASSETS_DIR/translations/$(basename -- "$f")" 644
  done
  for f in "$FONTS_SRC"/*; do
    [ -f "$f" ] || continue
    install_file "$f" "$ASSETS_DIR/fonts/$(basename -- "$f")" 644
  done
  log "运行时资源: $ASSETS_DIR/{translations,fonts}"

  # 4) hicolor 图标（所有主题的最终回退）
  ensure_dir "$HICOLOR_APPS"
  if [ "$(realpath -m -- "$HICOLOR_DIR")" != "$(realpath -m -- /usr/share/icons/hicolor)" ] \
    && [ -f /usr/share/icons/hicolor/index.theme ]; then
    install_file /usr/share/icons/hicolor/index.theme "$HICOLOR_DIR/index.theme" 644
  fi
  install_theme_icons "$HICOLOR_DIR"
  log "hicolor 图标: $HICOLOR_APPS/$SYSTEM_ICON"
  log "hicolor 图标: $HICOLOR_APPS/$FM_LINK -> $SYSTEM_ICON"

  # 5) 已安装的图标主题（只同步前缀与 /usr/share/icons，不动用户的 ~/.icons）
  if [ "$INSTALL_THEMES" -eq 1 ]; then
    local roots=()
    local root
    local -A seen_roots=()
    for root in "$PREFIX/share/icons" "/usr/share/icons"; do
      [ -d "$root" ] || continue
      local real
      real="$(realpath -m -- "$root")"
      [ -n "${seen_roots[$real]:-}" ] && continue
      seen_roots["$real"]=1
      roots+=("$root")
    done
    local index theme
    for root in "${roots[@]}"; do
      [ -w "$root" ] || continue
      for index in "$root"/*/index.theme; do
        [ -f "$index" ] || continue
        theme="${index%/index.theme}"
        [ "$(basename -- "$theme")" = "hicolor" ] && continue
        [ "$(realpath -m -- "$theme")" = "$(realpath -m -- "$HICOLOR_DIR")" ] && continue
        [ -w "$theme" ] || continue
        install_theme_icons "$theme"
      done
    done
    if [ "${#roots[@]}" -gt 0 ]; then
      log "已同步图标主题（可写主题根：${roots[*]}）"
    else
      log "没有可同步的图标主题根"
    fi
  else
    log "已跳过图标主题同步（--no-themes）"
  fi

  # 6) 目录默认程序：inode/directory -> dev.noctalia.luciole.desktop
  local mime_prev
  mime_prev="$(get_mime_default "$MIME_FILE" "$MIME_TYPE")"
  if [ "$OLD_MIME_SEEN" -eq 1 ]; then
    mime_prev="$OLD_MIME_PREV"
  fi
  # 若原值已经是本应用（例如之前手工设置过），卸载时应删除该行而不是恢复成本应用
  if [ "$mime_prev" = "$DESKTOP_ID" ]; then
    mime_prev=""
  fi
  set_mime_default "$MIME_FILE" "$MIME_TYPE" "$DESKTOP_ID"
  manifest_add mime "$MIME_FILE" "$MIME_TYPE" "$mime_prev"
  log "目录默认程序: $MIME_TYPE -> $DESKTOP_ID（$MIME_FILE）"

  # 7) 刷新缓存；主题列表从 manifest 收集
  THEMES=()
  local kind a b c
  while IFS=$'\t' read -r kind a b c; do
    [ "$kind" = "theme" ] && THEMES+=("$a")
  done <"$NEW_MANIFEST"
  refresh_caches

  mv -f -- "$NEW_MANIFEST" "$MANIFEST"

  if ! printf ':%s:' "$PATH" | grep -q ":$BIN_DIR:"; then
    log "提示: $BIN_DIR 不在 PATH 中，桌面项 Exec=luciole 需要该目录在 PATH 内"
  fi

  printf '\n安装完成。\n'
  log "卸载命令: install-luciole.sh uninstall --prefix \"$PREFIX\""
}

uninstall_all() {
  check_prefix_writable
  if [ ! -f "$MANIFEST" ]; then
    die "未找到安装记录: $MANIFEST（该前缀下没有通过本脚本安装的文件）"
  fi

  step "卸载 Luciole（$PREFIX）"

  local LINKS=()
  local FILES=()
  local BACKUP_FILES=()
  local BACKUP_TARGETS=()
  local BACKUP_LINKS=()
  local BACKUP_LINK_TARGETS=()
  local MIMES=()
  local MIME_CREATED=()
  local THEMES=()
  local DIRS=()

  local kind a b c
  while IFS=$'\t' read -r kind a b c; do
    case "$kind" in
      link) LINKS+=("$a") ;;
      file) FILES+=("$a") ;;
      backup_file)
        BACKUP_TARGETS+=("$a")
        BACKUP_FILES+=("$b")
        ;;
      backup_link)
        BACKUP_LINKS+=("$a")
        BACKUP_LINK_TARGETS+=("$b")
        ;;
      mime) MIMES+=("$a"$'\x1f'"$b"$'\x1f'"${c:-}") ;;
      mime_created) MIME_CREATED+=("$a") ;;
      theme) THEMES+=("$a") ;;
      dir) DIRS+=("$a") ;;
    esac
  done <"$MANIFEST"

  # 1) 删除安装时创建的文件与符号链接
  local p
  for p in "${LINKS[@]}"; do
    if [ -L "$p" ]; then
      rm -f -- "$p"
    fi
  done
  for p in "${FILES[@]}"; do
    if [ -e "$p" ] || [ -L "$p" ]; then
      rm -f -- "$p"
    fi
  done

  # 2) 恢复安装前备份的主题图标
  local i
  for i in "${!BACKUP_TARGETS[@]}"; do
    local target="${BACKUP_TARGETS[$i]}"
    local backup="${BACKUP_FILES[$i]}"
    if [ -f "$backup" ]; then
      mkdir -p -- "$(dirname -- "$target")"
      mv -f -- "$backup" "$target"
    fi
  done
  for i in "${!BACKUP_LINKS[@]}"; do
    local target="${BACKUP_LINKS[$i]}"
    local orig="${BACKUP_LINK_TARGETS[$i]}"
    if [ -n "$orig" ]; then
      mkdir -p -- "$(dirname -- "$target")"
      ln -sfn -- "$orig" "$target"
    fi
  done

  # 3) 撤销 MIME 默认程序
  local entry mime_file mime_type mime_prev
  for entry in "${MIMES[@]}"; do
    mime_file="${entry%%$'\x1f'*}"
    local rest="${entry#*$'\x1f'}"
    mime_type="${rest%%$'\x1f'*}"
    mime_prev="${rest#*$'\x1f'}"
    restore_mime_default "$mime_file" "$mime_type" "$mime_prev" "$DESKTOP_ID"
  done
  for mime_file in "${MIME_CREATED[@]}"; do
    if [ -f "$mime_file" ] && mime_file_only_boilerplate "$mime_file"; then
      rm -f -- "$mime_file"
    fi
  done

  # 4) 刷新图标缓存与桌面数据库
  refresh_caches

  # 清理安装时新建目录内由刷新工具生成的缓存文件，避免阻塞空目录清理
  for p in "${DIRS[@]:-}"; do
    [ -n "$p" ] || continue
    rm -f -- "$p/icon-theme.cache" "$p/mimeinfo.cache" "$p/intent.cache"
  done

  # 5) 清理安装时新建的空目录（逆序：先子后父）
  for ((i = ${#DIRS[@]} - 1; i >= 0; i--)); do
    rmdir -- "${DIRS[$i]}" 2>/dev/null || true
  done
  # 资源目录与状态目录（仅当为空时删除，不会动到其他文件）
  rmdir -- "$ASSETS_DIR/translations" "$ASSETS_DIR/fonts" "$ASSETS_DIR" 2>/dev/null || true
  rmdir -- "$BIN_DIR" 2>/dev/null || true

  # 6) 清理状态文件与备份目录
  rm -f -- "$MANIFEST" "$NEW_MANIFEST"
  if [ -d "$BACKUP_DIR" ]; then
    local f
    for f in "$BACKUP_DIR"/*; do
      [ -e "$f" ] || continue
      rm -f -- "$f"
    done
    rmdir -- "$BACKUP_DIR" 2>/dev/null || true
  fi
  # 旧版安装器可能在共享数据目录下留下空的 scripts 目录；仅清理空目录
  rmdir -- "$DATA_DIR/scripts" 2>/dev/null || true
  rmdir -- "$STATE_DIR" 2>/dev/null || true
  rmdir -- "$DATA_DIR" 2>/dev/null || true
  # 状态目录删除后，再尝试清理此前因包含状态目录而未能删除的上级目录
  for ((i = ${#DIRS[@]} - 1; i >= 0; i--)); do
    rmdir -- "${DIRS[$i]}" 2>/dev/null || true
  done

  printf '\n卸载完成。\n'
}

status_all() {
  printf '前缀: %s\n' "$PREFIX"
  if [ ! -f "$MANIFEST" ]; then
    printf '状态: 未安装（无 %s）\n' "$MANIFEST"
    return 0
  fi
  local n_file=0 n_link=0 n_backup=0 n_mime=0
  local kind a b c
  while IFS=$'\t' read -r kind a b c; do
    case "$kind" in
      file) n_file=$((n_file + 1)) ;;
      link) n_link=$((n_link + 1)) ;;
      backup_file | backup_link) n_backup=$((n_backup + 1)) ;;
      mime) n_mime=$((n_mime + 1)) ;;
    esac
  done <"$MANIFEST"
  printf '状态: 已安装（记录文件 %d，符号链接 %d，备份 %d，MIME 关联 %d）\n' \
    "$n_file" "$n_link" "$n_backup" "$n_mime"
  if [ -e "$BIN_DIR/luciole" ]; then
    printf '可执行文件: %s\n' "$BIN_DIR/luciole"
    if [ -x "$BIN_DIR/luciole" ]; then
      printf '版本: %s\n' "$("$BIN_DIR/luciole" --version 2>/dev/null | head -n 1 || true)"
    fi
  else
    printf '可执行文件: 缺失（%s）\n' "$BIN_DIR/luciole"
  fi
}

case "$COMMAND" in
  install) install_all ;;
  uninstall) uninstall_all ;;
  status) status_all ;;
esac
