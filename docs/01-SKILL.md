# 01 · SKILL —— motd-notice 代理技能卡

写给 AI 代理与协作者：在这个仓库里怎么改、怎么验、哪些线不能踩。
面向使用者的功能说明见根目录 [README.md](../README.md)，协作规范见 [02-repo-pr-commit.md](./02-repo-pr-commit.md)。

## 什么时候读这份文档

- 要改 `src/` 下的代码（尤其是帮助文案、报错消息、参数解析）
- 要加子命令、加选项、加消息
- 要动 `files/` 下的脚本与 systemd 单元，或 `install.sh` / `uninstall.sh`
- 发提交之前做自检

## 仓库速览

| 路径 | 职责 |
|---|---|
| `src/motdctl.c` | 采集（`collect`）、渲染（`render` / `show`）、待办（`add` / `done` / `list`）、`main` 的参数分发；横幅文案的 `bt()` / `bfmt()` / `sb_printf_l()` 双语二选一 |
| `src/motdhelp.c` | 全部帮助文案（总览 + 六个子命令页面）、中英消息输出、`-l` / `--lang` 解析、`motdhelp_banner_lang()`；`MOTDHELP_STANDALONE` 下自带 `main`，可单独编译预览 |
| `src/motdhelp.h` | `lang_t` 与帮助、消息、横幅语言接口声明；两边共用的常量 `PROG_VERSION` / `STATE_DIR` / `VAR_DIR` / `TODO_DIR` / `TODO_FILE` / `TODO_MAX_SHOW` / `TODO_DESC_MAX` |
| `files/` | 安装到系统的 `00-header`、`45-notice`（会读 `banner.conf` 的 `BANNER_LANG` 并传 `-l`）、`banner.conf`、`motd-collect.service`、`motd-collect.timer`、`motd-notice.conf`；另有 macOS 用户级的 `motd-header` / `motd-login`（只解析 `banner.conf`，不 source） |
| `Makefile` | 编译 `build/motdctl`（同时编译 `motdctl.c` 与 `motdhelp.c`）；`make check`、`make e2e`、`make install`、`make clean` |
| `tests/lib.sh` | `smoke.sh` 与 `e2e-root.sh` 共用的小工具：`run` / `runenv`（带环境变量，`-i` 清空环境）/ `expect` / 记账 / 汇总 |
| `tests/smoke.sh` | 冒烟清单的自动化版本，`make check` 调用；只读不写系统文件，root 下也安全 |
| `tests/e2e-root.sh` | 写入路径端到端自检，`sudo make e2e` 调用；备份 `todo.list` 与 `last-seen`，结束原样恢复并校验 |
| `install.sh` / `uninstall.sh` | Linux 系统级安装（备份旧脚本、注册 systemd、关闭噪声脚本）与卸载；Darwin 上自动 `exec` 到下面两个脚本 |
| `install-darwin.sh` / `uninstall-darwin.sh` | macOS 用户级安装/卸载（免 root：LaunchAgent 采集 + `~/.zprofile` 渲染，目录落家目录） |

边界约定：

- **帮助文案只改 `src/motdhelp.c`**，`motdctl.c` 只调用 `print_help*` / `motdhelp_msg` / `motdhelp_parse_lang` / `motdhelp_banner_lang`；
- 共用常量只在 `src/motdhelp.h` 定义一份，`motdctl.c` 不再重复 `#define`；
- **横幅文案只改 `src/motdctl.c`**：字面量用 `bt(cn, eng)`，带格式串用 `bfmt(buf, sz, cn_fmt, eng_fmt, ...)` 或 `sb_printf_l(sb, cn_fmt, eng_fmt, ...)`，中英两份共用同一组参数；
- **平台差异只加 `#ifdef __APPLE__` 分支**，Linux 行为保持逐字节不变；macOS 上没有对应机制的采集器一律留空，不许用假数据顶替。
- **macOS 上受 TCC 保护的目录（`~/Desktop`、`~/Documents`、`~/Downloads`）默认不碰**：LaunchAgent 一旦访问就会卡在授权弹窗上，必须由用户显式打开（`MOTD_NOTICE_GIT_PROTECTED=1` + 完全磁盘访问权限）。

## 构建与验证

```sh
make                     # 期望：零警告（-O2 -Wall -Wextra -std=c11）
make check               # 跑 tests/smoke.sh（冒烟清单，任一条不符即非 0 退出）
sudo make e2e            # 跑 tests/e2e-root.sh（写入路径，备份后原样恢复）
sh tests/smoke.sh /usr/local/bin/motdctl   # 也可以拿已安装的二进制跑同一份清单
make clean

# 单独预览帮助模块（不依赖 motdctl.c）
cc -O2 -Wall -Wextra -std=c11 -DMOTDHELP_STANDALONE -o /tmp/motdhelp src/motdhelp.c
/tmp/motdhelp -l cn add
```

改完必须过的冒烟清单（用 `build/motdctl`，不要用已安装的 `/usr/local/bin/motdctl`）。
下表已由 `tests/smoke.sh` 自动化，改了行为就同步改脚本里的断言；
真正落盘的 `add` / `done` / `list` 由 `tests/e2e-root.sh` 覆盖（`sudo make e2e`）：

| 命令 | 期望 |
|---|---|
| `--help` | 中文一整块 + 空行 + 英文一整块，stdout，exit 0 |
| `--help -l eng` / `-l eng --help` / `--lang=eng --help` | 只有英文，exit 0 |
| `-l cn help add`、`help add -l eng`、`add about -l eng` | 对应语言的 `add` 页面，exit 0 |
| `--version` | `motdctl 1.0.0`，exit 0 |
| 无参数 | 总览到 stderr，exit 2 |
| `-l` | 中英各一行提示，exit 2 |
| `-l bogus --help` | 回退双语 + 提示，exit 0 |
| `-l eng bogus` | `unknown subcommand: bogus` + 英文总览到 stderr，exit 2 |
| `add` / `done`（缺参数） | 对应子命令页面到 stderr，exit 2 |
| `add -l eng` | 英文 add 页面到 stderr，exit 2 |
| `add -l eng 2026-12-20 H x`、`done 1 -l eng`、`list -l eng` | `-l` 生效（非 root 下 `add` / `done` 止于锁或写权限） |
| `add 2026-12-20 H x -l eng` | `-l eng` 留在描述里，不报「日期格式错误：-l」 |
| `done abc`、`add 2026-13-45 H x`、`add 2026-12-20 X x` | 中英各一行报错，exit 2 |
| `list` / `render` / `show` | exit 0 |
| `list -l eng` | stdout 里不出现 `（没有待办）` / `提示：` |
| `list -l cn` | stdout 里不出现 `(no todo items)` / `note:` |
| `show`（`env -i`） | 回退中文：状态行以全角 `（` 开头，没有 `everything else is fine` / `next run` |
| `show`（`LANG=en_US`） | 英文横幅：状态行以半角 `(` 开头，没有 `（` / `其余一切正常` / `下次计划` |
| `show`（`LANG=zh_CN`、`LANG=C`） | 中文横幅 |
| `show`（`LC_ALL=zh_CN` + `LANG=en_US`） | `LC_ALL` 压过 `LANG`，中文横幅 |
| `show`（`MOTD_NOTICE_LANG=cn\|eng`） | 压过 locale；非法值忽略、继续看 locale |
| `show`（`-l eng` / `-l cn` + 相反的 `MOTD_NOTICE_LANG`） | 显式 `-l` 压过环境变量 |

横幅语言的优先级（`motdhelp_banner_lang()`）：

1. 显式 `-l cn` / `-l eng`；
2. `MOTD_NOTICE_LANG=cn|eng`（其它取值忽略，继续往下看）；
3. 本机 locale：`LC_ALL` → `LC_MESSAGES` → `LANG` 第一个非空值，`zh*` 中文、`en*` 英文；
4. 兜底中文（`C`、`POSIX`、未知语言，以及 pam_motd 的 `env -i` 登录路径）。

消息（`motdhelp_msg`）不参与这套：没给 `-l` 时仍然中英各一行。

输出层面的三条硬指标：

- 帮助里不能出现 `\t`，对齐只用 `%-Ns`；
- **帮助**的标题加粗与颜色只在 tty 且 `NO_COLOR` 为空、`TERM != dumb` 时开，管道 / 重定向下不能有 ANSI 转义；
- **横幅**（`render` / `show`）的颜色**不看 isatty**，只看 `NO_COLOR` 与 `TERM`：pam_motd 把 `update-motd.d` 脚本的 stdout 重定向进 `/run/motd.dynamic`（实测该文件里就是带转义的面板），登录路径上 stdout 不是 tty，给 `render` 加 isatty 判断会让登录横幅丢颜色；要无颜色用 `NO_COLOR=1`；
- 含中文的中间列要按显示宽度手工补空格（`%-Ns` 按字节补齐，不是按显示列）。

## 硬约束（改代码时不能破坏）

1. 只用 POSIX C + libc，无第三方依赖；`render` 路径不 fork、不联网、不扫盘。
2. 数据目录是 `/etc/motd-notice/`，**不要**放进 `/etc/motd.d/`（pam_motd 会把该目录下的文件原样 `cat` 进横幅）。
3. 颜色判定：`NO_COLOR` 非空 → 关；`TERM=dumb` → 关；`TERM` 未设置 → **开**（pam_motd 用 `env -i`，登录路径上 `TERM` 必然是空的）。
4. 待办序号是「按紧急度排序后的 1-based 序号」（逾期 → 今天 → 本周 → 稍后；同档按 H → M → L，再按描述），横幅 / `list` / `done` 必须一致。
5. 外部可控文本（待办描述、主机名、包名、单元名、证书名、仓库路径）渲染前统一剔除 ANSI 转义与控制字符，并转义 `\` `` ` `` `|` `&` `<` `>`。
6. 新增消息（stderr 报错与 stdout 回执都一样）用 `motdhelp_msg(流, PROG, cn_fmt, eng_fmt, ...)`，中英两份格式串共用同一组参数；不要退回 `fprintf(stderr, PROG ": ...")` 或裸 `printf`。
7. `-l` / `--lang` / `--lang=` 在除 `add` 描述区之外的任何位置都识别：子命令之前、help 页面里、定长子命令（`done` / `list` / `collect` / `render` / `show`）之后、`add` 的日期与优先级之前。`add` 的描述区（日期、优先级之后）一律按位置参数保留，描述里可以写 `-l`。改这条要同步根目录 README。
8. 选项表排版保持 `  %-2s %-12s %-8s  %s\n`；字面量不在源码里直接换行，每行末尾写 `\n`。
9. 横幅（`render` / `show`）与 `list` 标签只有中文 / 英文两档，语言取 `motdhelp_banner_lang()`（`-l` > `MOTD_NOTICE_LANG` > locale > 中文），`main` 解析完 `-l` 之后必须写进 `g_blang`。新增横幅文案一律用 `bt()` / `bfmt()` / `sb_printf_l()` 成对给中英两份，不允许只写中文；`list` 的标签必须和横幅「待办」区同一套。状态文件里带语言的值要同时写英文键（`fsck.reason` + `fsck.reason_en`），渲染按语言取，缺键回退中文原文。

## 踩坑清单

- **不要擅自 push**：`origin` 指向 `https://github.com/Bin4xin/motd-notice.git`，push 前先问。
- **不要覆盖 `/usr/local/bin/motdctl`**，除非明确要求；要装先 `make`，再 `sudo make install`，并备份旧版。
- 提交作者用 `git -c user.name=... -c user.email=... commit`，不要写全局或仓库级 git config。
- `motdhelp_msg` 挂了两个 GCC `format` 属性，中英两份格式串都会被校验；改格式串时 `%s` / `%d` / `%ld` / `%zu` 两边要一致。
- 路径与上限常量来自 `motdhelp.h`，在 `motdctl.c` 里不要重新 `#define`。
- 用 `build/motdctl` 做验证；`/usr/local/bin/motdctl` 可能是旧版。
- 提交前跑 `make check`；`tests/smoke.sh` 的用例必须停在参数校验阶段，不能真的写 `todo.list`、不能 `done` 掉真实条目（root 下 `render` 会更新 last-seen，脚本里按 uid 跳过）。
- 改了写入路径（`add` / `done` / `list` 落盘、锁、序号）要跑 `sudo make e2e`：它会真实写 `todo.list` 与 `last-seen`，靠备份 + `trap` 原样恢复，结束时校验逐字节一致；别把它加进 `make check`。
- 登录路径的证据在 `/run/motd.dynamic`：pam_motd 的 update 阶段把 `/etc/update-motd.d/*` 的输出写进这个文件，`45-notice` 的面板就在里面（带 ANSI 转义）。改了 `render` 或 `45-notice` 之后，用 `sudo /etc/update-motd.d/45-notice` 与 `sudo env -i /usr/local/bin/motdctl render` 对一下输出，再看 `/run/motd.dynamic` 是否被刷新。
- 本机 sshd 开着，但 `bin4xin@localhost` 只有公钥认证、没有可用密钥，**没法做真实 SSH 登录验证**；要验证登录横幅得先加一条临时公钥（不要擅自加）。
- 登录路径是 `env -i`，读不到 `LANG` / `LC_*` / `MOTD_NOTICE_LANG`，所以**登录横幅固定走兜底中文**；想在登录横幅上换语言，只能在 `/etc/motd-notice/banner.conf` 里写 `BANNER_LANG=cn|eng`（`45-notice` 会把它当 `-l` 传给 `motdctl render`），在登录路径上设环境变量没用。
- `sudo` 会保留 `LANG`（本机实测），所以 `sudo motdctl render` 和登录路径的语言可能不同；验证登录路径要写成 `sudo env -i /usr/local/bin/motdctl render`。
- 断言横幅语言的测试用例必须用 `runenv` 显式给环境（`LC_ALL=` / `LANG=` / `MOTD_NOTICE_LANG=`），否则结果取决于跑测试那台机器的 locale。

## 未决事项（动手前先问）

- 横幅里的采集数据（systemd 单元名、软件包名、备份失败原因、仓库路径）保持系统原文，不做翻译；真要翻译得先定范围。
- 行为变了要同步根目录 [README.md](../README.md) 的「帮助」一节。
