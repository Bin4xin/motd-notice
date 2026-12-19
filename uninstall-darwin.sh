#!/bin/sh
# uninstall-darwin.sh —— 卸载 macOS 用户级安装
#
# 用法：
#   ./uninstall-darwin.sh            卸载程序与登录钩子，保留待办与历史数据
#   ./uninstall-darwin.sh --purge    连同 ~/.config/motd-notice 与 ~/.local/state/motd-notice 一并删除
set -eu

LABEL="com.sentinel.motd-notice"
BINDIR="${HOME}/.local/bin"
BIN_DST="${BINDIR}/motdctl"
HEADER_DST="${BINDIR}/motd-header"
LOGIN_DST="${BINDIR}/motd-login"
BASE="${HOME}/.local/state/motd-notice"
VAR_DIR="${BASE}/var"
TODO_DIR="${HOME}/.config/motd-notice"
AGENT_DIR="${HOME}/Library/LaunchAgents"
PLIST="${AGENT_DIR}/${LABEL}.plist"
ZPROFILE="${HOME}/.zprofile"
HOOK_BEGIN="# >>> motd-notice (sentinel) >>>"
HOOK_END="# <<< motd-notice (sentinel) <<<"

PURGE=0

log()  { printf '[uninstall-darwin] %s\n' "$*"; }
warn() { printf '[uninstall-darwin] 警告: %s\n' "$*" >&2; }
die()  { printf '[uninstall-darwin] 错误: %s\n' "$*" >&2; exit 1; }

[ "$(uname -s)" = "Darwin" ] || die "本脚本只用于 macOS（当前 $(uname -s)）；Linux 请用 ./uninstall.sh"
[ "$(id -u)" -ne 0 ] || die "这是用户级卸载，请用普通用户运行（不要加 sudo）"

while [ $# -gt 0 ]; do
    case "$1" in
        --purge) PURGE=1; shift ;;
        *)       die "未知参数: $1" ;;
    esac
done

# ---------------------------------------------------------------- 1. 停用 LaunchAgent
if command -v launchctl >/dev/null 2>&1; then
    UID_NUM="$(id -u)"
    if launchctl print "gui/${UID_NUM}/${LABEL}" >/dev/null 2>&1; then
        launchctl bootout "gui/${UID_NUM}/${LABEL}" >/dev/null 2>&1 \
            || launchctl bootout "gui/${UID_NUM}" "${PLIST}" >/dev/null 2>&1 \
            || launchctl unload -w "${PLIST}" >/dev/null 2>&1 \
            || true
        if launchctl print "gui/${UID_NUM}/${LABEL}" >/dev/null 2>&1; then
            warn "LaunchAgent 仍在运行，可手动执行：launchctl bootout gui/${UID_NUM}/${LABEL}"
        else
            log "已停用 LaunchAgent"
        fi
    else
        log "LaunchAgent 未在运行（可能没装过）"
    fi
fi
rm -f "${PLIST}"

# ---------------------------------------------------------------- 2. 去掉登录钩子
if [ -f "${ZPROFILE}" ] && grep -qF "${HOOK_BEGIN}" "${ZPROFILE}"; then
    cp -p "${ZPROFILE}" "${ZPROFILE}.bak.$(date +%Y%m%d-%H%M%S)"
    awk -v b="${HOOK_BEGIN}" -v e="${HOOK_END}" '
        $0 == b { skip = 1; next }
        $0 == e { skip = 0; next }
        skip != 1 { print }
    ' "${ZPROFILE}" > "${ZPROFILE}.new"
    # 用 cat > 而不是 mv，保住原文件的权限与属主
    cat "${ZPROFILE}.new" > "${ZPROFILE}"
    rm -f "${ZPROFILE}.new"
    log "已从 ${ZPROFILE} 移除登录钩子（备份在 ${ZPROFILE}.bak.*）"
else
    log "${ZPROFILE} 里没有登录钩子，跳过"
fi

# ---------------------------------------------------------------- 3. 删除二进制
rm -f "${BIN_DST}" "${HEADER_DST}" "${LOGIN_DST}"
log "已删除 ${BIN_DST}、${HEADER_DST}、${LOGIN_DST}"

# ---------------------------------------------------------------- 4. 数据
if [ "${PURGE}" -eq 1 ]; then
    rm -rf "${TODO_DIR}" "${BASE}"
    log "--purge：已删除 ${TODO_DIR} 与 ${BASE}"
else
    log "保留待办清单 ${TODO_DIR} 与历史数据 ${BASE}（如需删除请加 --purge）"
fi

log "卸载完成。"
