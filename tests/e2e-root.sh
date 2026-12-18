#!/bin/sh
# tests/e2e-root.sh —— 写入路径端到端自检（必须 root）
#
# 用法: sudo sh tests/e2e-root.sh [motdctl 路径]      默认 /usr/local/bin/motdctl
#
# 覆盖 tests/smoke.sh 刻意不碰的写入路径: collect 落盘、add 追加、list 排序与标签、
# done 按序号删除、损坏行提示、root 下的 render、systemd 定时器状态。
#
# 会真实读写 /etc/motd-notice/todo.list 与 /var/lib/motd-notice/last-seen:
# 先整份备份（cp -p，连权限与属主一起），结束（成功、失败、中断）时原样恢复，
# 并校验恢复结果与备份逐字节一致。不动 banner.conf、disk.log、seen-ips 与 systemd 单元。

BIN="${1:-/usr/local/bin/motdctl}"
TODO_DIR=/etc/motd-notice
TODO_FILE=$TODO_DIR/todo.list
VAR_DIR=/var/lib/motd-notice
LAST_SEEN=$VAR_DIR/last-seen
STATE_DIR=/run/motd-state

if [ "$(id -u)" -ne 0 ]; then
    echo "需要 root: sudo sh tests/e2e-root.sh" >&2
    exit 2
fi
if [ ! -x "$BIN" ]; then
    echo "找不到可执行文件: $BIN" >&2
    exit 2
fi

. "$(dirname "$0")/lib.sh"

# ---- 目录准备 --------------------------------------------------------
# 全新机器（CI Stage 6 在 ./install.sh 之前跑本脚本）上这三个目录都还不存在：
# collect 落盘 / render 写 last-seen / 本脚本写 todo.list 都会因此失败。
# install.sh 之后也会创建同样的目录，这里提前建不产生副作用。
mkdir -p "$TODO_DIR" "$VAR_DIR" "$STATE_DIR"

# ---- 备份与恢复 ------------------------------------------------------

[ -f "$TODO_FILE" ] && cp -p "$TODO_FILE" "$TMP/todo.list"
[ -f "$LAST_SEEN" ] && cp -p "$LAST_SEEN" "$TMP/last-seen"
ORIG_STAT="$(stat -c '%a %U:%G' "$TODO_FILE" 2>/dev/null || echo none)"

restore() {
    if [ -f "$TMP/todo.list" ]; then
        cp -p "$TMP/todo.list" "$TODO_FILE"
    else
        rm -f "$TODO_FILE"
    fi
    if [ -f "$TMP/last-seen" ]; then
        cp -p "$TMP/last-seen" "$LAST_SEEN"
    else
        rm -f "$LAST_SEEN"
    fi
}

cleanup() {
    restore
    rm -rf "$TMP"
}
trap cleanup EXIT
trap 'exit 130' INT TERM

# ---- 场景准备: 从空清单开始，断言才确定 ------------------------------

: > "$TODO_FILE"
chmod 0644 "$TODO_FILE"

D_OVERDUE="$(date -d '-2 days' +%F)"
D_TODAY="$(date +%F)"
D_LATER="$(date -d '+30 days' +%F)"

# ---- collect ---------------------------------------------------------

run collect
expect "collect：exit 0" 0 out

missing=""
for f in 00-meta 10-reboot 11-fsck 20-backup 21-disk 30-failed-units \
         31-cert-expiry 40-updates 41-ssh-fail 42-lastlog 50-git 51-cron; do
    [ -s "$STATE_DIR/$f" ] || missing="$missing $f"
done
if [ -z "$missing" ]; then
    ok "collect：12 个状态文件都在且非空"
else
    bad "collect：12 个状态文件都在且非空" "缺失或为空:$missing"
fi

# ---- add -------------------------------------------------------------

run add "$D_OVERDUE" H 整理备份配置
expect "add：追加第一条（双语回执）" 0 out "+已添加待办" "+todo added" "~err"

run add "$D_TODAY" M 今日到期项
expect "add：追加第二条" 0 out "+已添加待办" "+todo added" "~err"

run add "$D_LATER" L 稍后处理
expect "add：追加第三条" 0 out "+已添加待办" "+todo added" "~err"

run add -l eng "$D_LATER" L english only
expect "add -l eng：回执只出英文" 0 out "+todo added" "-已添加待办" "~err"

n=$(wc -l < "$TODO_FILE")
if [ "$n" -eq 4 ]; then
    ok "todo.list 有 4 行"
else
    bad "todo.list 有 4 行" "实际 $n 行"
fi

mode=$(stat -c '%a %U:%G' "$TODO_FILE")
if [ "$mode" = "644 root:root" ]; then
    ok "todo.list 权限与属主是 644 root:root"
else
    bad "todo.list 权限与属主是 644 root:root" "实际 $mode"
fi

# ---- list：排序与标签 ------------------------------------------------

run list -l cn
expect "list -l cn：exit 0，列出 4 条" 0 out "+ 1." "+ 4." "~err"

l1=$(sed -n 1p "$TMP/out")
l2=$(sed -n 2p "$TMP/out")
l3=$(sed -n 3p "$TMP/out")
l4=$(sed -n 4p "$TMP/out")
case "$l1" in
    *"[逾期]"*"$D_OVERDUE"*) ok "list：逾期排第一" ;;
    *) bad "list：逾期排第一" "首行: $l1" ;;
esac
case "$l2" in
    *"[今天]"*"$D_TODAY"*) ok "list：今天排第二" ;;
    *) bad "list：今天排第二" "第二行: $l2" ;;
esac
case "$l3$l4" in
    *"[稍后]"*"$D_LATER"*) ok "list：稍后排最后" ;;
    *) bad "list：稍后排最后" "后两行: $l3 / $l4" ;;
esac

run list -l eng
expect "list -l eng：英文标签，无中文提示" 0 out "+[overdue]" "+[today]" "+[later]" "-[逾期]" "-（没有待办）" "-提示：" "~err"

run list -l cn
expect "list -l cn：中文标签，无英文提示" 0 out "+[逾期]" "+[稍后]" "-[overdue]" "-note:" "~err"

# 标签跟随横幅语言: -l > MOTD_NOTICE_LANG > locale > 中文

runenv LC_ALL= LC_MESSAGES= LANG=en_US.UTF-8 -- list
expect "list（LANG=en_US）：英文标签" 0 out "+[overdue]" "+[today]" "-[逾期]" "-[今天]" "~err"

runenv LANG=en_US.UTF-8 MOTD_NOTICE_LANG=cn -- list
expect "list（MOTD_NOTICE_LANG=cn 压过 locale）：中文标签" 0 out "+[逾期]" "-[overdue]" "~err"

runenv LANG=zh_CN.UTF-8 MOTD_NOTICE_LANG=eng -- list
expect "list（MOTD_NOTICE_LANG=eng 压过 locale）：英文标签" 0 out "+[overdue]" "-[逾期]" "~err"

runenv LANG=zh_CN.UTF-8 MOTD_NOTICE_LANG=cn -- list -l eng
expect "list（-l eng 压过 MOTD_NOTICE_LANG）：英文标签" 0 out "+[overdue]" "-[逾期]" "~err"

runenv -i -- list
expect "list（env -i，登录路径）：回退中文标签" 0 out "+[逾期]" "-[overdue]" "~err"

# ---- 横幅语言（show 只读，不碰 last-seen）----------------------------

runenv NO_COLOR=1 LC_ALL= LC_MESSAGES= LANG=en_US.UTF-8 -- show
expect "show（LANG=en_US）：英文横幅 + 英文标签" 0 out "+(" "+[overdue]" "+Todo" "-（" "-[逾期]" "-需要处理" "-有变化" "-待办" "~err"

runenv NO_COLOR=1 LC_ALL= LC_MESSAGES= LANG=zh_CN.UTF-8 -- show
expect "show（LANG=zh_CN）：中文横幅 + 中文标签" 0 out "+（" "+[逾期]" "+待办" "-[overdue]" "-Todo" "-Needs attention" "-Changes" "~err"

runenv NO_COLOR=1 LANG=en_US.UTF-8 MOTD_NOTICE_LANG=cn -- show -l eng
expect "show（-l eng 压过 MOTD_NOTICE_LANG）：英文横幅" 0 out "+(" "+[overdue]" "-（" "-[逾期]" "~err"

# ---- done ------------------------------------------------------------

run done 1
expect "done 1：删除逾期那条（双语回执）" 0 out "+已完成待办 #1" "+todo #1 done" "~err"

n=$(wc -l < "$TODO_FILE")
if [ "$n" -eq 3 ]; then
    ok "done 后 todo.list 剩 3 行"
else
    bad "done 后 todo.list 剩 3 行" "实际 $n 行"
fi
if grep -qF "$D_OVERDUE" "$TODO_FILE"; then
    bad "done 删掉的正是逾期那条" "文件里仍有 $D_OVERDUE"
else
    ok "done 删掉的正是逾期那条"
fi
if grep -qF "$D_TODAY" "$TODO_FILE" && grep -qF "$D_LATER" "$TODO_FILE"; then
    ok "done 没有动其它条目"
else
    bad "done 没有动其它条目" "缺少 $D_TODAY 或 $D_LATER"
fi

run done 99
expect "done 99：越界序号报错" 1 err "+没有序号为 99 的待办" "+no todo with index 99" "~out"

# ---- 损坏行 ----------------------------------------------------------

printf 'this is not a todo line\n' >> "$TODO_FILE"

run list
expect "list：损坏行提示（双语）" 0 out "+格式损坏" "+malformed" "~err"

run list -l eng
expect "list -l eng：损坏行提示只出英文" 0 out "+malformed" "-格式损坏" "~err"

# ---- 残留检查 --------------------------------------------------------

leftover=$(ls -A "$TODO_DIR" | grep -v -x -e 'todo.list' -e 'banner.conf' -e '.todo.lock' || true)
if [ -z "$leftover" ]; then
    ok "$TODO_DIR 里没有临时文件残留"
else
    bad "$TODO_DIR 里没有临时文件残留" "多出: $leftover"
fi

# ---- render（root）与定时器 -----------------------------------------

run render
expect "render（root）：exit 0" 0 out "~err"
if [ -s "$TMP/out" ]; then
    ok "render（root）：输出了横幅"
else
    bad "render（root）：输出了横幅" "stdout 为空"
fi

if command -v systemctl >/dev/null 2>&1; then
    if [ "$(systemctl is-active motd-collect.timer 2>/dev/null)" = "active" ]; then
        ok "motd-collect.timer 处于 active"
    else
        bad "motd-collect.timer 处于 active" "实际 $(systemctl is-active motd-collect.timer 2>&1)"
    fi
    if [ "$(systemctl is-enabled motd-collect.timer 2>/dev/null)" = "enabled" ]; then
        ok "motd-collect.timer 处于 enabled"
    else
        bad "motd-collect.timer 处于 enabled" "实际 $(systemctl is-enabled motd-collect.timer 2>&1)"
    fi
else
    skipc "motd-collect.timer" "没有 systemctl"
fi

# ---- 恢复校验 --------------------------------------------------------

restore

if [ -f "$TMP/todo.list" ]; then
    if cmp -s "$TMP/todo.list" "$TODO_FILE"; then
        ok "todo.list 已恢复（与备份逐字节一致）"
    else
        bad "todo.list 已恢复（与备份逐字节一致）" "内容不同"
    fi
    now_stat=$(stat -c '%a %U:%G' "$TODO_FILE")
    if [ "$now_stat" = "$ORIG_STAT" ]; then
        ok "todo.list 权限与属主恢复原样"
    else
        bad "todo.list 权限与属主恢复原样" "原 $ORIG_STAT，现 $now_stat"
    fi
else
    if [ ! -e "$TODO_FILE" ]; then
        ok "todo.list 原本不存在，已删除"
    else
        bad "todo.list 原本不存在，已删除" "文件仍在"
    fi
fi

if [ -f "$TMP/last-seen" ]; then
    if cmp -s "$TMP/last-seen" "$LAST_SEEN"; then
        ok "last-seen 已恢复（与备份逐字节一致）"
    else
        bad "last-seen 已恢复（与备份逐字节一致）" "内容不同"
    fi
else
    if [ ! -e "$LAST_SEEN" ]; then
        ok "last-seen 原本不存在，已删除"
    else
        bad "last-seen 原本不存在，已删除" "文件仍在"
    fi
fi

summary
