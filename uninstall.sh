#!/bin/sh
# uninstall.sh —— 卸载分级 SSH 登录横幅系统
#
# 用法：
#   sudo ./uninstall.sh                 卸载程序，保留待办与历史数据
#   sudo ./uninstall.sh --purge         连同 /etc/motd-notice 与 /var/lib/motd-notice 一并删除
#   sudo ./uninstall.sh --user <name>   从 <name> 家目录找回备份（目标 = --user > SUDO_USER > 执行身份）
set -eu

# Linux：系统级卸载；macOS：用户级卸载（与 install.sh 同闸）
case "$(uname -s)" in
    Linux) ;;
    Darwin)
        printf '[uninstall] 检测到 macOS：改用用户级卸载 → uninstall-darwin.sh\n'
        exec "$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)/uninstall-darwin.sh" "$@"
        ;;
    *)
        printf '[uninstall] 错误: motd-notice 仅支持 Linux 与 macOS，当前平台 %s 不支持\n' "$(uname -s)" >&2
        exit 1
        ;;
esac

PREFIX="/usr/local"
BINDIR="${PREFIX}/bin"
MOTD_DIR="/etc/update-motd.d"
TODO_DIR="/etc/motd-notice"
LEGACY_TODO_DIR="/etc/motd.d"
VAR_DIR="/var/lib/motd-notice"
STATE_DIR="/run/motd-state"
UNIT_DIR="/etc/systemd/system"
TMPFILES_DIR="/etc/tmpfiles.d"

# 之前被关闭执行位的脚本，恢复标准权限
NOISE_SCRIPTS="10-help-text 50-motd-news 50-landscape-sysinfo 91-contract-ua-esm-status 90-updates-available 92-unattended-upgrades 97-overlayroot 98-fsck-at-reboot 98-reboot-required"

log()  { printf '[uninstall] %s\n' "$*"; }
warn() { printf '[uninstall] 警告: %s\n' "$*" >&2; }
die()  { printf '[uninstall] 错误: %s\n' "$*" >&2; exit 1; }

# 非 root → sudo 重入（参数未解析、原样传递）；非交互且无法免密 → 优雅 fatal
if [ "$(id -u)" -ne 0 ]; then
    if sudo -n true 2>/dev/null; then
        exec sudo -n "$0" "$@"
    elif command -v sudo >/dev/null 2>&1 && [ -t 0 ]; then
        exec sudo "$0" "$@"
    else
        die "需要 root 权限但当前无法免密 sudo：请改用 sudo $0（或配置 NOPASSWD）"
    fi
fi

PURGE=0
TARGET_USER=""
while [ $# -gt 0 ]; do
    case "$1" in
        --purge) PURGE=1; shift ;;
        --user)  [ $# -ge 2 ] || die "--user 需要用户名参数"; TARGET_USER="$2"; shift 2 ;;
        --user=*) TARGET_USER="${1#--user=}"; shift ;;
        *) die "未知参数: $1" ;;
    esac
done

# 目标用户解析（--user > SUDO_USER > 执行身份，getent 校验）
if [ -z "${TARGET_USER}" ]; then
    TARGET_USER="$(id -un)"
    if [ -n "${SUDO_USER:-}" ] && [ "${SUDO_USER}" != "root" ]; then
        TARGET_USER="${SUDO_USER}"
    fi
fi
TARGET_HOME="$(getent passwd "${TARGET_USER}" 2>/dev/null | cut -d: -f6 || true)"
[ -n "${TARGET_HOME}" ] || die "目标用户不存在: ${TARGET_USER}（getent 无法解析）"

# ---------------------------------------------------------------- 1. 停用定时器
if command -v systemctl >/dev/null 2>&1; then
    log "停止并禁用定时器 ..."
    systemctl disable --now motd-collect.timer 2>/dev/null || warn "定时器停止失败（可能未安装）"
    systemctl stop motd-collect.service 2>/dev/null || true
fi

# ---------------------------------------------------------------- 2. 删除文件
log "删除横幅入口与单元 ..."
rm -f "${MOTD_DIR}/45-notice"
rm -f "${UNIT_DIR}/motd-collect.service"
rm -f "${UNIT_DIR}/motd-collect.timer"
rm -f "${TMPFILES_DIR}/motd-notice.conf"
rm -f "${BINDIR}/motdctl"

log "恢复噪声脚本的执行位 ..."
for name in ${NOISE_SCRIPTS}; do
    path="${MOTD_DIR}/${name}"
    if [ -e "${path}" ]; then
        chmod 0755 "${path}"
        log "  已恢复 ${name}"
    fi
done

# 从最早一次备份里取回原始的 00-header（最早的那份才是未被改动的原件）
# 目标家目录优先；没有再回退 /root（历史安装的备份位置）
BACKUP_HOME="${TARGET_HOME}"
LATEST_BACKUP="$(ls -1d "${TARGET_HOME}"/motd-backup-* 2>/dev/null | sort | head -1 || true)"
if [ -z "${LATEST_BACKUP}" ]; then
    BACKUP_HOME="/root"
    LATEST_BACKUP="$(ls -1d /root/motd-backup-* 2>/dev/null | sort | head -1 || true)"
fi
if [ -n "${LATEST_BACKUP}" ] && [ -e "${LATEST_BACKUP}/00-header" ]; then
    cp -a "${LATEST_BACKUP}/00-header" "${MOTD_DIR}/00-header"
    chmod 0755 "${MOTD_DIR}/00-header"
    log "已从 ${LATEST_BACKUP} 恢复原始的 00-header"
fi

log "删除状态目录 ${STATE_DIR} ..."
rm -rf "${STATE_DIR}"

if [ "${PURGE}" -eq 1 ]; then
    log "--purge：删除待办与历史数据 ..."
    rm -rf "${TODO_DIR}" "${VAR_DIR}"
    rm -rf "${LEGACY_TODO_DIR}"
else
    log "保留待办清单 ${TODO_DIR} 与历史数据 ${VAR_DIR}（如需删除请加 --purge）"
fi

if command -v systemctl >/dev/null 2>&1; then
    systemctl daemon-reload || warn "daemon-reload 失败"
    systemctl reset-failed motd-collect.service 2>/dev/null || true
fi

log "卸载完成。原脚本备份保留在 ${BACKUP_HOME}/motd-backup-* 下。"
