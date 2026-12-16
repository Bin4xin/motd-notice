#!/bin/sh
# tests/lib.sh —— 冒烟与端到端脚本共用的小工具（POSIX sh）
#
# 由 tests/smoke.sh 与 tests/e2e-root.sh 用 `.` 引入，不单独执行。
# 引入前先设好 BIN（要测的 motdctl 路径）。
#
# 提供:
#   run <argv...>                          跑 $BIN，结果留在 $rc / $TMP/out / $TMP/err
#   runenv [-i] <VAR=VAL...> -- <argv...>  带环境变量跑 $BIN（-i = 先清空环境；值里别带空格）
#   ok <说明> / bad <说明> <原因> / skipc <说明> <原因>   记账
#   expect <说明> <退出码> <out|err> <断言...>
#       +文本  该流里必须出现
#       -文本  该流里不得出现
#       ~out   stdout 必须为空
#       ~err   stderr 必须为空
#   summary                                打印汇总，失败数非 0 时返回 1

TMP="$(mktemp -d 2>/dev/null)" || {
    TMP="${TMPDIR:-/tmp}/motdctl-test.$$"
    mkdir -p "$TMP"
}

pass=0
fail=0
skip=0

run() {
    "$BIN" "$@" >"$TMP/out" 2>"$TMP/err"
    rc=$?
}

# 带环境变量跑: runenv [-i] VAR=VAL [VAR=VAL...] -- <argv...>
#   -i  先清空环境（模拟 pam_motd 的 env -i 登录路径）
#   VAR=VAL 里不要有空格；清空某个变量就写成 VAR=
runenv() {
    _opts=""
    if [ "$1" = "-i" ]; then
        _opts="-i"
        shift
    fi
    _envs=""
    while [ $# -gt 0 ] && [ "$1" != "--" ]; do
        _envs="$_envs $1"
        shift
    done
    if [ $# -gt 0 ]; then
        shift
    fi
    # shellcheck disable=SC2086
    env $_opts $_envs "$BIN" "$@" >"$TMP/out" 2>"$TMP/err"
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

summary() {
    printf '\n通过 %d，失败 %d，跳过 %d\n' "$pass" "$fail" "$skip"
    [ "$fail" -eq 0 ]
}
