#!/bin/sh
# uninstall.sh —— 卸载分级 SSH 登录横幅系统
#
# 用法：
#   sudo ./uninstall.sh            卸载程序，保留待办与历史数据
#   sudo ./uninstall.sh --purge    连同 /etc/motd-notice 与 /var/lib/motd-notice 一并删除
set -eu

PREFIX="/usr/local"
BINDIR="${PREFIX}/bin"
MOTD_DIR="/etc/update-motd.d"
TODO_DIR="/etc/motd-notice"
LEGACY_TODO_DIR="/etc/motd.d"
VAR_DIR="/var/lib/motd-notice"
STATE_DIR="/run/motd-state"
UNIT_DIR="/etc/systemd/system"
TMPFILES_DIR="/etc/tmpfiles.d"

PURGE=0
if [ "${1:-}" = "--purge" ]; then
    PURGE=1
fi

# 之前被关闭执行位的脚本，恢复标准权限
NOISE_SCRIPTS="10-help-text 50-motd-news 50-landscape-sysinfo 91-contract-ua-esm-status 90-updates-available 92-unattended-upgrades 97-overlayroot 98-fsck-at-reboot 98-reboot-required"

log()  { printf '[uninstall] %s\n' "$*"; }
warn() { printf '[uninstall] 警告: %s\n' "$*" >&2; }

[ "$(id -u)" -eq 0 ] || { printf '[uninstall] 错误: 请用 root 运行\n' >&2; exit 1; }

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
LATEST_BACKUP="$(ls -1d /root/motd-backup-* 2>/dev/null | sort | head -1 || true)"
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

log "卸载完成。原脚本备份保留在 /root/motd-backup-* 下。"
