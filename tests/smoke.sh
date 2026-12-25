#!/bin/sh
# tests/smoke.sh —— 冒烟清单（docs/01-SKILL.md「构建与验证」的自动化版本）
#
# 用法:
#   sh tests/smoke.sh [motdctl 路径]      默认 build/motdctl
#   make check                            等价于跑这个脚本
#
# 全部用例都不写系统文件:
#   - add 只跑到「日期 / 优先级非法」「描述为空」或「缺参数」为止，不会写系统的
#     todo.list（回归用例把 MOTD_NOTICE_TODO_DIR 指到临时目录）;
#   - done 只用非法序号，不读也不删;
#   - render 只在非 root 下跑（root 下它会更新 last-seen）。
# 写入路径（add / done / list 真落盘到系统文件）由 tests/e2e-root.sh 覆盖；
# 本脚本的 add 往返用例只写 $TMP 下的临时目录。
# 任何一条不符合期望，退出码非 0。

BIN="${1:-build/motdctl}"
if [ ! -x "$BIN" ]; then
    echo "找不到可执行文件: $BIN（先 make）" >&2
    exit 2
fi

. "$(dirname "$0")/lib.sh"

trap 'rm -rf "$TMP"' EXIT
trap 'exit 130' INT TERM

# ---- 帮助 ------------------------------------------------------------

run --help
expect "总览：默认中英各一整块" 0 out "+用法:" "+Usage:" "~err"

run --help -l eng
expect "--help -l eng：只出英文" 0 out "+Tiered SSH login banner" "-用法:" "~err"

run -l eng --help
expect "-l eng --help：只出英文" 0 out "+Tiered SSH login banner" "-用法:" "~err"

run --lang=eng --help
expect "--lang=eng --help：只出英文" 0 out "+Tiered SSH login banner" "-用法:" "~err"

run --help -l cn
expect "--help -l cn：只出中文" 0 out "+用法:" "-Usage:" "~err"

run -l cn help add
expect "-l cn help add：中文页面" 0 out "+motdctl add —— 追加一条待办" "-Append a todo item" "~err"

run help add -l eng
expect "help add -l eng：英文页面" 0 out "+motdctl add -- Append a todo item" "-追加一条待办" "~err"

run add about -l eng
expect "add about -l eng：英文页面" 0 out "+motdctl add -- Append a todo item" "-追加一条待办" "~err"

run --version
expect "--version" 0 out "+motdctl 1.0.0" "~err"

# ---- 用法错误 --------------------------------------------------------

run
expect "无参数：总览到 stderr" 2 err "+用法:" "+Usage:" "~out"

run -l
expect "-l 缺参数：中英各一行" 2 err "+选项 -l 需要参数" "+option -l requires an argument" "~out"

run -l bogus --help
expect "-l 非法值：回退双语并提示" 0 err "+忽略非法语言值: bogus" "+ignoring invalid language value: bogus"

run -l eng bogus
expect "未知子命令（-l 在前）：英文" 2 err "+unknown subcommand: bogus" "-未知子命令" "~out"

run bogus -l eng
expect "未知子命令（-l 在后）：英文" 2 err "+unknown subcommand: bogus" "-未知子命令" "~out"

run add
expect "add 缺参数：中文页面到 stderr" 2 err "+motdctl add —— 追加一条待办" "~out"

run add -l eng
expect "add -l eng：英文页面到 stderr" 2 err "+motdctl add -- Append a todo item" "-追加一条待办" "~out"

run done
expect "done 缺参数：中文页面到 stderr" 2 err "+motdctl done —— 完成一条待办" "~out"

run done abc
expect "done 非法序号：双语" 2 err "+序号无效：abc" "+invalid index: abc" "~out"

run done abc -l eng
expect "done abc -l eng：只出英文" 2 err "+invalid index: abc" "-序号无效" "~out"

run done abc --lang=eng
expect "done abc --lang=eng：只出英文" 2 err "+invalid index: abc" "-序号无效" "~out"

run add 2026-13-45 H x
expect "add 非法日期：双语" 2 err "+日期格式错误" "+invalid date format" "~out"

run add 2026-12-20 X x
expect "add 非法优先级：双语" 2 err "+优先级只能是 H、M 或 L" "+priority must be H, M or L" "~out"

# ---- -l 的位置规则 ---------------------------------------------------

# 日期、优先级之前: -l 生效（用非法优先级停在写文件之前）
run add -l eng 2026-12-20 X x
expect "add -l eng（日期之前）：只出英文" 2 err "+priority must be H, M or L: X" "-优先级只能是" "~out"

run add 2026-12-20 -l eng X x
expect "add -l eng（优先级之前）：只出英文" 2 err "+priority must be H, M or L: X" "-优先级只能是" "~out"

# 描述区: -l 是描述的一部分，不生效（仍然双语）
run add 2026-12-20 X -l eng
expect "add 描述区里的 -l：不生效，仍双语" 2 err "+优先级只能是 H、M 或 L：X" "+priority must be H, M or L: X" "~out"

# ---- 只读子命令 ------------------------------------------------------

run list
expect "list" 0 out "~err"

run list -l eng
expect "list -l eng：不出中文提示" 0 out "-（没有待办）" "-提示：" "~err"

run list -l cn
expect "list -l cn：不出英文提示" 0 out "-(no todo items)" "-note:" "~err"

# 标签本身跟随横幅语言（-l > MOTD_NOTICE_LANG > locale > 中文）；
# 这里清单是空的，标签断言放在 tests/e2e-root.sh 里。

run show
expect "show" 0 out "~err"

# ---- 横幅语言（show 只读，不碰 last-seen）----------------------------
#
# 状态行永远是最后一行，中文用全角括号「（…）」包，英文用半角「(...)」。
# 断言只看语言标记，不看具体内容，所以不依赖本机采集到了什么。

runenv -i -- show
expect "show（env -i，登录路径）：回退中文" 0 out "+（" "-everything else is fine" "-next run" "-last login" "~err"

runenv NO_COLOR=1 LC_ALL= LC_MESSAGES= LANG=en_US.UTF-8 -- show
expect "show（LANG=en_US）：英文横幅" 0 out "+(" "-（" "-其余一切正常" "-下次计划" "-上次登录" "-与上次相同" "-需要处理" "-有变化" "~err"

# 英文文案里的箭头必须是「→」: 写成 ASCII 的 -> 会被渲染前的转义变成「-\>」。
# 只看磁盘那一行，本机没有触发磁盘条目时跳过。
if grep -qF 'disk /' "$TMP/out"; then
    if grep -F 'disk /' "$TMP/out" | grep -qF -- '-\>'; then
        bad "英文磁盘条目不出现被转义的箭头" "输出里有 -\\>: $(grep -F 'disk /' "$TMP/out" | head -n 1)"
    else
        ok "英文磁盘条目不出现被转义的箭头"
    fi
else
    skipc "英文磁盘条目不出现被转义的箭头" "本机没有触发磁盘条目"
fi

runenv NO_COLOR=1 LC_ALL= LC_MESSAGES= LANG=zh_CN.UTF-8 -- show
expect "show（LANG=zh_CN）：中文横幅" 0 out "+（" "-everything else is fine" "-next run" "-last login" "-same as last time" "-Needs attention" "-Changes" "~err"

runenv NO_COLOR=1 LC_ALL= LC_MESSAGES= LANG=C -- show
expect "show（LANG=C）：回退中文" 0 out "+（" "-everything else is fine" "-next run" "~err"

runenv NO_COLOR=1 LC_ALL=zh_CN.UTF-8 LANG=en_US.UTF-8 -- show
expect "show（LC_ALL 压过 LANG）：中文横幅" 0 out "+（" "-everything else is fine" "~err"

runenv NO_COLOR=1 LANG=en_US.UTF-8 MOTD_NOTICE_LANG=cn -- show
expect "show（MOTD_NOTICE_LANG=cn 压过 locale）：中文横幅" 0 out "+（" "-everything else is fine" "-next run" "~err"

runenv NO_COLOR=1 LANG=zh_CN.UTF-8 MOTD_NOTICE_LANG=eng -- show
expect "show（MOTD_NOTICE_LANG=eng 压过 locale）：英文横幅" 0 out "+(" "-（" "-下次计划" "-上次登录" "~err"

runenv NO_COLOR=1 LC_ALL= LC_MESSAGES= LANG=zh_CN.UTF-8 MOTD_NOTICE_LANG=bogus -- show
expect "show（MOTD_NOTICE_LANG 非法值）：忽略并按 locale 走" 0 out "+（" "-everything else is fine" "~err"

runenv NO_COLOR=1 LANG=en_US.UTF-8 MOTD_NOTICE_LANG=cn -- show -l eng
expect "show（-l eng 压过 MOTD_NOTICE_LANG）：英文横幅" 0 out "+(" "-（" "-下次计划" "~err"

runenv NO_COLOR=1 LANG=en_US.UTF-8 MOTD_NOTICE_LANG=eng -- show -l cn
expect "show（-l cn 压过 MOTD_NOTICE_LANG）：中文横幅" 0 out "+（" "-everything else is fine" "-next run" "~err"

# ---- 待办解析回归（最后一个字段永远归描述）--------------------------
# 旧实现只看首字符识别优先级：描述只要以 h/m/l 开头就被当成优先级吃掉；剩下的字段
# 全是优先级时描述缓冲区从未分配，desc.data[end] = '\0' 直接写空指针（SIGSEGV，退出码 139）。
# 现在的规则：优先级字段从第二列起连续识别，但最后一个字段永远留给描述 —— add 写进去的
# 内容一定能原样读回来，list / show 不会出现空描述，也不会把 add 写的行报成损坏。
# 用 MOTD_NOTICE_TODO_DIR 指到临时目录，保持不写系统文件。
RTODO="$TMP/todo-regress"
RADD="$TMP/todo-add"
mkdir -p "$RTODO" "$RADD"
{
    printf '%s\n' '2026-12-25 | M | header for bin4xin.github.io: only home and doc work in mobile display'
    printf '%s\n' '2026-12-20 | M | H'
    printf '%s\n' '2026-12-21 | H | M | 多优先级字段（第一个生效）'
    printf '%s\n' '2026-12-22 | L | 含 \| 与 ` 与 <b> 的描述'
} > "$RTODO/todo.list"

# runenv 的 VAR=VAL 不支持带空格的值，这里要传路径，自己包一层；
# 固定中文环境，断言不依赖跑测试机器的 locale / MOTD_NOTICE_LANG。
RENV="LC_ALL= LC_MESSAGES= LANG=zh_CN.UTF-8 MOTD_NOTICE_LANG="

runtodo() {
    # shellcheck disable=SC2086
    env $RENV MOTD_NOTICE_TODO_DIR="$RTODO" "$BIN" "$@" >"$TMP/out" 2>"$TMP/err"
    rc=$?
}

runadd() {
    # shellcheck disable=SC2086
    env $RENV MOTD_NOTICE_TODO_DIR="$RADD" "$BIN" "$@" >"$TMP/out" 2>"$TMP/err"
    rc=$?
}

runtodo list
expect "list：描述首字段以 h 开头不被当成优先级（崩溃回归）" 0 out \
    "+header for bin4xin.github.io: only home and doc work in mobile display" \
    "+2026-12-20 H" "+多优先级字段（第一个生效）" "+含 | 与" \
    "-格式损坏" "-malformed" "~err"

runtodo show
expect "show：同一份清单不崩（崩溃回归）" 0 out "~err"

runadd add 2026-12-20 M H
expect "add：描述恰好是 H 也照常写入（不报错）" 0 out "+已添加待办" "+todo added" "~err"

runadd add 2026-12-21 L "H | x"
expect "add：描述含竖线照常写入（不报错）" 0 out "+已添加待办" "+todo added" "~err"

runadd list
expect "list：add 写进去的描述原样读回（不丢字段、不报损坏）" 0 out \
    "+2026-12-20 H" "+H | x" "-格式损坏" "-malformed" "~err"

if [ "$(id -u)" -ne 0 ]; then
    run render
    expect "render（非 root）" 0 out "~err"
else
    skipc "render" "root 下会更新 last-seen，跳过"
fi

summary
