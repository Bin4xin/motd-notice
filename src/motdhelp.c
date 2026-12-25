/*
 * motdhelp.c —— motdctl 的帮助与消息输出
 *
 * 作为 motdctl 的一部分（默认）:
 *   由 Makefile 与 src/motdctl.c 一起编译，接口见 src/motdhelp.h
 * 单独预览帮助:
 *   cc -O2 -Wall -Wextra -std=c11 -DMOTDHELP_STANDALONE -o motdhelp src/motdhelp.c
 *   ./motdhelp [-h] [-V] [-l cn|eng] [子命令]
 *
 * 约定:
 *   - 每个选项的中英两份描述存在同一个 struct 数组里，以 { NULL, ... } 结尾;
 *   - 语言由 enum 控制，默认中文、英文各打印一整块，中文在前;
 *   - -l / --lang <LANG> 取 cn（仅中文）或 eng（仅英文），非法值回退默认;
 *     它同时决定程序其他消息的语言;
 *   - 横幅与 list 标签没有「双语」这一档，走 motdhelp_banner_lang():
 *     -l > MOTD_NOTICE_LANG > 本机 locale > 中文;
 *   - 对齐只用 %-Ns，不用 \t; 字面量不在源码里直接换行，每行末尾写 \n。
 */

#define _POSIX_C_SOURCE 200809L

#include "motdhelp.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PROG_NAME  "motdctl"

/* ------------------------------------------------------------------ */
/* 数据结构                                                            */
/* ------------------------------------------------------------------ */

/* 一个选项: 中英两份描述放在同一行 */
typedef struct {
    const char *short_opt;  /* 短选项，如 "-h" */
    const char *long_opt;   /* 长选项，如 "--help" */
    const char *arg;        /* 参数占位符，尖括号大写，如 "<LANG>"; 无参数写 "" */
    const char *desc_cn;    /* 中文描述: 动宾结构，结尾不加句号 */
    const char *desc_eng;   /* 英文描述: 祈使句，结尾不加句号 */
} opt_t;

/*
 * 选项表，以 { NULL, ... } 结尾。
 * 其他小节复用同一个结构: 名称放 long_opt，参数占位符放 arg，short_opt 留空串。
 */
static const opt_t OPTS[] = {
    { "-h", "--help",    "",       "显示本帮助",               "Show this help" },
    { "-V", "--version", "",       "显示版本号",               "Show the version" },
    { "-l", "--lang",    "<LANG>", "选择输出语言（cn 或 eng）", "Select the output language (cn or eng)" },
    { NULL, NULL, NULL, NULL, NULL }
};

/* 子命令 */
static const opt_t CMDS[] = {
    { "", "collect", "",    "采集系统状态到 " STATE_DIR,           "Collect system state into " STATE_DIR },
    { "", "render",  "",    "渲染登录横幅（只读，不 fork 子进程）", "Render the login banner (read-only, no fork)" },
    { "", "show",    "",    "强制展开全部区块，不更新折叠状态",     "Force every block open without updating the seen-state" },
    { "", "add",     "",    "追加一条待办",                        "Append a todo item" },
    { "", "done",    "<N>", "完成一条待办（序号见 list）",          "Mark a todo as done (index from list)" },
    { "", "list",    "",    "列出全部待办",                        "List all todo items" },
    { NULL, NULL, NULL, NULL, NULL }
};

/* 查看帮助的各种写法 */
static const opt_t HELP_WORDS[] = {
    { "", "help",      "", "显示总览（本文件）",             "Show the overview (this file)" },
    { "", "help add",  "", "显示某个子命令的详细说明",       "Show detailed help for one subcommand" },
    { "", "add about", "", "同上；六个子命令都支持，about / --help / -h / help 等价",
                             "Show the same page; all six subcommands accept about / --help / -h / help" },
    { NULL, NULL, NULL, NULL, NULL }
};

/* 权限 */
static const opt_t PRIVS[] = {
    { "", "render / list",        "", "普通用户即可", "Any user" },
#ifdef __APPLE__
    { "", "add / done / collect", "", "普通用户即可（用户级目录）", "Any user (per-user directories)" },
#else
    { "", "add / done / collect", "", "需要 root",    "Require root" },
#endif
    { NULL, NULL, NULL, NULL, NULL }
};

/* 退出码 */
static const opt_t EXITS[] = {
    { "", "0", "", "成功",                         "Success" },
    { "", "1", "", "运行失败",                     "Operation failed" },
    { "", "2", "", "用法错误（参数缺失或不合法）", "Usage error (missing or invalid arguments)" },
    { NULL, NULL, NULL, NULL, NULL }
};

/* 文件 */
static const opt_t FILES[] = {
    { "", TODO_FILE,               "", "待办清单（可手工编辑）",       "Todo list (hand-editable)" },
    { "", TODO_DIR "/banner.conf", "", "欢迎横幅文案",                 "Welcome banner text" },
    { "", STATE_DIR "/",           "", "采集状态（tmpfs，重启后重建）", "Collected state (tmpfs)" },
    { "", VAR_DIR "/",             "", "折叠用的上次渲染哈希",         "Hashes used for folding" },
    { "", "MOTD_NOTICE_STATE_DIR / _VAR_DIR / _TODO_DIR", "",
      "覆盖上面三个目录（用户级安装 / 免 root 自测）",
      "Override the three directories above (per-user install / rootless self-test)" },
    { NULL, NULL, NULL, NULL, NULL }
};

/* collect 写出的 12 个状态文件 */
static const opt_t COLLECTORS[] = {
    { "", "00-meta",         "", "采集时间、主机名、启动时间、运行时长",     "timestamp, hostname, boot time, uptime" },
    { "", "10-reboot",       "", "是否需要重启、待重启软件包、已运行天数",   "reboot flag, pending packages, days since boot" },
    { "", "11-fsck",         "", "是否需要 fsck、原因",                      "fsck-at-boot flag and reason" },
    { "", "20-backup",       "", "备份状态 ok/failed/stale/missing、失败原因", "backup status and failure reason" },
    { "", "21-disk",         "", "根分区使用率、30 天增量、预计写满周数",    "root usage, 30-day growth, weeks until full" },
    { "", "30-failed-units", "", "失败的 systemd 单元数量与清单",            "failed systemd units" },
    { "", "31-cert-expiry",  "", "14 天内到期的证书",                        "certificates expiring within 14 days" },
    { "", "40-updates",      "", "待安装更新数、安全更新数",                 "pending updates and security updates" },
    { "", "41-ssh-fail",     "", "24 小时内 SSH 失败次数、fail2ban 封禁数",  "SSH failures in 24h and fail2ban bans" },
    { "", "42-lastlog",      "", "上次登录时间、用户、来源 IP、是否新来源",  "last login time, user, source IP, new-source flag" },
    { "", "50-git",          "", "未推送提交数与仓库明细",                   "unpushed commits and repo details" },
    { "", "51-cron",         "", "最近一个 systemd timer 及倒计时",          "next systemd timer and countdown" },
    { NULL, NULL, NULL, NULL, NULL }
};

/* 当前语言: -l / --lang 解析出来的结果，其他消息也按它输出 */
static lang_t g_lang = LANG_BOTH;

/* ------------------------------------------------------------------ */
/* 颜色与行打印                                                        */
/* ------------------------------------------------------------------ */

/*
 * 是否加粗标题。
 *
 * 非 tty 一律关闭颜色（管道、重定向、登录横幅路径）;
 * 另外与 motdctl 保持一致: NO_COLOR 非空或 TERM=dumb 时也关。
 */
static int color_on(FILE *out)
{
    const char *v;

    if (!isatty(fileno(out)))
        return 0;

    v = getenv("NO_COLOR");
    if (v != NULL && v[0] != '\0')
        return 0;

    v = getenv("TERM");
    if (v != NULL && strcmp(v, "dumb") == 0)
        return 0;

    return 1;
}

/* 小节标题: 前面空一行; 加粗时写成 "\033[1m标题\033[0m" */
static void print_heading(FILE *out, const char *title)
{
    if (color_on(out))
        fprintf(out, "\n\033[1m%s\033[0m\n", title);
    else
        fprintf(out, "\n%s\n", title);
}

/* 选项表: lang 决定取 desc_cn 还是 desc_eng */
static void print_opts(FILE *out, lang_t lang)
{
    const opt_t *o;
    const char *desc;

    for (o = OPTS; o->short_opt != NULL; o++) {
        desc = (lang == LANG_CN) ? o->desc_cn : o->desc_eng;
        /* 开头缩进 2 格; 短选项 %-2s、长选项 %-12s、参数 %-8s; 描述前留 2 个空格 */
        fprintf(out, "  %-2s %-12s %-8s  %s\n", o->short_opt, o->long_opt, o->arg, desc);
    }
}

/* 其他小节: name_w 是名称列宽度; name_w 为 15 时描述列与选项表同在第 28 列 */
static void print_rows(FILE *out, const opt_t *rows, lang_t lang, int name_w)
{
    const opt_t *r;
    const char *desc;

    for (r = rows; r->short_opt != NULL; r++) {
        desc = (lang == LANG_CN) ? r->desc_cn : r->desc_eng;
        fprintf(out, "  %-*s %-8s  %s\n", name_w, r->long_opt, r->arg, desc);
    }
}

/* 子命令页面末尾的「返回总览」 */
static void print_footer(FILE *out, const char *prog, lang_t lang)
{
    if (lang == LANG_CN)
        fprintf(out, "\n  %s help          返回总览\n", prog);
    else
        fprintf(out, "\n  %s help          Back to the overview\n", prog);
}

/* ------------------------------------------------------------------ */
/* 子命令页面                                                          */
/* ------------------------------------------------------------------ */

static void page_add(FILE *out, const char *prog, lang_t lang);
static void page_done(FILE *out, const char *prog, lang_t lang);
static void page_list(FILE *out, const char *prog, lang_t lang);
static void page_collect(FILE *out, const char *prog, lang_t lang);
static void page_render(FILE *out, const char *prog, lang_t lang);
static void page_show(FILE *out, const char *prog, lang_t lang);

/* ---- add ---------------------------------------------------------- */

static void page_add(FILE *out, const char *prog, lang_t lang)
{
    if (lang == LANG_CN) {
        fprintf(out, "%s add —— 追加一条待办\n", prog);

        print_heading(out, "用法:");
        fprintf(out, "  %s add <日期 YYYY-MM-DD> <优先级 H|M|L> <描述...>\n", prog);

        print_heading(out, "参数 1/3: 日期");
        fprintf(out,
            "  截止日期，必须写成 YYYY-MM-DD（这里不接受 MM-DD）\n"
            "  闰年与每月天数都会校验，写错直接报错，不会存进文件\n"
            "  它决定横幅 / list 里的紧急度标签：\n"
            "      截止日期  标签      颜色\n"
            "      已过期    [逾期]    红\n"
            "      今天      [今天]    琥珀\n"
            "      3 天内    [本周]    琥珀\n"
            "      更晚      [稍后]    暗色\n");

        print_heading(out, "参数 2/3: 优先级");
        fprintf(out,
            "  %-4s%-8s%s\n"
            "  %-4s%-8s%s\n"
            "  %-4s%-8s%s\n",
            "H", "高", "马上要处理，拖不得",
            "M", "中", "本周内要做",
            "L", "低", "有空再做");
        fprintf(out,
            "  只接受 H、M、L（大小写均可），别的值会被拒绝\n"
            "  作用：只在「截止日期相同」的条目之间决定先后\n"
            "  先到期的永远排在前面；同一天才轮到 H -> M -> L，再按描述排序\n"
            "  横幅、list、done 用的是同一套排序，所以序号永远对得上\n");

        print_heading(out, "参数 3/3: 描述");
        fprintf(out,
            "  可以拆成多个词写，程序自动用空格拼成一句\n"
            "      %s add 2026-12-20 H 整理 备份 配置\n"
            "      等价于:\n"
            "      %s add 2026-12-20 H \"整理 备份 配置\"\n",
            prog, prog);
        fprintf(out,
            "  落盘前自动做三件事：\n"
            "      - 剔除控制字符与 ANSI 转义序列\n"
            "      - 截断到 %d 字节（按 UTF-8 字符边界，不会切掉半个汉字）\n"
            "      - 转义反斜杠与竖线\n",
            TODO_DESC_MAX);
        fprintf(out,
            "  所以参数里直接写 | 就行，不用自己加反斜杠\n"
            "  手工编辑 todo.list 时才需要把 | 写成 \\|、把 \\ 写成 \\\\\n"
            "  落盘后的样子（人类可读，可直接改）:\n"
            "      2026-12-20 | H | 整理备份配置\n");
        fprintf(out,
            "  描述的第一个字段不能恰好是 H、M 或 L：解析时会把它当成优先级字段吃掉，add 直接拒绝\n");

        print_heading(out, "示例:");
        fprintf(out,
            "  sudo %s add 2026-12-20 H \"整理备份配置\"\n"
            "  sudo %s add 2026-12-25 M 提交 实验报告\n"
            "  sudo %s add 2026-12-31 L \"含 | 与 <b> 的描述\"\n",
            prog, prog, prog);

        print_heading(out, "相关:");
        fprintf(out,
            "  %s list —— 列出待办\n"
            "  %s done 1 —— 完成第 1 条\n",
            prog, prog);
        return;
    }

    fprintf(out, "%s add -- Append a todo item\n", prog);

    print_heading(out, "Usage:");
    fprintf(out, "  %s add <date YYYY-MM-DD> <priority H|M|L> <description...>\n", prog);

    print_heading(out, "Argument 1/3: date");
    fprintf(out,
        "  Deadline, must be YYYY-MM-DD (MM-DD is NOT accepted here)\n"
        "  Leap years and month lengths are validated; a bad date is rejected, never stored\n"
        "  It decides the urgency tag in the banner and in list:\n"
        "      deadline        tag          colour\n"
        "      %-14s  %s       %s\n"
        "      %-14s  %s       %s\n"
        "      %-14s  %s       %s\n"
        "      %-14s  %s       %s\n",
        "overdue", "[逾期]", "red",
        "today", "[今天]", "amber",
        "within 3 days", "[本周]", "amber",
        "later", "[稍后]", "dim");

    print_heading(out, "Argument 2/3: priority");
    fprintf(out,
        "  %-4s%-10s%s\n"
        "  %-4s%-10s%s\n"
        "  %-4s%-10s%s\n",
        "H", "High", "Urgent, cannot be postponed",
        "M", "Medium", "Should be done this week",
        "L", "Low", "Do it when you have time");
    fprintf(out,
        "  Only H, M, L are accepted (either case); anything else is rejected\n"
        "  What it does: only breaks ties between items with the SAME deadline\n"
        "  An earlier deadline always wins; on the same day it falls back to H -> M -> L, then description\n"
        "  The banner, list and done share this order, so their indices always agree\n");

    print_heading(out, "Argument 3/3: description");
    fprintf(out,
        "  You may split it into several words; they are joined with spaces automatically\n"
        "      %s add 2026-12-20 H tidy up the backup config\n"
        "      equivalent to:\n"
        "      %s add 2026-12-20 H \"tidy up the backup config\"\n",
        prog, prog);
    fprintf(out,
        "  Three things happen before it is written:\n"
        "      - strip control characters and ANSI escapes\n"
        "      - truncate to %d bytes on UTF-8 boundaries (never splits a character)\n"
        "      - escape backslash and pipe\n",
        TODO_DESC_MAX);
    fprintf(out,
        "  So you can type | directly in the argument, no backslash needed\n"
        "  Only when hand-editing todo.list do you need \\| for a pipe and \\\\ for a backslash\n"
        "  What it looks like on disk (readable, directly editable):\n"
        "      2026-12-20 | H | tidy up the backup config\n");
    fprintf(out,
        "  The first field of the description must not be exactly H, M or L: parsing would eat it as a priority field, so add rejects it\n");

    print_heading(out, "Examples:");
    fprintf(out,
        "  sudo %s add 2026-12-20 H \"Tidy up the backup config\"\n"
        "  sudo %s add 2026-12-25 M submit the lab report\n"
        "  sudo %s add 2026-12-31 L \"a description with | and <b>\"\n",
        prog, prog, prog);

    print_heading(out, "See also:");
    fprintf(out,
        "  %s list -- list todos\n"
        "  %s done 1 -- mark #1 as done\n",
        prog, prog);
}

/* ---- done --------------------------------------------------------- */

static void page_done(FILE *out, const char *prog, lang_t lang)
{
    if (lang == LANG_CN) {
        fprintf(out, "%s done —— 完成一条待办\n", prog);

        print_heading(out, "用法:");
        fprintf(out, "  %s done <序号>\n", prog);

        print_heading(out, "参数:");
        fprintf(out,
            "  <序号> 必须是 list 输出里的那个序号，从 1 开始\n"
            "  排序规则（与横幅、list 完全一致）：\n"
            "      先到期在前 -> 同一天 H -> M -> L -> 按描述\n"
            "  0、负数、非数字、越界都会报错并返回非零，绝不会误删\n");

        print_heading(out, "行为:");
        fprintf(out,
            "  - 先加锁再读文件，不会和 add 抢跑\n"
            "  - 只删目标那一行（连同行尾换行符）\n"
            "  - 注释行、空行、损坏行原样保留\n"
            "  - 整份文件原子替换，不会留下写了一半的文件\n");

        print_heading(out, "示例:");
        fprintf(out,
            "  %s list\n"
            "  %s done 1\n",
            prog, prog);

        print_heading(out, "相关:");
        fprintf(out, "  %s add —— 先加一条\n", prog);
        return;
    }

    fprintf(out, "%s done -- Mark a todo item as done\n", prog);

    print_heading(out, "Usage:");
    fprintf(out, "  %s done <index>\n", prog);

    print_heading(out, "Argument:");
    fprintf(out,
        "  <index> must be the one shown by list; it starts at 1\n"
        "  Ordering (identical to the banner and to list):\n"
        "      earliest deadline first -> same day: H, M, L -> then description\n"
        "  0, negative, non-numeric or out-of-range input errors out and never deletes the wrong line\n");

    print_heading(out, "Behaviour:");
    fprintf(out,
        "  - Takes the lock before reading, so it cannot race with add\n"
        "  - Deletes only that one line, plus its trailing newline\n"
        "  - Comment lines, blank lines and broken lines are left untouched\n"
        "  - The whole file is replaced atomically, never left half-written\n");

    print_heading(out, "Examples:");
    fprintf(out,
        "  %s list\n"
        "  %s done 1\n",
        prog, prog);

    print_heading(out, "See also:");
    fprintf(out, "  %s add -- add one first\n", prog);
}

/* ---- list --------------------------------------------------------- */

static void page_list(FILE *out, const char *prog, lang_t lang)
{
    if (lang == LANG_CN) {
        fprintf(out, "%s list —— 列出全部待办\n", prog);

        print_heading(out, "用法:");
        fprintf(out, "  %s list\n", prog);

        print_heading(out, "输出格式:");
        fprintf(out,
            "  序号  标签    截止日期    描述\n"
            "  1     [逾期]  2026-12-01  整理备份配置\n"
            "  序号：横幅「待办」区和 done 用的是同一套序号\n"
            "  标签：由截止日期决定，不是由优先级决定\n"
            "      [逾期]  已过期      红\n"
            "      [今天]  今天到期    琥珀\n"
            "      [本周]  3 天内      琥珀\n"
            "      [稍后]  更晚        暗色\n");
        fprintf(out,
            "  标签语言与横幅一致，按 -l > MOTD_NOTICE_LANG > locale > 中文 决定:\n"
            "      英文时换成 [overdue] / [today] / [this week] / [later]\n"
            "      其余情况用上面这组中文标签\n");
        fprintf(out,
            "  横幅最多显示 %d 条，超出的折叠成「…还有 N 项」；list 永远显示全部\n"
            "  描述在打印前会转义反斜杠、反引号、竖线、&、尖括号，保护终端\n",
            TODO_MAX_SHOW);

        print_heading(out, "损坏行:");
        fprintf(out,
            "  格式不对的行会被跳过，末尾单独提示行数\n"
            "  空行与 # 开头的注释行会被忽略，不算损坏\n"
            "  手工编辑时竖线写成 \\|、反斜杠写成 \\\\，其余字符原样保存\n");

        print_heading(out, "示例:");
        fprintf(out,
            "  %s list\n"
            "  %s list | head -3\n",
            prog, prog);

        print_heading(out, "相关:");
        fprintf(out,
            "  %s add 2026-12-20 H \"描述\"\n"
            "  %s done 1\n",
            prog, prog);
        return;
    }

    fprintf(out, "%s list -- List all todo items\n", prog);

    print_heading(out, "Usage:");
    fprintf(out, "  %s list\n", prog);

    print_heading(out, "Output format:");
    fprintf(out,
        "  index  tag      deadline    description\n"
        "  1      [逾期]   2026-12-01  Tidy up the backup config\n"
        "  index: the banner's todo section and done share the same numbering\n"
        "  tag: derived from the deadline, NOT from the priority\n"
        "      %s  %-14s  %s\n"
        "      %s  %-14s  %s\n"
        "      %s  %-14s  %s\n"
        "      %s  %-14s  %s\n",
        "[逾期]", "overdue", "red",
        "[今天]", "due today", "amber",
        "[本周]", "within 3 days", "amber",
        "[稍后]", "later", "dim");
    fprintf(out,
        "  The tags follow the banner language (-l > MOTD_NOTICE_LANG > locale > Chinese):\n"
        "      in English they become [overdue] / [today] / [this week] / [later]\n"
        "      otherwise you get the Chinese tags shown above\n");
    fprintf(out,
        "  The banner shows at most %d items and folds the rest into \"...and N more\"; list always shows all of them\n"
        "  The description is escaped (backslash, backtick, pipe, ampersand, angle brackets) before printing, to protect your terminal\n",
        TODO_MAX_SHOW);

    print_heading(out, "Broken lines:");
    fprintf(out,
        "  Malformed lines are skipped and reported once at the end\n"
        "  Blank lines and lines starting with # are ignored, not counted as broken\n"
        "  When hand-editing: \\| for a pipe, \\\\ for a backslash; everything else is kept as-is\n");

    print_heading(out, "Examples:");
    fprintf(out,
        "  %s list\n"
        "  %s list | head -3\n",
        prog, prog);

    print_heading(out, "See also:");
    fprintf(out,
        "  %s add 2026-12-20 H \"description\"\n"
        "  %s done 1\n",
        prog, prog);
}

/* ---- collect ------------------------------------------------------ */

static void page_collect(FILE *out, const char *prog, lang_t lang)
{
    if (lang == LANG_CN) {
        fprintf(out, "%s collect —— 采集系统状态\n", prog);

        print_heading(out, "用法:");
        fprintf(out, "  sudo %s collect\n", prog);

        print_heading(out, "做什么:");
        fprintf(out, "  依次运行 12 个采集器，各自原子写入 %s/NN-名称：\n", STATE_DIR);
        print_rows(out, COLLECTORS, LANG_CN, 15);
        fprintf(out,
            "  采集失败只影响自己那一项，不会让整次采集失败\n"
            "  %s 在 tmpfs 上，重启后自动清空（由 tmpfiles.d 重建）\n",
            STATE_DIR);
#ifdef __APPLE__
        fprintf(out,
            "  macOS：只有 meta / disk / updates / git / lastlog 有对应实现，\n"
            "  其余采集器（reboot / fsck / backup / failed-units / cert / ssh-fail / cron）\n"
            "  在 macOS 没有对应机制，恒为空，不会谎报\n"
            "  git 默认只扫 ~/Projects、~/Developer、~/src、~/Code；~/Desktop、\n"
            "  ~/Documents、~/Downloads 受 TCC 保护默认跳过，设 MOTD_NOTICE_GIT_PROTECTED=1\n"
            "  （并给 motdctl 授予完全磁盘访问权限）才扫\n"
            "  整次采集超过 MOTD_NOTICE_COLLECT_TIMEOUT（默认 300 秒）会自行中止，下次重试\n");
#endif

        print_heading(out, "什么时候手动跑:");
        fprintf(out,
            "  改完待办、重启完、或想立刻看到最新状态时：\n"
            "      sudo %s collect && %s render\n"
            "  平时不用手动跑：motd-collect.timer 每 15 分钟自动执行\n"
            "  注意：采集完还要再 render 一次，横幅才会用上新状态\n",
            prog, prog);

        print_heading(out, "相关:");
        fprintf(out,
            "  %s render\n"
            "  systemctl status motd-collect.timer\n",
            prog);
        return;
    }

    fprintf(out, "%s collect -- Collect system state\n", prog);

    print_heading(out, "Usage:");
    fprintf(out, "  sudo %s collect\n", prog);

    print_heading(out, "What it does:");
    fprintf(out, "  Runs 12 collectors, each atomically writing %s/NN-name:\n", STATE_DIR);
    print_rows(out, COLLECTORS, LANG_ENG, 15);
    fprintf(out,
        "  A failing collector only affects its own entry, never the whole run\n"
        "  %s lives on tmpfs and is emptied on reboot (recreated by tmpfiles.d)\n",
        STATE_DIR);
#ifdef __APPLE__
    fprintf(out,
        "  macOS: only meta / disk / updates / git / lastlog are implemented;\n"
        "  the remaining collectors (reboot / fsck / backup / failed-units / cert /\n"
        "  ssh-fail / cron) have no macOS equivalent and stay empty instead of lying\n"
        "  git only scans ~/Projects, ~/Developer, ~/src, ~/Code by default;\n"
        "  ~/Desktop, ~/Documents and ~/Downloads are TCC-protected and skipped\n"
        "  unless MOTD_NOTICE_GIT_PROTECTED=1 (and motdctl has Full Disk Access)\n"
        "  a collect running longer than MOTD_NOTICE_COLLECT_TIMEOUT (default 300s)\n"
        "  aborts itself and is retried on the next interval\n");
#endif

    print_heading(out, "When to run it manually:");
    fprintf(out,
        "  Right after editing todos, rebooting, or whenever you want fresh state:\n"
        "      sudo %s collect && %s render\n"
        "  Normally you don't need to: motd-collect.timer runs it every 15 minutes\n"
        "  Note: render again afterwards for the banner to pick up the new state\n",
        prog, prog);

    print_heading(out, "See also:");
    fprintf(out,
        "  %s render\n"
        "  systemctl status motd-collect.timer\n",
        prog);
}

/* ---- render ------------------------------------------------------- */

static void page_render(FILE *out, const char *prog, lang_t lang)
{
    if (lang == LANG_CN) {
        fprintf(out, "%s render —— 渲染登录横幅\n", prog);

        print_heading(out, "用法:");
        fprintf(out,
            "  %s render%*s# 渲染到标准输出\n"
            "  sudo %s render%*s# 顺便更新折叠用的 last-seen\n"
            "  平时由 /etc/update-motd.d/45-notice 调用，你不用手动跑\n",
            prog, 10, "", prog, 5, "");

        print_heading(out, "特点:");
        fprintf(out,
            "  - 只读状态，不 fork 任何子进程，不碰网络、不扫磁盘\n"
            "  - 单次约 1.6 ms（pam_motd 的超时是 30 秒，余量很大）\n"
            "  - 不写 %s；last-seen 只在 root 下更新\n",
            TODO_DIR);

        print_heading(out, "四种形态:");
        fprintf(out,
            "  1. 有新内容        -> 区块完整展开\n"
            "  2. 某个区块没变    -> 折叠成一行「▸ 需要处理 (2) · 与上次相同」\n"
            "  3. 全都没变        -> 整条横幅只剩一行状态，末尾带暗色的「%s show」\n"
            "  4. 什么都没有      -> 一行「（其余一切正常 · …）」，不带提示\n",
            prog);

        print_heading(out, "区块:");
        fprintf(out,
            "  ▸ 需要处理 (N)  红      需要你现在动手\n"
            "  ▸ 有变化   (N)  琥珀    情况变了，看一眼\n"
            "  ▸ 待办     (N)  暗色    你记下的事\n");

        print_heading(out, "颜色:");
        fprintf(out,
            "  - 尊重 NO_COLOR 与 TERM=dumb\n"
            "  - pam_motd 用 env -i 生成 MOTD，环境变量被全部清空，\n"
            "    所以登录路径上 TERM 和 NO_COLOR 都读不到 -> 颜色保持开启\n"
            "  - 需要纯文本时手动跑：\n"
            "      NO_COLOR=1 %s render\n",
            prog);

        print_heading(out, "语言:");
        fprintf(out,
            "  横幅只有一种语言，优先级从高到低:\n"
            "      1. -l cn | -l eng\n"
            "      2. 环境变量 MOTD_NOTICE_LANG=cn|eng\n"
            "      3. 本机 locale: LC_ALL -> LC_MESSAGES -> LANG，zh* 中文、en* 英文\n"
            "      4. 其它（C、POSIX、未知语言）一律中文\n"
            "  登录路径由 pam_motd 用 env -i 调起，读不到 locale，所以默认是中文;\n"
            "  想让登录横幅固定语言，在 %s/banner.conf 里写 BANNER_LANG=cn 或 BANNER_LANG=eng\n",
            TODO_DIR);

        print_heading(out, "相关:");
        fprintf(out,
            "  %s show —— 强制展开，看看到底是哪一项\n"
            "  sudo %s collect —— 手动刷新状态\n"
            "  cat %s/banner.conf —— 改欢迎横幅文案\n",
            prog, prog, TODO_DIR);
        return;
    }

    fprintf(out, "%s render -- Render the login banner\n", prog);

    print_heading(out, "Usage:");
    fprintf(out,
        "  %s render%*s# render to stdout\n"
        "  sudo %s render%*s# also updates last-seen\n"
        "  Normally invoked by /etc/update-motd.d/45-notice; you rarely run it yourself\n",
        prog, 10, "", prog, 5, "");

    print_heading(out, "Properties:");
    fprintf(out,
        "  - Reads state only: no fork, no network, no disk scan\n"
        "  - About 1.6 ms per run (pam_motd's timeout is 30 s, plenty of headroom)\n"
        "  - Never writes %s; last-seen is updated only when run as root\n",
        TODO_DIR);

    print_heading(out, "Four shapes:");
    fprintf(out,
        "  1. new content          -> blocks fully expanded\n"
        "  2. a block unchanged    -> folded to one line 「▸ 需要处理 (2) · 与上次相同」\n"
        "  3. nothing changed      -> only the status line, ending with a dim \"%s show\"\n"
        "  4. nothing at all       -> one line 「（其余一切正常 · …）」, no hint\n",
        prog);

    print_heading(out, "Sections:");
    fprintf(out,
        "  ▸ 需要处理 (N)  red    needs action now\n"
        "  ▸ 有变化   (N)  amber  something changed\n"
        "  ▸ 待办     (N)  dim    your own notes\n");

    print_heading(out, "Colours:");
    fprintf(out,
        "  - Honours NO_COLOR and TERM=dumb\n"
        "  - pam_motd generates the MOTD with env -i (environment cleared),\n"
        "    so TERM and NO_COLOR are unreadable there -> colours stay on\n"
        "  - For plain text, run it yourself:\n"
        "      NO_COLOR=1 %s render\n",
        prog);

    print_heading(out, "Language:");
    fprintf(out,
        "  The banner is printed in exactly one language, highest priority first:\n"
        "      1. -l cn | -l eng\n"
        "      2. environment MOTD_NOTICE_LANG=cn|eng\n"
        "      3. the locale: LC_ALL -> LC_MESSAGES -> LANG, zh* Chinese, en* English\n"
        "      4. anything else (C, POSIX, unknown) -> Chinese\n"
        "  pam_motd runs the login path with env -i, so no locale is readable there and the banner stays Chinese;\n"
        "  to pin the login banner, set BANNER_LANG=cn or BANNER_LANG=eng in %s/banner.conf\n",
        TODO_DIR);

    print_heading(out, "See also:");
    fprintf(out,
        "  %s show -- force-expand, see what it is\n"
        "  sudo %s collect -- refresh state manually\n"
        "  cat %s/banner.conf -- edit the welcome banner\n",
        prog, prog, TODO_DIR);
}

/* ---- show --------------------------------------------------------- */

static void page_show(FILE *out, const char *prog, lang_t lang)
{
    if (lang == LANG_CN) {
        fprintf(out, "%s show —— 展开查看全部内容\n", prog);

        print_heading(out, "用法:");
        fprintf(out, "  %s show\n", prog);

        print_heading(out, "和 render 的区别:");
        fprintf(out,
            "  render   登录用的模式：跟 last-seen 比对，没变的区块折叠成一行；\n"
            "           看过了就更新 last-seen，所以同一份内容只完整展开一次\n"
            "  show     强制展开所有区块，完全不碰 last-seen\n");

        print_heading(out, "什么时候用:");
        fprintf(out,
            "  登录时看到「自上次查看后无变化 · 需处理 1 项」却不知道是哪一项：\n"
            "      %s show\n"
            "  那行状态的末尾本来就会带一句暗色的「%s show」提示\n"
            "  查看不消费状态，看多少次都行，下次登录该折叠还是折叠\n"
            "  反过来，想让它下次登录也完整展开，就改状态让它真的变化\n",
            prog, prog);

        print_heading(out, "权限:");
        fprintf(out, "  普通用户即可（只读，不写任何文件）\n");

        print_heading(out, "语言:");
        fprintf(out,
            "  与 render 完全一致: -l > MOTD_NOTICE_LANG > locale（zh* 中文、en* 英文）> 中文\n");

        print_heading(out, "示例:");
        fprintf(out,
            "  %s show\n"
            "  %s show | less\n",
            prog, prog);

        print_heading(out, "相关:");
        fprintf(out,
            "  %s render —— 登录时实际执行的\n"
            "  %s collect —— 先刷新状态\n",
            prog, prog);
        return;
    }

    fprintf(out, "%s show -- Show everything, expanded\n", prog);

    print_heading(out, "Usage:");
    fprintf(out, "  %s show\n", prog);

    print_heading(out, "How it differs from render:");
    fprintf(out,
        "  render   The login mode: compares against last-seen, folds unchanged blocks,\n"
        "           and records that you saw it, so each state is expanded only once\n"
        "  show     Forces every block open and never touches last-seen\n");

    print_heading(out, "When to use it:");
    fprintf(out,
        "  When the login banner says \"...no change · 1 item needs attention\" and you want to know which one:\n"
        "      %s show\n"
        "  The status line already ends with a dim \"%s show\" hint\n"
        "  Looking never consumes the seen-state, so the next login still folds as usual\n"
        "  If you want the next login to expand it too, make the state actually change\n",
        prog, prog);

    print_heading(out, "Privileges:");
    fprintf(out, "  Any user (read-only, writes nothing)\n");

    print_heading(out, "Language:");
    fprintf(out,
        "  Same as render: -l > MOTD_NOTICE_LANG > locale (zh* Chinese, en* English) > Chinese\n");

    print_heading(out, "Examples:");
    fprintf(out,
        "  %s show\n"
        "  %s show | less\n",
        prog, prog);

    print_heading(out, "See also:");
    fprintf(out,
        "  %s render -- what actually runs at login\n"
        "  %s collect -- refresh the state first\n",
        prog, prog);
}

/* ------------------------------------------------------------------ */
/* 整块输出                                                            */
/* ------------------------------------------------------------------ */

/* 总览的一整块: 只出一种语言 */
static void overview_block(FILE *out, const char *prog, lang_t lang)
{
    if (lang == LANG_CN) {
        fprintf(out, "%s %s —— 分级 SSH 登录横幅（MOTD）系统控制器\n", prog, PROG_VERSION);
        print_heading(out, "用法:");
        fprintf(out, "  %s [选项] <子命令> [参数]\n", prog);
        print_heading(out, "选项:");
        print_opts(out, LANG_CN);
        fprintf(out, "  -l 的取值: cn（仅中文）、eng（仅英文），其他值回退中英双语\n");
        fprintf(out, "  横幅与 list 标签没有「双语」这一档: -l > MOTD_NOTICE_LANG > locale（zh* 中文、en* 英文）> 中文\n");
        print_heading(out, "子命令:");
        print_rows(out, CMDS, LANG_CN, 15);
        print_heading(out, "查看帮助:");
        print_rows(out, HELP_WORDS, LANG_CN, 15);
        print_heading(out, "权限:");
        print_rows(out, PRIVS, LANG_CN, 21);
        print_heading(out, "退出码:");
        print_rows(out, EXITS, LANG_CN, 15);
        print_heading(out, "示例:");
        fprintf(out,
            "  sudo %s collect\n"
            "  %s render\n"
            "  sudo %s add 2026-12-20 H \"整理备份配置\"\n"
            "  %s list\n"
            "  %s done 1\n",
            prog, prog, prog, prog, prog);
        print_heading(out, "文件:");
        print_rows(out, FILES, LANG_CN, 28);
        return;
    }

    fprintf(out, "%s %s -- Tiered SSH login banner (MOTD) controller\n", prog, PROG_VERSION);
    print_heading(out, "Usage:");
    fprintf(out, "  %s [options] <subcommand> [args]\n", prog);
    print_heading(out, "Options:");
    print_opts(out, LANG_ENG);
    fprintf(out, "  -l values: cn (Chinese only), eng (English only); anything else falls back to both\n");
    fprintf(out, "  The banner and the list tags have no \"both\" mode: -l > MOTD_NOTICE_LANG > locale (zh* Chinese, en* English) > Chinese\n");
    print_heading(out, "Commands:");
    print_rows(out, CMDS, LANG_ENG, 15);
    print_heading(out, "Getting help:");
    print_rows(out, HELP_WORDS, LANG_ENG, 15);
    print_heading(out, "Privileges:");
    print_rows(out, PRIVS, LANG_ENG, 21);
    print_heading(out, "Exit codes:");
    print_rows(out, EXITS, LANG_ENG, 15);
    print_heading(out, "Examples:");
    fprintf(out,
        "  sudo %s collect\n"
        "  %s render\n"
        "  sudo %s add 2026-12-20 H \"Tidy up the backup config\"\n"
        "  %s list\n"
        "  %s done 1\n",
        prog, prog, prog, prog, prog);
    print_heading(out, "Files:");
    print_rows(out, FILES, LANG_ENG, 28);
}

/* 某个子命令的一整块: 不是子命令就回退总览 */
static void cmd_block(FILE *out, const char *prog, const char *cmd, lang_t lang)
{
    if (strcmp(cmd, "add") == 0)
        page_add(out, prog, lang);
    else if (strcmp(cmd, "done") == 0)
        page_done(out, prog, lang);
    else if (strcmp(cmd, "list") == 0)
        page_list(out, prog, lang);
    else if (strcmp(cmd, "collect") == 0)
        page_collect(out, prog, lang);
    else if (strcmp(cmd, "render") == 0)
        page_render(out, prog, lang);
    else if (strcmp(cmd, "show") == 0)
        page_show(out, prog, lang);
    else {
        overview_block(out, prog, lang);
        return;
    }
    print_footer(out, prog, lang);
}

/*
 * LANG_BOTH: 中文一整块在前，英文一整块在后;
 * LANG_CN / LANG_ENG: 只打印对应的那一整块。
 */
static void help_overview(FILE *out, const char *prog, lang_t lang)
{
    if (lang == LANG_BOTH || lang == LANG_CN)
        overview_block(out, prog, LANG_CN);
    if (lang == LANG_BOTH)
        fputc('\n', out);
    if (lang == LANG_BOTH || lang == LANG_ENG)
        overview_block(out, prog, LANG_ENG);
}

static void help_cmd(FILE *out, const char *prog, const char *cmd, lang_t lang)
{
    if (lang == LANG_BOTH || lang == LANG_CN)
        cmd_block(out, prog, cmd, LANG_CN);
    if (lang == LANG_BOTH)
        fputc('\n', out);
    if (lang == LANG_BOTH || lang == LANG_ENG)
        cmd_block(out, prog, cmd, LANG_ENG);
}

/* ------------------------------------------------------------------ */
/* 公共接口                                                            */
/* ------------------------------------------------------------------ */

void print_help(const char *prog, lang_t lang)
{
    help_overview(stdout, prog, lang);
}

void print_help_to(FILE *out, const char *prog, lang_t lang)
{
    help_overview(out, prog, lang);
}

void print_help_cmd(const char *prog, const char *cmd, lang_t lang)
{
    help_cmd(stdout, prog, cmd, lang);
}

void print_help_cmd_to(FILE *out, const char *prog, const char *cmd, lang_t lang)
{
    help_cmd(out, prog, cmd, lang);
}

lang_t motdhelp_lang(void)
{
    return g_lang;
}

/* locale 的语言部分是否以某两个字母开头（大小写不敏感） */
static bool lang_starts_with(const char *locale, const char *prefix)
{
    int i;

    for (i = 0; i < 2; i++) {
        int a = (unsigned char)locale[i];
        int b = (unsigned char)prefix[i];
        if (a == '\0')
            return false;
        if (tolower(a) != tolower(b))
            return false;
    }
    return true;
}

lang_t motdhelp_banner_lang(void)
{
    const char *v;

    /* 1. 显式 -l / --lang */
    if (g_lang == LANG_CN || g_lang == LANG_ENG)
        return g_lang;

    /* 2. MOTD_NOTICE_LANG（cn / eng，其它取值忽略，继续看 locale） */
    v = getenv("MOTD_NOTICE_LANG");
    if (v != NULL && v[0] != '\0') {
        if (strcmp(v, "cn") == 0)
            return LANG_CN;
        if (strcmp(v, "eng") == 0)
            return LANG_ENG;
    }

    /* 3. 本机 locale: LC_ALL → LC_MESSAGES → LANG */
    v = getenv("LC_ALL");
    if (v == NULL || v[0] == '\0')
        v = getenv("LC_MESSAGES");
    if (v == NULL || v[0] == '\0')
        v = getenv("LANG");
    if (v != NULL && v[0] != '\0') {
        if (lang_starts_with(v, "zh"))
            return LANG_CN;
        if (lang_starts_with(v, "en"))
            return LANG_ENG;
    }

    /* 4. C / POSIX / 未知语言 / 登录路径的 env -i: 保持中文 */
    return LANG_CN;
}

int motdhelp_is_subcommand(const char *s)
{
    const opt_t *c;

    if (s == NULL)
        return 0;
    for (c = CMDS; c->short_opt != NULL; c++)
        if (strcmp(c->long_opt, s) == 0)
            return 1;
    return 0;
}

int motdhelp_is_help_word(const char *s)
{
    return s != NULL && (strcmp(s, "about") == 0 || strcmp(s, "--help") == 0 ||
                         strcmp(s, "-h") == 0 || strcmp(s, "help") == 0);
}

/* 其他消息: 默认中英各一行，中文在前 */
void motdhelp_msg(FILE *out, const char *prog, const char *cn_fmt, const char *eng_fmt, ...)
{
    va_list ap;

    if (g_lang == LANG_BOTH || g_lang == LANG_CN) {
        fprintf(out, "%s: ", prog);
        va_start(ap, eng_fmt);
        vfprintf(out, cn_fmt, ap);
        va_end(ap);
        fputc('\n', out);
    }
    if (g_lang == LANG_BOTH || g_lang == LANG_ENG) {
        fprintf(out, "%s: ", prog);
        va_start(ap, eng_fmt);
        vfprintf(out, eng_fmt, ap);
        va_end(ap);
        fputc('\n', out);
    }
}

/* ------------------------------------------------------------------ */
/* -l / --lang                                                         */
/* ------------------------------------------------------------------ */

static void set_lang(const char *val, const char *prog)
{
    if (strcmp(val, "cn") == 0) {
        g_lang = LANG_CN;
    } else if (strcmp(val, "eng") == 0) {
        g_lang = LANG_ENG;
    } else {
        g_lang = LANG_BOTH;   /* 先回退，提示本身也用默认的双语 */
        motdhelp_msg(stderr, prog, "忽略非法语言值: %s，回退中英双语",
                     "ignoring invalid language value: %s, falling back to both", val);
    }
}

/* add 的参数是 <日期> <优先级> <描述...>: 前两个位置参数之后全部是描述 */
#define ADD_FIXED_ARGS 2

int motdhelp_parse_lang(int argc, char **argv, const char *prog)
{
    int i;
    int n = 1;         /* 写回 argv 的位置 */
    int npos = 0;      /* 已见到的位置参数个数 */
    int nargs = 0;     /* 子命令之后见到的位置参数个数 */
    int is_add = 0;    /* 第一个位置参数是 add */
    int in_desc = 0;   /* 已进入 add 的描述区: 后面全部按位置参数保留 */

    for (i = 1; i < argc; i++) {
        const char *a = argv[i];

        /*
         * 除了 add 的描述区，其余位置都认 -l / --lang <LANG> / --lang=<LANG>:
         *   - 子命令之前（motdctl -l eng done 1）
         *   - help 页面里（motdctl --help -l eng、motdctl help add -l eng）
         *   - 定长子命令之后（motdctl done 1 -l eng、motdctl list -l eng）
         *   - add 的日期、优先级之前（motdctl add -l eng 2026-12-20 H 描述）
         * add 的描述区（日期、优先级之后）一律按位置参数保留，描述里可以写 -l。
         */
        if (!in_desc) {
            if (strcmp(a, "-l") == 0 || strcmp(a, "--lang") == 0) {
                if (i + 1 >= argc) {
                    motdhelp_msg(stderr, prog, "选项 -l 需要参数",
                                 "option -l requires an argument");
                    return -1;
                }
                set_lang(argv[++i], prog);
                continue;
            }
            if (strncmp(a, "--lang=", 7) == 0) {
                set_lang(a + 7, prog);
                continue;
            }
        }

        /* help 词（about / --help / -h / help）不占位置参数名额 */
        if (!(motdhelp_is_help_word(a) && npos < 2) && a[0] != '-') {
            if (npos == 0)
                is_add = (strcmp(a, "add") == 0);
            else if (is_add && ++nargs >= ADD_FIXED_ARGS)
                in_desc = 1;
            npos++;
        }

        argv[n++] = argv[i];
    }
    argv[n] = NULL;
    return n;
}

#ifdef MOTDHELP_STANDALONE
/* 单独预览时的程序名: argv[0] 的文件名部分; 取不到就用默认名 */
static const char *prog_name(const char *argv0)
{
    const char *slash;

    if (argv0 == NULL || argv0[0] == '\0')
        return PROG_NAME;

    slash = strrchr(argv0, '/');
    return (slash != NULL) ? slash + 1 : argv0;
}

int main(int argc, char **argv)
{
    const char *prog = prog_name(argc > 0 ? argv[0] : NULL);
    int i;

    argc = motdhelp_parse_lang(argc, argv, prog);
    if (argc < 0)
        return 2;

    for (i = 1; i < argc; i++) {
        const char *a = argv[i];

        if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            print_help(prog, motdhelp_lang());
            return 0;
        }
        if (strcmp(a, "-V") == 0 || strcmp(a, "--version") == 0) {
            printf("%s %s\n", prog, PROG_VERSION);
            return 0;
        }
        if (motdhelp_is_subcommand(a)) {
            print_help_cmd(prog, a, motdhelp_lang());
            return 0;
        }

        motdhelp_msg(stderr, prog, "无法识别的参数: %s", "unrecognized argument: %s", a);
        motdhelp_msg(stderr, prog, "用 -h 查看帮助", "use -h to see the help");
        return 2;
    }

    /* 不带参数时也打印帮助 */
    print_help(prog, motdhelp_lang());
    return 0;
}
#endif /* MOTDHELP_STANDALONE */
