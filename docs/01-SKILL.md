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
| `src/motdctl.c` | 采集（`collect`）、渲染（`render` / `show`）、待办（`add` / `done` / `list`）、`main` 的参数分发 |
| `src/motdhelp.c` | 全部帮助文案（总览 + 六个子命令页面）、中英消息输出、`-l` / `--lang` 解析；`MOTDHELP_STANDALONE` 下自带 `main`，可单独编译预览 |
| `src/motdhelp.h` | `lang_t` 与帮助、消息接口声明；两边共用的常量 `PROG_VERSION` / `STATE_DIR` / `VAR_DIR` / `TODO_DIR` / `TODO_FILE` / `TODO_MAX_SHOW` / `TODO_DESC_MAX` |
| `files/` | 安装到系统的 `00-header`、`45-notice`、`banner.conf`、`motd-collect.service`、`motd-collect.timer`、`motd-notice.conf` |
| `Makefile` | 编译 `build/motdctl`（同时编译 `motdctl.c` 与 `motdhelp.c`）；`make check`、`make install`、`make clean` |
| `tests/smoke.sh` | 冒烟清单的自动化版本，`make check` 调用；只读不写系统文件，root 下也安全 |
| `install.sh` / `uninstall.sh` | 安装（备份旧脚本、注册 systemd、关闭噪声脚本）与卸载 |

边界约定：

- **帮助文案只改 `src/motdhelp.c`**，`motdctl.c` 只调用 `print_help*` / `motdhelp_msg` / `motdhelp_parse_lang`；
- 共用常量只在 `src/motdhelp.h` 定义一份，`motdctl.c` 不再重复 `#define`。

## 构建与验证

```sh
make                     # 期望：零警告（-O2 -Wall -Wextra -std=c11）
make check               # 跑 tests/smoke.sh（冒烟清单，任一条不符即非 0 退出）
sh tests/smoke.sh /usr/local/bin/motdctl   # 也可以拿已安装的二进制跑同一份清单
make clean

# 单独预览帮助模块（不依赖 motdctl.c）
cc -O2 -Wall -Wextra -std=c11 -DMOTDHELP_STANDALONE -o /tmp/motdhelp src/motdhelp.c
/tmp/motdhelp -l cn add
```

改完必须过的冒烟清单（用 `build/motdctl`，不要用已安装的 `/usr/local/bin/motdctl`）。
下表已由 `tests/smoke.sh` 自动化，改了行为就同步改脚本里的断言：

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

输出层面的三条硬指标：

- 帮助里不能出现 `\t`，对齐只用 `%-Ns`；
- 管道 / 重定向下不能有 ANSI 转义（标题加粗只在 tty 且 `NO_COLOR` 为空、`TERM != dumb` 时开）；
- 含中文的中间列要按显示宽度手工补空格（`%-Ns` 按字节补齐，不是按显示列）。

## 硬约束（改代码时不能破坏）

1. 只用 POSIX C + libc，无第三方依赖；`render` 路径不 fork、不联网、不扫盘。
2. 数据目录是 `/etc/motd-notice/`，**不要**放进 `/etc/motd.d/`（pam_motd 会把该目录下的文件原样 `cat` 进横幅）。
3. 颜色判定：`NO_COLOR` 非空 → 关；`TERM=dumb` → 关；`TERM` 未设置 → **开**（pam_motd 用 `env -i`，登录路径上 `TERM` 必然是空的）。
4. 待办序号是「按紧急度排序后的 1-based 序号」（逾期 → 今天 → 本周 → 稍后；同档按 H → M → L，再按描述），横幅 / `list` / `done` 必须一致。
5. 外部可控文本（待办描述、主机名、包名、单元名、证书名、仓库路径）渲染前统一剔除 ANSI 转义与控制字符，并转义 `\` `` ` `` `|` `&` `<` `>`。
6. 新增 stderr 消息用 `motdhelp_msg(stderr, PROG, cn_fmt, eng_fmt, ...)`，中英两份格式串共用同一组参数；不要退回 `fprintf(stderr, PROG ": ...")`。
7. `-l` / `--lang` / `--lang=` 在除 `add` 描述区之外的任何位置都识别：子命令之前、help 页面里、定长子命令（`done` / `list` / `collect` / `render` / `show`）之后、`add` 的日期与优先级之前。`add` 的描述区（日期、优先级之后）一律按位置参数保留，描述里可以写 `-l`。改这条要同步根目录 README。
8. 选项表排版保持 `  %-2s %-12s %-8s  %s\n`；字面量不在源码里直接换行，每行末尾写 `\n`。

## 踩坑清单

- **不要擅自 push**：`origin` 指向 `https://github.com/Bin4xin/motd-notice.git`，push 前先问。
- **不要覆盖 `/usr/local/bin/motdctl`**，除非明确要求；要装先 `make`，再 `sudo make install`，并备份旧版。
- 提交作者用 `git -c user.name=... -c user.email=... commit`，不要写全局或仓库级 git config。
- `motdhelp_msg` 挂了两个 GCC `format` 属性，中英两份格式串都会被校验；改格式串时 `%s` / `%d` / `%ld` / `%zu` 两边要一致。
- 路径与上限常量来自 `motdhelp.h`，在 `motdctl.c` 里不要重新 `#define`。
- 用 `build/motdctl` 做验证；`/usr/local/bin/motdctl` 可能是旧版。
- 提交前跑 `make check`；`tests/smoke.sh` 的用例必须停在参数校验阶段，不能真的写 `todo.list`、不能 `done` 掉真实条目（root 下 `render` 会更新 last-seen，脚本里按 uid 跳过）。

## 未决事项（动手前先问）

- `add` / `done` / `list` 的 5 处 stdout 中文提示（`已添加待办`、`已完成待办`、`（没有待办）`、两处损坏行提示）目前不跟随 `-l`。
- 行为变了要同步根目录 [README.md](../README.md) 的「帮助」一节。
