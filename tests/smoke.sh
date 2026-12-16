#!/bin/sh
# tests/smoke.sh —— 冒烟清单（docs/01-SKILL.md「构建与验证」的自动化版本）
#
# 用法:
#   sh tests/smoke.sh [motdctl 路径]      默认 build/motdctl
#   make check                            等价于跑这个脚本
#
# 全部用例都不写系统文件:
#   - add 只跑到「日期 / 优先级非法」或「缺参数」为止，不会写 todo.list;
#   - done 只用非法序号，不读也不删;
#   - render 只在非 root 下跑（root 下它会更新 last-seen）。
# 任何一条不符合期望，退出码非 0。

BIN="${1:-build/motdctl}"
if [ ! -x "$BIN" ]; then
    echo "找不到可执行文件: $BIN（先 make）" >&2
    exit 2
fi

TMP="$(mktemp -d 2>/dev/null)" || {
    TMP="${TMPDIR:-/tmp}/motdctl-smoke.$$"
    mkdir -p "$TMP"
}
trap 'rm -rf "$TMP"' EXIT
trap 'exit 130' INT TERM

pass=0
fail=0
skip=0

# 跑一条命令，结果留在 $rc / $TMP/out / $TMP/err
run() {
    "$BIN" "$@" >"$TMP/out" 2>"$TMP/err"
    rc=$?
}

ok() {
    pass=$((pass + 1))
    printf 'ok    %s\n' "$1"
}

bad() {
    fail=$((fail + 1))
    printf 'FAIL  %s\n        %s\n' "$1" "$2"
}

skipc() {
    skip=$((skip + 1))
    printf 'skip  %s（%s）\n' "$1" "$2"
}

# expect <说明> <期望退出码> <out|err> <断言...>
#   +文本  该流里必须出现
#   -文本  该流里不得出现
#   ~out   stdout 必须为空
#   ~err   stderr 必须为空
expect() {
    desc="$1"
    want="$2"
    stream="$3"
    shift 3

    if [ "$rc" -ne "$want" ]; then
        bad "$desc" "退出码 $rc，期望 $want"
        return
    fi

    for t in "$@"; do
        case "$t" in
            +*)
                if ! grep -qF -- "${t#+}" "$TMP/$stream"; then
                    bad "$desc" "$stream 里缺少: ${t#+}"
                    return
                fi
                ;;
            -*)
                if grep -qF -- "${t#-}" "$TMP/$stream"; then
                    bad "$desc" "$stream 里不该出现: ${t#-}"
                    return
                fi
                ;;
            ~out)
                if [ -s "$TMP/out" ]; then
                    bad "$desc" "stdout 应为空，实际首行: $(head -n 1 "$TMP/out")"
                    return
                fi
                ;;
            ~err)
                if [ -s "$TMP/err" ]; then
                    bad "$desc" "stderr 应为空，实际首行: $(head -n 1 "$TMP/err")"
                    return
                fi
                ;;
        esac
    done
    ok "$desc"
}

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
expect "list -l eng" 0 out "~err"

run show
expect "show" 0 out "~err"

if [ "$(id -u)" -ne 0 ]; then
    run render
    expect "render（非 root）" 0 out "~err"
else
    skipc "render" "root 下会更新 last-seen，跳过"
fi

# ---- 汇总 ------------------------------------------------------------

printf '\n通过 %d，失败 %d，跳过 %d\n' "$pass" "$fail" "$skip"
[ "$fail" -eq 0 ]
