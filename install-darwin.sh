#!/bin/sh
# install-darwin.sh —— macOS 用户级安装（免 root）
#
# 用法：
#   ./install-darwin.sh [--no-hook] [--interval <秒>]
#
#   --no-hook       不改 ~/.zprofile（只装采集，不装登录横幅）
#   --interval <秒> LaunchAgent 采集间隔，默认 900（15 分钟），最小 60
#   --scan-protected 让 git 采集器也扫 ~/Desktop、~/Documents、~/Downloads
#                    （受 macOS TCC 保护：必须先给 ~/.local/bin/motdctl 授予
#                     「完全磁盘访问权限」，否则 LaunchAgent 的 collect 会卡在授权上）
#
# 为什么和 Linux 版不一样：
#   macOS 没有 /etc/update-motd.d、没有 systemd，PAM 里也没有 pam_exec / pam_motd，
#   登录那一刻跑不了 `motdctl render`。所以改成：
#     · LaunchAgent 每 15 分钟跑 motdctl collect（慢采集）
#     · ~/.zprofile 里一行 motdctl render，登录 shell 启动时实时渲染（快渲染）
#   全部产物落在自己家目录，不需要 sudo。
set -eu

SRC_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
BUILD_DIR="${SRC_DIR}/build"
BIN_SRC="${BUILD_DIR}/motdctl"
HEADER_SRC="${SRC_DIR}/files/motd-header"
LOGIN_SRC="${SRC_DIR}/files/motd-login"
BANNER_SRC="${SRC_DIR}/files/banner.conf"

LABEL="com.sentinel.motd-notice"
BINDIR="${HOME}/.local/bin"
BIN_DST="${BINDIR}/motdctl"
BASE="${HOME}/.local/state/motd-notice"
STATE_DIR="${BASE}/state"
VAR_DIR="${BASE}/var"
TODO_DIR="${HOME}/.config/motd-notice"
TODO_FILE="${TODO_DIR}/todo.list"
AGENT_DIR="${HOME}/Library/LaunchAgents"
PLIST="${AGENT_DIR}/${LABEL}.plist"
ZPROFILE="${HOME}/.zprofile"
HOOK_BEGIN="# >>> motd-notice (sentinel) >>>"
HOOK_END="# <<< motd-notice (sentinel) <<<"

INTERVAL=900
WITH_HOOK=1
SCAN_PROTECTED=0

log()  { printf '[install-darwin] %s\n' "$*"; }
warn() { printf '[install-darwin] 警告: %s\n' "$*" >&2; }
die()  { printf '[install-darwin] 错误: %s\n' "$*" >&2; exit 1; }

# 后台跑命令，最多等 N 秒，超时杀掉；返回命令自己的退出码。
# macOS 没有 coreutils 的 timeout，用「看门狗子 shell」实现。
run_bounded() {
    _t="$1"; shift
    "$@" &
    _p=$!
    ( sleep "$_t" 2>/dev/null; kill "$_p" 2>/dev/null ) &
    _w=$!
    _rc=0
    # 注意：脚本开了 set -e，wait 失败必须用 || 接住，否则整个安装脚本会被带走。
    wait "$_p" 2>/dev/null || _rc=$?
    kill "$_w" 2>/dev/null || true
    wait "$_w" 2>/dev/null || true
    return "$_rc"
}

# 停掉可能已经加载的 LaunchAgent（三种写法依次尝试，最后再确认一次）。
stop_agent() {
    _uid="$(id -u)"
    launchctl bootout "gui/${_uid}/${LABEL}" >/dev/null 2>&1 \
        || launchctl bootout "gui/${_uid}" "${PLIST}" >/dev/null 2>&1 \
        || launchctl unload -w "${PLIST}" >/dev/null 2>&1 \
        || true
    if launchctl print "gui/${_uid}/${LABEL}" >/dev/null 2>&1; then
        warn "LaunchAgent 仍在运行，可手动执行：launchctl bootout gui/${_uid}/${LABEL}"
        return 1
    fi
    return 0
}

[ "$(uname -s)" = "Darwin" ] || die "本脚本只用于 macOS（当前 $(uname -s)）；Linux 请用 ./install.sh"
[ "$(id -u)" -ne 0 ] || die "这是用户级安装，请用普通用户运行（不要加 sudo）"

while [ $# -gt 0 ]; do
    case "$1" in
        --no-hook)     WITH_HOOK=0; shift ;;
        --scan-protected) SCAN_PROTECTED=1; shift ;;
        --interval)    [ $# -ge 2 ] || die "--interval 需要秒数"; INTERVAL="$2"; shift 2 ;;
        --interval=*)  INTERVAL="${1#--interval=}"; shift ;;
        *)             die "未知参数: $1" ;;
    esac
done
case "${INTERVAL}" in
    ''|*[!0-9]*) die "--interval 必须是正整数（秒）" ;;
esac
[ "${INTERVAL}" -ge 60 ] || die "--interval 至少 60 秒"

# ---------------------------------------------------------------- 1. 编译
if [ ! -x "${BIN_SRC}" ]; then
    log "未找到已编译的二进制，执行 make ..."
    command -v make >/dev/null 2>&1 \
        || die "缺少 make / cc，请先装 Xcode Command Line Tools：xcode-select --install"
    ( cd "${SRC_DIR}" && make ) || die "编译失败"
fi
[ -x "${BIN_SRC}" ] || die "编译产物不可执行：${BIN_SRC}"

# ---------------------------------------------------------------- 2. 目录与二进制
mkdir -p "${BINDIR}" "${STATE_DIR}" "${VAR_DIR}" "${TODO_DIR}" "${AGENT_DIR}"
install -m 0755 "${BIN_SRC}" "${BIN_DST}"
log "已安装 ${BIN_DST}"

# 欢迎头部 + 登录入口（用户级，对应 Linux 的 00-header 与 45-notice）
[ -f "${HEADER_SRC}" ] || die "缺少 ${HEADER_SRC}"
[ -f "${LOGIN_SRC}" ]  || die "缺少 ${LOGIN_SRC}"
install -m 0755 "${HEADER_SRC}" "${BINDIR}/motd-header"
install -m 0755 "${LOGIN_SRC}"  "${BINDIR}/motd-login"
log "已安装 ${BINDIR}/motd-header 与 ${BINDIR}/motd-login"

# banner.conf：只在缺失时落一份默认文案，绝不覆盖用户改过的
if [ -f "${TODO_DIR}/banner.conf" ]; then
    log "保留已有的 ${TODO_DIR}/banner.conf"
elif [ -f "${BANNER_SRC}" ]; then
    install -m 0644 "${BANNER_SRC}" "${TODO_DIR}/banner.conf"
    log "已安装 ${TODO_DIR}/banner.conf"
fi

[ -f "${TODO_FILE}" ] || : > "${TODO_FILE}"

# ---------------------------------------------------------------- 3. LaunchAgent
PLIST_PROTECTED_ENV=""
if [ "${SCAN_PROTECTED}" -eq 1 ]; then
    PLIST_PROTECTED_ENV="        <key>MOTD_NOTICE_GIT_PROTECTED</key>
        <string>1</string>"
    warn "已启用 TCC 保护目录扫描：请确认已给 ${BIN_DST} 授予「完全磁盘访问权限」，否则 collect 会卡住"
fi
cat > "${PLIST}" <<PLIST_EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key>
    <string>${LABEL}</string>
    <key>ProgramArguments</key>
    <array>
        <string>${BIN_DST}</string>
        <string>collect</string>
    </array>
    <key>EnvironmentVariables</key>
    <dict>
        <key>PATH</key>
        <string>/usr/local/bin:/opt/homebrew/bin:/usr/bin:/bin:/usr/sbin:/sbin:${BINDIR}</string>
        <key>MOTD_NOTICE_STATE_DIR</key>
        <string>${STATE_DIR}</string>
        <key>MOTD_NOTICE_VAR_DIR</key>
        <string>${VAR_DIR}</string>
        <key>MOTD_NOTICE_TODO_DIR</key>
        <string>${TODO_DIR}</string>
${PLIST_PROTECTED_ENV}
    </dict>
    <key>RunAtLoad</key>
    <true/>
    <key>StartInterval</key>
    <integer>${INTERVAL}</integer>
    <key>StandardOutPath</key>
    <string>${VAR_DIR}/collect.log</string>
    <key>StandardErrorPath</key>
    <string>${VAR_DIR}/collect.log</string>
</dict>
</plist>
PLIST_EOF
chmod 0644 "${PLIST}"
log "已写入 ${PLIST}"

# 先把可能已在跑的 LaunchAgent 停掉，再做首次采集 —— 两边同时 collect 会互相等锁。
if command -v launchctl >/dev/null 2>&1; then
    stop_agent || true
fi

# ---------------------------------------------------------------- 4. 首次采集
# 放在 bootstrap 之前：此刻没有后台采集在跑，不会和 RunAtLoad 抢锁。
log "执行首次采集（最多等 180 秒）..."
# 用 export 而不是「函数前置赋值」：后者的行为各家 sh 不一致，export 最稳。
export MOTD_NOTICE_STATE_DIR="${STATE_DIR}"
export MOTD_NOTICE_VAR_DIR="${VAR_DIR}"
export MOTD_NOTICE_TODO_DIR="${TODO_DIR}"
if run_bounded 180 "${BIN_DST}" collect; then
    log "首次采集完成"
else
    warn "首次采集未成功（稍后由 LaunchAgent 自动重试）"
fi

# ---------------------------------------------------------------- 5. 注册 LaunchAgent
if command -v launchctl >/dev/null 2>&1; then
    UID_NUM="$(id -u)"
    if launchctl bootstrap "gui/${UID_NUM}" "${PLIST}" 2>/dev/null; then
        log "LaunchAgent 已加载（每 ${INTERVAL} 秒采集一次）"
    elif launchctl load -w "${PLIST}" 2>/dev/null; then
        log "LaunchAgent 已加载（legacy load，每 ${INTERVAL} 秒采集一次）"
    else
        warn "LaunchAgent 加载失败，可手动执行：launchctl bootstrap gui/${UID_NUM} ${PLIST}"
    fi
else
    warn "没有 launchctl，跳过 LaunchAgent 注册（可手动跑 ${BIN_DST} collect）"
fi

# ---------------------------------------------------------------- 6. 登录钩子
if [ "${WITH_HOOK}" -eq 1 ]; then
    if [ -f "${ZPROFILE}" ]; then
        cp -p "${ZPROFILE}" "${ZPROFILE}.bak.$(date +%Y%m%d-%H%M%S)"
    fi
    if [ -f "${ZPROFILE}" ] && grep -qF "${HOOK_BEGIN}" "${ZPROFILE}"; then
        # 已有旧版钩子：先摘掉再写新版（升级路径）。
        # 用 cat > 而不是 mv，保住原文件的权限与属主。
        awk -v b="${HOOK_BEGIN}" -v e="${HOOK_END}" '
            $0 == b { skip = 1; next }
            $0 == e { skip = 0; next }
            skip != 1 { print }
        ' "${ZPROFILE}" > "${ZPROFILE}.new"
        cat "${ZPROFILE}.new" > "${ZPROFILE}"
        rm -f "${ZPROFILE}.new"
        log "已替换 ${ZPROFILE} 里的旧登录钩子"
    fi
    {
        printf '\n%s\n' "${HOOK_BEGIN}"
        printf '# 目录变量：登录 shell 一律导出，命令行里直接能用 motdctl add / list / done\n'
        printf 'export MOTD_NOTICE_STATE_DIR="%s"\n' "${STATE_DIR}"
        printf 'export MOTD_NOTICE_VAR_DIR="%s"\n' "${VAR_DIR}"
        printf 'export MOTD_NOTICE_TODO_DIR="%s"\n' "${TODO_DIR}"
        printf '# 登录横幅（欢迎头部 + 通知面板）：只在交互终端输出，避免污染脚本与管道\n'
        printf 'if [ -t 1 ] && [ -x "%s" ]; then\n' "${BINDIR}/motd-login"
        printf '    "%s" 2>/dev/null\n' "${BINDIR}/motd-login"
        printf 'fi\n'
        printf '%s\n' "${HOOK_END}"
    } >> "${ZPROFILE}"
    log "已写入登录钩子 ${ZPROFILE}"
else
    log "（--no-hook）不修改 ${ZPROFILE}"
fi

log "安装完成。"
log "  立即看横幅：  ${BINDIR}/motd-login（欢迎头部 + 通知面板）"
log "  git 采集：    默认只扫 ~/Projects、~/Developer、~/src、~/Code（~/Desktop 等受 TCC 保护，默认跳过）"
log "  改欢迎文案：  ${TODO_DIR}/banner.conf（改完重新登录即可；BANNER_LANG=cn|eng 可固定面板语言）"
log "  添加待办：    ${BIN_DST} add 2026-12-20 H \"描述\"（登录后已自动导出目录变量）"
log "  卸载：        ${SRC_DIR}/uninstall-darwin.sh"
