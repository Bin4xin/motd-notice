#!/bin/sh
# install.sh —— 安装分级 SSH 登录横幅系统
#
# 用法：
#   make && sudo ./install.sh [--user <name>] [--keep-legacy]
#
#   --user <name>  用户级产物（备份目录）落到 <name> 家目录并校正属主；
#                  目标 = --user > SUDO_USER > 执行身份；非 root 直接跑会自动 sudo 重入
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

# Linux：系统级安装（update-motd.d + systemd，需要 root）
# macOS：没有 update-motd.d / systemd / pam_exec，登录那一刻跑不了 render，
#        改走用户级安装（LaunchAgent 采集 + ~/.zprofile 渲染，免 root）
# 其它平台：不支持
case "$(uname -s)" in
    Linux) ;;
    Darwin)
        printf '[install] 检测到 macOS：改用用户级安装（免 root）→ install-darwin.sh\n'
        exec "$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)/install-darwin.sh" "$@"
        ;;
    *)
        printf '[install] 错误: motd-notice 仅支持 Linux 与 macOS，当前平台 %s 不支持\n' "$(uname -s)" >&2
        exit 1
        ;;
esac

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
TARGET_USER=""

log()  { printf '[install] %s\n' "$*"; }
warn() { printf '[install] 警告: %s\n' "$*" >&2; }
die()  { printf '[install] 错误: %s\n' "$*" >&2; exit 1; }

# ---------------------------------------------------------------- 0. 前置检查
# 非 root → sudo 重入（参数未解析、原样传递；重入后 SUDO_USER 即目标用户）；
# 非交互且无法免密 sudo → 优雅 fatal 并提示 sudo $0
if [ "$(id -u)" -ne 0 ]; then
    if sudo -n true 2>/dev/null; then
        exec sudo -n "$0" "$@"
    elif command -v sudo >/dev/null 2>&1 && [ -t 0 ]; then
        exec sudo "$0" "$@"
    else
        die "需要 root 权限但当前无法免密 sudo：请改用 sudo $0（或配置 NOPASSWD）"
    fi
fi

# ---------------------------------------------------------------- 参数解析
while [ $# -gt 0 ]; do
    case "$1" in
        --keep-legacy) KEEP_LEGACY=1; shift ;;
        --user)        [ $# -ge 2 ] || die "--user 需要用户名参数"; TARGET_USER="$2"; shift 2 ;;
        --user=*)      TARGET_USER="${1#--user=}"; shift ;;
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
BACKUP_DIR="${TARGET_HOME}/motd-backup-${STAMP}"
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

# cp -a 保留原属主（root）；目标非 root 时校正，避免其家目录出现 root 残留
if [ "${TARGET_USER}" != "root" ]; then
    chown -R "${TARGET_USER}:$(id -gn "${TARGET_USER}")" "${BACKUP_DIR}"
fi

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
