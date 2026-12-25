# motd-notice —— 分级 SSH 登录横幅（MOTD）系统

把 Ubuntu 上十几个零散 `update-motd.d` 脚本的输出，折叠成一个统一的
「需要处理 / 有变化 / 待办」通知面板。

* **采集慢、渲染快**：`collect` 每 15 分钟在后台跑一次（可以很慢），
  `render` 只读 `/run/motd-state/` 里的键值文件，冷启动到输出 < 50 ms。
* **登录路径零重活**：`render` 不 fork 任何子进程、不做网络访问、不扫描磁盘。
* **只依赖 POSIX C + libc**：SHA-256、终端注入防护、UTF-8 宽度对齐全部自带实现。

## 目录结构

```
.
├── Makefile                 编译 build/motdctl（motdctl.c + motdhelp.c）；make check / sudo make e2e
├── install.sh               Linux 系统级安装（备份原脚本、注册 systemd、关闭噪声脚本）；macOS 上自动转 install-darwin.sh
├── uninstall.sh             Linux 系统级卸载；macOS 上自动转 uninstall-darwin.sh
├── install-darwin.sh        macOS 用户级安装（免 root：LaunchAgent 采集 + ~/.zprofile 渲染）
├── uninstall-darwin.sh      macOS 用户级卸载（--purge 连同数据目录一起删）
├── src/
│   ├── motdctl.c            采集、渲染、待办等全部逻辑
│   ├── motdhelp.c           帮助文案与中英消息输出（-l / --lang）
│   └── motdhelp.h           帮助模块接口 + 两边共用的路径与上限常量
├── tests/
│   ├── lib.sh               两个测试脚本共用的小工具（run / runenv / expect / 汇总）
│   ├── smoke.sh             冒烟清单（make check；只读，不写系统文件）
│   └── e2e-root.sh          写入路径端到端自检（sudo make e2e；备份后原样恢复）
├── docs/
│   ├── README.md            文档导航
│   ├── 01-SKILL.md          代理技能卡：模块边界、验证命令、硬约束、踩坑
│   └── 02-repo-pr-commit.md 提交与 PR 规范
└── files/
    ├── 00-header            SENTINEL 欢迎横幅（替换 Ubuntu 默认 ASCII 艺术）
    ├── banner.conf          横幅文案配置（安装为 /etc/motd-notice/banner.conf）
    ├── 45-notice            横幅入口：exec motdctl render（可按 BANNER_LANG 传 -l）
    ├── motd-collect.service systemd 单元（root 运行 collect）
    ├── motd-collect.timer   每 15 分钟触发一次
    └── motd-notice.conf     tmpfiles.d：开机重建 /run/motd-state
```

## 安装

```sh
make && sudo ./install.sh
```

安装内容与权限：

| 路径 | 权限 | 属主 |
|---|---|---|
| `/usr/local/bin/motdctl` | 0755 | root:root |
| `/etc/update-motd.d/45-notice` | 0755 | root:root |
| `/etc/update-motd.d/00-header` | 0755 | root:root |
| `/etc/systemd/system/motd-collect.service` | 0644 | root:root |
| `/etc/systemd/system/motd-collect.timer` | 0644 | root:root |
| `/etc/tmpfiles.d/motd-notice.conf` | 0644 | root:root |
| `/etc/motd-notice/todo.list` | 0644 | root:root |
| `/etc/motd-notice/banner.conf` | 0644 | root:root |
| `/etc/motd-notice/` | 0755 | root:root |
| `/var/lib/motd-notice/` | 0755 | root:root |
| `/run/motd-state/` | 0755 | root:root（tmpfs） |

安装脚本会：

1. 把 `00-header`、`10-help-text`、`50-motd-news`、`50-landscape-sysinfo`、
   `91-contract-ua-esm-status`、`90-updates-available`、`92-unattended-upgrades`、
   `97-overlayroot`、`98-fsck-at-reboot`、`98-reboot-required`
   备份到 `/root/motd-backup-<日期时间>/`；
2. 去掉上述脚本的执行位，只保留 `85-fwupd`、`91-release-upgrade`、`95-hwe-eol`
   （这三个是真正有价值、且与面板不重复的）；
3. 注册并启用 `motd-collect.timer`；
4. 立即执行一次 `motdctl collect`。

> `90-updates-available` 会打印大段 ESM 文案，与面板里的「待安装更新」重复，
> 所以默认关闭；需要保留旧脚本时传 `--keep-legacy`。

## 卸载

```sh
sudo ./uninstall.sh            # 保留待办与历史数据
sudo ./uninstall.sh --purge    # 一并删除 /etc/motd-notice 与 /var/lib/motd-notice
```

## macOS（用户级，免 root）

macOS 没有 `/etc/update-motd.d`、没有 systemd，PAM 里也没有 `pam_exec` / `pam_motd`
（真机 10.15.7：`/usr/lib/pam` 下两者都不存在），**登录那一刻没有任何钩子能跑
`motdctl render`**。所以 macOS 换成等价的用户级机制，全程不需要 sudo：

| 角色 | Linux | macOS |
|---|---|---|
| 慢采集 | `motd-collect.timer`（systemd，root） | LaunchAgent `com.sentinel.motd-notice`（`RunAtLoad` + `StartInterval`） |
| 欢迎头部 | `/etc/update-motd.d/00-header` | `~/.local/bin/motd-header` |
| 登录入口 | `/etc/update-motd.d/45-notice` → `motdctl render` | `~/.local/bin/motd-login`（header + render，仅当 stdout 是 tty） |
| 二进制 | `/usr/local/bin/motdctl` | `~/.local/bin/motdctl` |
| 状态 | `/run/motd-state` + `/var/lib/motd-notice` | `~/.local/state/motd-notice/{state,var}` |
| 待办 | `/etc/motd-notice/todo.list` | `~/.config/motd-notice/todo.list` |
| 横幅文案 | `/etc/motd-notice/banner.conf` | `~/.config/motd-notice/banner.conf` |

```sh
make                      # 编译（需要 Xcode CLT 的 cc / make）
./install-darwin.sh       # 免 root；./install.sh 在 Darwin 上会自动转到它
./uninstall-darwin.sh     # 卸载；--purge 连同数据目录一起删
```

安装顺序：装 `motdctl` / `motd-header` / `motd-login` → 建目录并落默认 `banner.conf`
（**已存在则保留，不覆盖用户改过的**）→ 写 LaunchAgent → **先跑一次 `collect`**（放在
`launchctl bootstrap` 之前，避免和 `RunAtLoad` 抢采集锁）→ 加载 LaunchAgent →
备份 `~/.zprofile` 后写钩子（已有旧钩子会被整段替换，重复安装即升级）：

```sh
# >>> motd-notice (sentinel) >>>
export MOTD_NOTICE_STATE_DIR="…/.local/state/motd-notice/state"
export MOTD_NOTICE_VAR_DIR="…/.local/state/motd-notice/var"
export MOTD_NOTICE_TODO_DIR="…/.config/motd-notice"
if [ -t 1 ] && [ -x "$HOME/.local/bin/motd-login" ]; then
    "$HOME/.local/bin/motd-login" 2>/dev/null
fi
# <<< motd-notice (sentinel) <<<
```

`motd-login` 依次输出欢迎头部与通知面板，两段都读同一个 `banner.conf`：
`BANNER_*` 决定头部文案，`BANNER_LANG="cn"|"eng"` 固定面板语言（与 Linux 的
`45-notice` 同规则）。两个脚本**只解析赋值、不 source**，配置写坏也不会让横幅挂掉。

参数：`--no-hook`（不改 `~/.zprofile`）、`--interval <秒>`（默认 900，最小 60）、
`--scan-protected`（让 git 采集器也扫 `~/Desktop`/`~/Documents`/`~/Downloads`，
**必须先**给 `~/.local/bin/motdctl` 授予「完全磁盘访问权限」，否则 collect 会卡住）。

### macOS 上的采集器覆盖范围

| 采集器 | macOS 实现 |
|---|---|
| `00-meta` | `sysctl kern.boottime` + `gethostname`（没有 `/proc`） |
| `21-disk` | 与 Linux 相同（`statvfs`） |
| `40-updates` | `softwareupdate -l`，按 `* Label:` 计数，行内含 `security` 记为安全更新；`brew outdated` 默认不采（真机实测 80s+ 且带 JSON API 噪声），需要时设 `MOTD_NOTICE_BREW=1` |
| `42-lastlog` | 解析 `last` 文本输出（macOS 的 `utmpx` 里 `ut_host` 全空、也没有 `/var/log/wtmp`），只认带来源地址的行 |
| `50-git` | `/Users/*/<repo>`，另外对 `~/Projects`、`~/Developer`、`~/src`、`~/Code` 各多看一层；`~/Desktop`、`~/Documents`、`~/Downloads` 受 TCC 保护**默认跳过**，设 `MOTD_NOTICE_GIT_PROTECTED=1` 才扫 |
| `10-reboot` `11-fsck` `20-backup` `30-failed-units` `31-cert-expiry` `41-ssh-fail` `51-cron` | macOS 没有对应机制，恒为空 —— **不会谎报**（`systemctl` 查不到时 `backup.present=0`） |

### 目录可以用环境变量覆盖

三个目录都能覆盖（Linux 上同样有效），用户级安装与免 root 自测都靠它：

```sh
MOTD_NOTICE_STATE_DIR=/tmp/s MOTD_NOTICE_VAR_DIR=/tmp/v MOTD_NOTICE_TODO_DIR=/tmp/t \
  ./build/motdctl collect
```

### macOS 已知限制

* **非登录 shell 不读 `~/.zprofile`**（例如 `ssh host motdctl list`）：要么自己 export
  上面三个变量，要么用 `zsh -l -c '…'`；
* 头部 `* System:` 一行在 macOS 用 `sw_vers`（形如 `macOS 10.15.7`），Linux 仍读 `/etc/os-release`；
* 每次采集要跑一次 `softwareupdate -l`（真机 15–30 秒），所以慢采集放在 LaunchAgent 里，
  登录路径只跑 `render`；
* 采集锁最多等 10 秒：另一个 `collect` 正在跑时本次直接跳过（exit 0），不会互相挂死。
* **`~/Desktop`、`~/Documents`、`~/Downloads` 默认不扫**：这三个目录受 macOS TCC 保护，
  LaunchAgent（launchd 拉起、没有 GUI 会话）一旦碰它们，macOS 会弹授权框并把 `collect`
  **卡在 `open()` 里不返回** —— 真机实测卡了十几分钟，tccd 日志：
  `kTCCServiceSystemPolicyAllFiles does not allow prompting; returning denied`。
  要扫就先给 `~/.local/bin/motdctl` 授予「完全磁盘访问权限」，再设
  `MOTD_NOTICE_GIT_PROTECTED=1`（或安装时加 `--scan-protected`）；
* **采集看门狗**：整次 `collect` 超过 `MOTD_NOTICE_COLLECT_TIMEOUT`（默认 300 秒）会自行
  中止并 `exit 0`，下个间隔自动重试 —— 任何卡死（TCC 授权弹窗、失效的网络挂载、FIFO）
  都不会让 LaunchAgent 永远挂着（真机实测：TCC 卡死的 collect 在超时后正常退出）。

## 命令

```sh
motdctl collect                     # 采集状态 -> /run/motd-state/
motdctl render                      # 渲染横幅（登录时执行的就是它）
motdctl show                        # 强制展开全部区块（折叠了想看内容时用）
motdctl add 2026-12-20 H "描述"      # 追加待办
motdctl list                        # 列出待办（done 的序号来源）
motdctl done 3                      # 完成第 3 条（序号与 list / 横幅顺序一致）
```

`list` 与 `done` 的序号规则：**按紧急度排序后的 1-based 序号**
（逾期 → 今天 → 本周 → 稍后；同档位按优先级 H → M → L，再按描述），
与横幅「待办」区的显示顺序完全一致。`done` 会按这个序号删掉对应的那一行，
不受待办在文件里的写入顺序影响。

## 帮助

帮助文案全部在 `src/motdhelp.c` 里，由 `print_help(prog, lang)` 输出，`motdctl.c` 只负责调用。

默认**中英双语**：先打印一整块中文，再打印一整块英文，走 stdout，退出码 0。
加 `-l cn` 或 `-l eng`（等价写法 `--lang cn`、`--lang=eng`）只输出对应的那一整块；
其他取值回退中英双语，并在 stderr 提示一行。

```sh
motdctl help                  # 总览（默认中英双语）
motdctl --help                # 同上
motdctl -h                    # 同上
motdctl about                 # 同上

motdctl help add              # 某个子命令的详细说明
motdctl add about             # 同上
motdctl add --help            # 同上
motdctl add -h                # 同上
motdctl add help              # 同上

motdctl --help -l eng         # 只要英文总览
motdctl -l cn help add        # 只要中文的 add 页面
```

`-l` 的位置：除 `add` 的描述之外，任何位置都认。

| 写法 | 是否生效 |
|---|---|
| `motdctl -l eng done 1` | 生效（子命令之前） |
| `motdctl --help -l eng`、`motdctl help add -l eng` | 生效（help 页面里） |
| `motdctl done 1 -l eng`、`motdctl list -l eng` | 生效（定长子命令之后） |
| `motdctl add -l eng 2026-12-20 H 描述` | 生效（日期、优先级之前） |
| `motdctl add 2026-12-20 H 描述 -l eng` | **不生效**：`-l eng` 是描述的一部分，会原样落盘 |

`-l` 同时决定**其他消息**的语言：参数缺失、日期 / 优先级非法、描述为空、加锁与读写失败、
未知子命令等 stderr 消息（`src/motdctl.c` 里 30 处、`src/motdhelp.c` 里 4 处），以及
`add` / `done` / `list` 的 stdout 回执
（`已添加待办` / `已完成待办` / `（没有待办）` / 损坏行提示）都是中英各一份格式串，
按当前语言输出（默认双语时中英各一行）。

### 横幅与 `list` 标签的语言

横幅（`render` / `show`）与 `list` 的标签**没有「双语」这一档**，只出中文或英文，
按下面的优先级取第一个能定下来的：

| 优先级 | 来源 | 说明 |
|---|---|---|
| 1 | `-l cn` / `-l eng` | 显式指定，最高 |
| 2 | `MOTD_NOTICE_LANG=cn\|eng` | 其它取值一律忽略，继续往下看 |
| 3 | 本机 locale | `LC_ALL` → `LC_MESSAGES` → `LANG` 取第一个非空值；`zh*` 中文、`en*` 英文 |
| 4 | 兜底 | 中文（`C`、`POSIX`、未知语言，以及 pam_motd 的 `env -i` 登录路径） |

* 区块标题、条目文案、状态行、相对时间（`2 小时前` / `2 h ago`）全部跟着走；
* `list` 的标签与横幅「待办」区永远同一套：`[逾期] / [今天] / [本周] / [稍后]`
  或 `[overdue] / [today] / [this week] / [later]`；
* 消息（`motdhelp_msg`）不受影响：没给 `-l` 时仍然是中英各一行。

登录路径由 pam_motd 用 `env -i` 调起，读不到 locale，所以**登录横幅默认仍是中文**。
要在登录横幅上固定语言，在 `/etc/motd-notice/banner.conf` 里写一行：

```sh
BANNER_LANG="eng"    # 或 "cn"；其它取值忽略
```

`45-notice` 读到之后会把它当作 `-l` 传给 `motdctl render`。

`add` / `done` / `list` / `collect` / `render` / `show` 六个子命令都有独立页面：

| 页面 | 内容 |
|---|---|
| `motdctl help add` | 三个参数逐个讲：日期格式与标签规则、**H/M/L 各自的含义与作用**、描述的拼接/转义/截断规则、示例、落盘格式 |
| `motdctl help done` | 序号来源与排序规则、删除行为（锁、只删一行、原子替换）、示例 |
| `motdctl help list` | 输出格式逐列解释、标签含义、损坏行处理、手工编辑的转义规则 |
| `motdctl help collect` | 12 个采集器各自写什么文件、什么时候需要手动跑 |
| `motdctl help render` | 四种形态、三个区块、颜色判定规则（含 pam_motd 的 `env -i` 坑） |
| `motdctl help show` | 与 `render` 的逐项对比、什么时候该用它 |

参数缺失时（`motdctl add` / `motdctl done` 不带参数）会把该子命令的详细说明
打到 **stderr**，退出码 2 —— 既告诉你错在哪，也告诉你怎么用。

```sh
$ motdctl add about -l eng
motdctl add -- Append a todo item

Usage:
  motdctl add <date YYYY-MM-DD> <priority H|M|L> <description...>

Argument 2/3: priority
  H   High      Urgent, cannot be postponed
  M   Medium    Should be done this week
  L   Low       Do it when you have time
  Only H, M, L are accepted (either case); anything else is rejected
  What it does: only breaks ties between items with the SAME deadline
  ...
```

帮助模块也能单独编译预览（自带的 `main` 只在 `MOTDHELP_STANDALONE` 下启用）：

```sh
cc -O2 -Wall -Wextra -std=c11 -DMOTDHELP_STANDALONE -o motdhelp src/motdhelp.c
./motdhelp -l cn add
```

## 自检

```sh
make check      # 冒烟清单 46 条：不写任何系统文件（add 往返用例只写临时目录），root 下也安全
sudo make e2e   # 写入路径端到端 37 条：collect / add / list / done / 损坏行 / 横幅语言 / render / 定时器
```

`make check` 的用例全部停在参数校验阶段（非法日期、非法优先级、描述为空、缺参数）或只读子命令
（`list` / `show`），不会碰系统的 `todo.list`（待办解析回归与 add 往返用例把
`MOTD_NOTICE_TODO_DIR` 指到临时目录）；两个脚本都可以指到别的二进制上跑：
`sh tests/smoke.sh /usr/local/bin/motdctl`。

横幅语言相关的用例用 `runenv` 显式给环境（`LC_ALL=` / `LANG=` / `MOTD_NOTICE_LANG=`），
不依赖跑测试时机器上碰巧是什么 locale。

`sudo make e2e` 会真实读写 `/etc/motd-notice/todo.list` 与 `/var/lib/motd-notice/last-seen`：
先整份备份（含权限与属主），结束（成功、失败、中断）时原样恢复，
并校验恢复结果与备份逐字节一致；不动 `banner.conf`、`disk.log`、`seen-ips` 与 systemd 单元。

## 状态目录

`/run/motd-state/`（tmpfs）下的文件形如 `NN-名称`，内容为 `key=value`：

| 文件 | 内容 |
|---|---|
| `00-meta` | 采集时间、主机名、启动时间、运行时长 |
| `10-reboot` | 是否需要重启、待重启软件包、已运行天数 |
| `11-fsck` | 是否需要 fsck、原因 |
| `20-backup` | 备份状态（ok/failed/stale/missing）、上次时间、失败原因 |
| `21-disk` | 根分区使用率、30 天增量、预计写满周数 |
| `30-failed-units` | 失败单元数量与清单 |
| `31-cert-expiry` | 14 天内到期的证书 |
| `40-updates` | 待安装更新数、安全更新数 |
| `41-ssh-fail` | 24 小时内 SSH 失败次数、fail2ban 封禁数 |
| `42-lastlog` | 上次登录时间、用户、来源 IP、是否为新来源 |
| `50-git` | 未推送提交数与仓库明细 |
| `51-cron` | 最近一个 systemd timer 及倒计时 |

每个采集器都是独立文件、原子写入（临时文件 + `rename`），
采集失败只影响自己那一项，不会让整次采集失败。

三个目录都可以用环境变量覆盖：`MOTD_NOTICE_STATE_DIR` / `MOTD_NOTICE_VAR_DIR` /
`MOTD_NOTICE_TODO_DIR`（用户级安装、免 root 自测；未设置时用平台默认值）。

## 折叠机制

`/var/lib/motd-notice/last-seen` 保存上一次渲染时各区块内容的 SHA-256：

```
critical=<sha256>
changes=<sha256>
todo=<sha256>
rendered=<sha256>      # 上次整条输出的 SHA-256
updated=<epoch>
```

渲染时逐区块比对：

* 有变化的区块 → 完整展开；
* 没有变化的区块 → 折叠成一行 `▸ 需要处理 (2) · 与上次相同`；
* 所有区块都没有变化 → 整条横幅折叠成一行，末尾带一句暗色提示 `motdctl show`。

只有区块哈希变化时才写 `last-seen`，因此每次登录不会产生额外磁盘写入。

### 折叠了还想看？用 `motdctl show`

折叠只省了显示，没丢信息 —— 但状态行只报数量，不报是哪一项：

```
（自上次查看后无变化 · 需处理 1 项 · 待办 0 项 · 下次计划 … · 上次登录 … · 192.168.142.x · motdctl show）
```

```sh
motdctl show        # 强制展开所有区块
```

`show` 与 `render` 的区别：

| | `render` | `show` |
|---|---|---|
| 谁用 | 登录时（`45-notice`） | 你手动 |
| 折叠 | 尊重 `last-seen`，没变的折叠 | 一律展开 |
| 写 `last-seen` | 是（root 且有变化时） | **从不** |
| 权限 | 普通用户可读，root 才写 `last-seen` | 普通用户即可 |

因为 `show` 不碰 `last-seen`，看多少次都不会影响下次登录看到的折叠状态。

## 排版

登录时看到的内容分两段：**欢迎横幅**（`00-header`）+ **通知面板**（`45-notice`）。

### 欢迎横幅

```
  --------- SENTINEL.T #1.0.1@stable ------------------------
     :D Welcome to Penetration Testing Platform
  -----------------------------------------------------------
  * Running on Host: sentinel
  * Date: 2026-12-10 23:29:10
  * For: Authorized security professionals only
  * Contact: 57884471+Bin4xin@users.noreply.github.com
  * System: Ubuntu 26.04.1 LTS

  WARNING: Unauthorized access or misuse is strictly prohibited and will be prosecuted.
  ----------------------------------------------------------------
```

文案、版本号、联系方式都放在 `/etc/motd-notice/banner.conf`，改完重新登录即生效：

```sh
BANNER_VERSION="1.0.1"      # 版本号
BANNER_TYPE="@stable"       # 发布通道
BANNER_TITLE="..."          # 主标题
BANNER_FOR="..."            # 信息行
BANNER_CONTACT="..."        # 联系方式
BANNER_WARNING="..."        # 底部警告
BANNER_LANG="cn"            # 通知面板语言：cn 或 eng（不写则登录横幅固定中文）
```

注释掉某一行即表示使用默认值。横幅同样遵守 `NO_COLOR` / `TERM=dumb`。

### 通知面板

横幅只有三种形态，取决于「有没有变化」：

```
────────────────────────────────────────────────────────────
▸ 需要处理 (6)
  1. 内核已更新待重启 · 已运行 47 天                            → sudo reboot
  2. 待重启软件包 linux-image-generic · 相关服务仍运行旧版本   → sudo apt-get upgrade

▸ 有变化 (5)
  · 待安装更新 12 个（其中安全更新 3 个）· 存在已知漏洞
  · 未推送提交 5 个 · /home/u/project (+3)

▸ 待办 (2)
  [逾期] 12-01 整理备份配置
  [稍后] 12-15 提交实验报告

（下次计划 logrotate.timer 2 小时 14 分后 · 上次登录 1 天前 · 203.0.113.x）
```

* 区块之间空一行，条目统一缩进 2 格；
* 「需要处理」用右对齐序号，「有变化」用暗色 `·`，「待办」用彩色标签；
* 命令列按 CJK 宽度对齐（汉字算 2 列），箭头用暗色，命令用默认色；
* 全部无变化时整条折叠为一行：

  ```
  （自上次查看后无变化 · 需处理 2 项 · 待办 1 项 · 下次计划 sysstat-collect.timer 5 分后 · 上次登录 45 分钟前 · 192.168.142.x）
  ```

* 什么都没有时只有一行：

  ```
  （其余一切正常 · 下次计划 sysstat-collect.timer 5 分后 · 上次登录 45 分钟前 · 192.168.142.x）
  ```

## 待办文件格式

`/etc/motd-notice/todo.list` 每行一条，字段用 `|` 分隔：

```
2026-12-20 | H | 整理备份配置
2026-12-25 | M | 含 \| 与 ` 与 <b> 的描述
```

* 第一列日期 `MM-DD` 或 `YYYY-MM-DD`，第二列优先级 `H`/`M`/`L`，第三列描述；
* 优先级字段从第二列起连续识别（`H`/`M`/`L`，大小写均可），只认第一个，其余被丢弃
  （`2026-12-20 | H | M | 描述` 与 `2026-12-20 | H|M|L | 描述` 都取 `H`）；
* **最后一个字段永远是描述**，不会被当成优先级吃掉：`2026-12-20 | M | H` 的描述就是 `H`，
  不会出现空描述，`motdctl add` 也不再拒绝这种描述；手工编辑时
  `2026-12-20 | M | H | more` 里的 `H` 仍会按优先级字段丢掉（与连写多个优先级是同一套
  规则），要保留就写成 `H \| more`；
* 描述里的 `|` 写成 `\|`，`\` 写成 `\\`；其余字符（含空格、尖括号、反引号）
  原样保存，文件可以直接手工编辑；
* 终端安全由渲染前的转义统一处理（显示时 `|` `<` `>` 等会被加上反斜杠）。

`motdctl add` 的参数是**原始文本**（`|` 直接写，不必转义），由程序负责转义后落盘；
手工编辑文件时才需要自己写 `\|`。两条路径的结果完全一致：

```sh
motdctl add 2026-12-25 M '含 | 与 ` 与 <b> 的描述'
# 落盘：2026-12-25 | M | 含 \| 与 ` 与 <b> 的描述
```

## pam_motd 的两个坑

这套东西挂在 `update-motd.d` 上，就绕不开 pam_motd 的两个行为，记在这里免得再踩。

### 1. 不要把文件放进 `/etc/motd.d/`

pam_motd 1.7 的默认 `motd_dir` 是：

```
/etc/motd.d:/run/motd.d:/usr/lib/motd.d
```

`/etc/pam.d/sshd` 第 34 行 `pam_motd.so noupdate`（没有 `motd=` 参数）走默认分支，
**会把这些目录下的文件原样打印到登录横幅里** —— 不是当成 motd 片段拼接，
而是直接 `cat` 出来。所以本项目的数据目录是 `/etc/motd-notice/`，不是 `/etc/motd.d/`。

（Ubuntu 默认没有 `/etc/motd.d/` 这个目录，是我们自己建出来才踩到的。）

### 2. 生成 MOTD 的环境变量被清空

pam_motd 实际执行的是：

```
env -i PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
    run-parts --lsbsysinit /etc/update-motd.d > /run/motd.dynamic.new
```

`env -i` 把环境变量全部清空，所以：

* `TERM` 一定是空的 → 颜色判定必须"没有 TERM 就按支持颜色处理"；
* `NO_COLOR` 也读不到 → 登录路径下无法关闭颜色，只能手动跑
  `NO_COLOR=1 motdctl render`；
* `LANG` / `LC_*` / `MOTD_NOTICE_LANG` 也读不到 → 横幅语言落到兜底的**中文**；
  想在登录横幅上换语言，只能走 `banner.conf` 里的 `BANNER_LANG`（由 `45-notice` 传 `-l`）。

## 安全

* 所有外部可控文本（待办描述、主机名、软件包名、单元名、证书名、仓库路径）
  在渲染前统一剔除 ANSI 转义序列与控制字符，并转义 `\ ` `` ` `` `|` `&` `<` `>`。
* `todo.list` 里描述字段中的 `|` 必须写成 `\|`，解析时按未转义分隔符切分，
  损坏行会被跳过并在横幅尾部提示损坏行数。
* `motdctl add` 对描述做控制字符过滤与 192 字节截断（按 UTF-8 字符边界，不截断半个汉字）。
* 颜色判定：`NO_COLOR` 非空 → 关；`TERM` 明确等于 `dumb` → 关；
  **`TERM` 未设置 → 开**。

  > 最后一条是必须的：pam_motd 生成 MOTD 时执行的是
  > `env -i PATH=... run-parts --lsbsysinit /etc/update-motd.d`，
  > 环境变量被全部清空，这条路径上 `TERM` 必然是空的。
  > 如果把"没有 TERM"当成"不支持颜色"，登录横幅就永远是无色的。
  > 代价是：登录路径下 `NO_COLOR` 也读不到（同样被 `env -i` 清掉），
  > 需要纯文本时请手动跑 `NO_COLOR=1 motdctl render`。
