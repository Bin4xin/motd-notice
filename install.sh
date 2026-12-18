#!/bin/sh
# install.sh —— 安装分级 SSH 登录横幅系统
#
# 用法：
#   make && sudo ./install.sh
#
# 安装内容：
#   /usr/local/bin/motdctl            单二进制（collect/render/add/done/list）
#   /etc/update-motd.d/45-notice      横幅入口（仅 exec motdctl render）
#   /etc/update-motd.d/00-header      简化版头部
#   /etc/systemd/system/motd-collect.service
#   /etc/systemd/system/motd-collect.timer
#   /etc/tmpfiles.d/motd-notice.conf  /run/motd-state 开机重建
#   /etc/motd-notice/todo.list        待办清单
#   /etc/motd-notice/banner.conf      登录横幅文案
#   /var/lib/motd-notice/             持久化状态（last-seen / seen-ips / disk.log）
set -eu

PREFIX="/usr/local"
BINDIR="${PREFIX}/bin"
SRC_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
FILES_DIR="${SRC_DIR}/files"
BUILD_DIR="${SRC_DIR}/build"

BIN_SRC="${BUILD_DIR}/motdctl"
BIN_DST="${BINDIR}/motdctl"

MOTD_DIR="/etc/update-motd.d"
# 数据目录刻意不放在 /etc/motd.d 下：pam_motd 1.7 登录时会把该目录里的
# 文件原样打印到横幅里（/etc/pam.d/sshd 的 pam_motd.so noupdate）。
TODO_DIR="/etc/motd-notice"
LEGACY_TODO_DIR="/etc/motd.d"
TODO_FILE="${TODO_DIR}/todo.list"
BANNER_CONF="${TODO_DIR}/banner.conf"
VAR_DIR="/var/lib/motd-notice"
STATE_DIR="/run/motd-state"

UNIT_DIR="/etc/systemd/system"
TMPFILES_DIR="/etc/tmpfiles.d"

# 一律关闭的噪声脚本（保留：85-fwupd 91-release-upgrade 95-hwe-eol）
NOISE_SCRIPTS="10-help-text 50-motd-news 50-landscape-sysinfo 91-contract-ua-esm-status"

# 与本系统面板内容重复的旧脚本，默认也关闭：
#   90-updates-available  重复「待安装更新」，还会打印大段 ESM 文字
#   92-unattended-upgrades 重复更新提示
#   98-reboot-required   重复「需要重启」
#   98-fsck-at-reboot    重复「需要 fsck」
#   97-overlayroot       只在 overlay 场景有意义，这里纯噪声
# 需要保留时传 --keep-legacy。
LEGACY_SCRIPTS="90-updates-available 92-unattended-upgrades 97-overlayroot 98-fsck-at-reboot 98-reboot-required"
KEEP_LEGACY=0
if [ "${1:-}" = "--keep-legacy" ]; then
    KEEP_LEGACY=1
fi

log()  { printf '[install] %s\n' "$*"; }
warn() { printf '[install] 警告: %s\n' "$*" >&2; }
die()  { printf '[install] 错误: %s\n' "$*" >&2; exit 1; }

# ---------------------------------------------------------------- 0. 前置检查
[ "$(id -u)" -eq 0 ] || die "请用 root 运行（sudo ./install.sh）"
[ -d "${FILES_DIR}" ] || die "找不到 files 目录：${FILES_DIR}"

if [ ! -x "${BIN_SRC}" ]; then
    log "未找到已编译的二进制，尝试执行 make ..."
    if command -v make >/dev/null 2>&1; then
        ( cd "${SRC_DIR}" && make ) || die "编译失败"
    else
        die "缺少 ${BIN_SRC}，且系统上没有 make，请先手动编译：cc -O2 -Wall -Wextra -std=c11 -o ${BIN_SRC} ${SRC_DIR}/src/motdctl.c"
    fi
fi
[ -x "${BIN_SRC}" ] || die "编译产物不可执行：${BIN_SRC}"

# ---------------------------------------------------------------- 1. 备份原有脚本
STAMP="$(date +%Y%m%d-%H%M%S)"
BACKUP_DIR="/root/motd-backup-${STAMP}"
mkdir -p "${BACKUP_DIR}"
log "备份目录：${BACKUP_DIR}"

for name in 00-header ${NOISE_SCRIPTS} ${LEGACY_SCRIPTS}; do
    path="${MOTD_DIR}/${name}"
    [ -e "${path}" ] || continue
    # 已经是本工具装上去的简化版就不再重复备份，避免备份链被覆盖
    if [ "${name}" = "00-header" ] && grep -q "MOTD-NOTICE-SIMPLIFIED-HEADER" "${path}" 2>/dev/null; then
        log "跳过备份 ${path}（已由本工具安装的简化版）"
        continue
    fi
    cp -a "${path}" "${BACKUP_DIR}/${name}" 2>/dev/null \
        || cp -L "${path}" "${BACKUP_DIR}/${name}"
    log "已备份 ${path}"
done

# ---------------------------------------------------------------- 2. 目录
log "创建目录 ..."
install -d -m 0755 -o root -g root "${BINDIR}"
install -d -m 0755 -o root -g root "${TODO_DIR}"
install -d -m 0755 -o root -g root "${VAR_DIR}"
install -d -m 0755 -o root -g root "${STATE_DIR}"
# 最小容器/非 systemd 环境（如 ubuntu:24.04 docker）默认没有这两个目录
install -d -m 0755 -o root -g root "${UNIT_DIR}"
install -d -m 0755 -o root -g root "${TMPFILES_DIR}"

# ---------------------------------------------------------------- 3. 安装二进制与文件
log "安装二进制 ${BIN_DST} ..."
install -m 0755 -o root -g root "${BIN_SRC}" "${BIN_DST}"

log "安装横幅入口 ${MOTD_DIR}/45-notice ..."
install -m 0755 -o root -g root "${FILES_DIR}/45-notice" "${MOTD_DIR}/45-notice"

log "安装简化版 ${MOTD_DIR}/00-header ..."
install -m 0755 -o root -g root "${FILES_DIR}/00-header" "${MOTD_DIR}/00-header"

log "安装 systemd 单元 ..."
install -m 0644 -o root -g root "${FILES_DIR}/motd-collect.service" "${UNIT_DIR}/motd-collect.service"
install -m 0644 -o root -g root "${FILES_DIR}/motd-collect.timer"   "${UNIT_DIR}/motd-collect.timer"

log "安装 tmpfiles 配置 ..."
install -m 0644 -o root -g root "${FILES_DIR}/motd-notice.conf" "${TMPFILES_DIR}/motd-notice.conf"

# 旧版本把数据放在 /etc/motd.d 下，会被 pam_motd 原样打印到登录横幅里，
# 这里先迁移到 /etc/motd-notice，再清理旧目录。
if [ -d "${LEGACY_TODO_DIR}" ]; then
    for f in todo.list banner.conf .todo.lock; do
        if [ -f "${LEGACY_TODO_DIR}/${f}" ]; then
            if [ ! -f "${TODO_DIR}/${f}" ]; then
                mv "${LEGACY_TODO_DIR}/${f}" "${TODO_DIR}/${f}"
                log "已迁移 ${LEGACY_TODO_DIR}/${f} -> ${TODO_DIR}/${f}"
            else
                rm -f "${LEGACY_TODO_DIR}/${f}"
                log "已移除重复的 ${LEGACY_TODO_DIR}/${f}"
            fi
        fi
    done
    rmdir "${LEGACY_TODO_DIR}" 2>/dev/null && log "已删除空目录 ${LEGACY_TODO_DIR}"
fi

if [ ! -f "${TODO_FILE}" ]; then
    install -m 0644 -o root -g root /dev/null "${TODO_FILE}"
    log "已创建待办清单 ${TODO_FILE}"
fi

# 横幅文案配置：已存在则保留用户自己的修改
if [ ! -f "${BANNER_CONF}" ]; then
    install -m 0644 -o root -g root "${FILES_DIR}/banner.conf" "${BANNER_CONF}"
    log "已创建横幅文案配置 ${BANNER_CONF}"
fi

# ---------------------------------------------------------------- 4. 关闭噪声脚本
log "关闭噪声脚本的执行位 ..."
for name in ${NOISE_SCRIPTS}; do
    path="${MOTD_DIR}/${name}"
    if [ -e "${path}" ]; then
        chmod -x "${path}"
        log "  已停用 ${name}"
    else
        warn "  ${name} 不存在，跳过"
    fi
done

if [ "${KEEP_LEGACY}" -eq 0 ]; then
    log "关闭与面板重复的旧脚本 ..."
    for name in ${LEGACY_SCRIPTS}; do
        path="${MOTD_DIR}/${name}"
        if [ -e "${path}" ]; then
            chmod -x "${path}"
            log "  已停用 ${name}"
        fi
    done
else
    log "（--keep-legacy）保留与面板重复的旧脚本"
fi

# ---------------------------------------------------------------- 5. systemd
if command -v systemctl >/dev/null 2>&1; then
    log "重载 systemd 并启用定时器 ..."
    systemctl daemon-reload
    systemctl enable --now motd-collect.timer

    if command -v systemd-tmpfiles >/dev/null 2>&1; then
        systemd-tmpfiles --create "${TMPFILES_DIR}/motd-notice.conf" || warn "tmpfiles 创建失败"
    fi

    systemctl start motd-collect.service || warn "首次采集失败，稍后由定时器重试"
else
    warn "未检测到 systemd，跳过单元注册"
fi

# ---------------------------------------------------------------- 6. 首次采集
log "执行首次采集 ..."
"${BIN_DST}" collect || warn "采集返回非零"

log "安装完成。"
log "  立即查看横幅： ${BIN_DST} render"
log "  添加待办：     ${BIN_DST} add 2026-12-20 H \"描述\""
log "  查看待办：     ${BIN_DST} list"
log "  卸载：         sudo ${SRC_DIR}/uninstall.sh"
