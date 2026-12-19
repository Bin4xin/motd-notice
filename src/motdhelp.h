/*
 * motdhelp.h —— motdctl 的帮助与消息输出（实现见 motdhelp.c）
 */

#ifndef MOTDHELP_H
#define MOTDHELP_H

#include <stdio.h>

/* 输出语言 */
typedef enum {
    LANG_BOTH = 0,  /* 默认: 中文一整块 + 英文一整块，中文在前 */
    LANG_CN,        /* 仅中文 */
    LANG_ENG        /* 仅英文 */
} lang_t;

/*
 * 帮助文案里用到的路径与上限。
 * motdctl.c 也用它们，所以定义放在这里，两边只维护一份。
 */
#define PROG_VERSION   "1.0.0"

/*
 * 平台默认路径。
 * macOS 没有 /run，也没有 tmpfiles.d，采集状态放 /var/run；
 * 三个目录都能用环境变量覆盖（用户级安装 / 免 root 自测），见 motdctl.c。
 */
#if defined(__APPLE__)
#  define MOTD_STATE_DIR "/var/run/motd-notice"
#else
#  define MOTD_STATE_DIR "/run/motd-state"
#endif
#define MOTD_VAR_DIR   "/var/lib/motd-notice"
#define MOTD_TODO_DIR  "/etc/motd-notice"

#define STATE_DIR      MOTD_STATE_DIR
#define VAR_DIR        MOTD_VAR_DIR
/*
 * 待办清单所在目录。
 *
 * 刻意不用 /etc/motd.d —— pam_motd 1.7 的默认 motd_dir 是
 * "/etc/motd.d:/run/motd.d:/usr/lib/motd.d"，登录时会把这些目录下的文件
 * 原样打印到横幅里（/etc/pam.d/sshd 第 34 行 pam_motd.so noupdate）。
 */
#define TODO_DIR       MOTD_TODO_DIR
#define TODO_FILE      TODO_DIR "/todo.list"

#define TODO_MAX_SHOW  5
#define TODO_DESC_MAX  192

/* 当前语言（-l / --lang 解析出来的结果） */
lang_t motdhelp_lang(void);

/*
 * 横幅（render / show）与 list 标签用的语言: 只有中文或英文，没有「双语」。
 *
 * 优先级:
 *   1. 显式 -l / --lang cn|eng;
 *   2. 环境变量 MOTD_NOTICE_LANG（cn / eng，其它取值忽略）;
 *   3. 本机 locale: LC_ALL → LC_MESSAGES → LANG 里第一个非空值，
 *      语言部分以 zh 开头 → 中文，以 en 开头 → 英文;
 *   4. 其它一律中文（C、POSIX、未知语言，以及 pam_motd 的 env -i 登录路径）。
 *
 * 消息（motdhelp_msg）不受影响: 没给 -l 时仍然是中英各一行。
 */
lang_t motdhelp_banner_lang(void);

/*
 * 扫描并从 argv 里删掉 -l / --lang <LANG>（含 --lang=LANG），设置当前语言。
 *
 * 返回删掉之后的 argc（argv 原地重排，并以 NULL 结尾）; -l 缺参数时返回 -1。
 * 非法值不报错退出，回退默认的中英双语。
 *
 * 除了 add 的描述区，其余位置都认 -l: 子命令之前、help 页面里、
 * 定长子命令之后（done / list / collect / render / show）、
 * 以及 add 的日期、优先级之前。
 * add 的描述区（日期、优先级之后）一律按位置参数保留，描述里可以写 -l。
 */
int motdhelp_parse_lang(int argc, char **argv, const char *prog);

/* 是否是子命令 / 是否是「我要看帮助」的写法（about / --help / -h / help） */
int motdhelp_is_subcommand(const char *s);
int motdhelp_is_help_word(const char *s);

/* 总览。print_help 打到 stdout，print_help_to 打到指定流 */
void print_help(const char *prog, lang_t lang);
void print_help_to(FILE *out, const char *prog, lang_t lang);

/* 某个子命令的详细页面; cmd 不是子命令时回退总览 */
void print_help_cmd(const char *prog, const char *cmd, lang_t lang);
void print_help_cmd_to(FILE *out, const char *prog, const char *cmd, lang_t lang);

/*
 * 其他消息: 中英各一份格式串，共用同一组参数，按当前语言输出。
 * 每种语言打印一行「prog: 消息」。
 */
/*
 * 两个格式串都要按 printf 规则检查: GCC 允许一条声明上挂两个 format 属性，
 * 第一个要检查的位置必须是变参（...）所在的下标，也就是第 5 个参数。
 * clang 未实测，不加检查。
 */
#if defined(__GNUC__) && !defined(__clang__)
#  define MOTDHELP_PRINTF \
      __attribute__((format(printf, 3, 5))) __attribute__((format(printf, 4, 5)))
#else
#  define MOTDHELP_PRINTF
#endif

void motdhelp_msg(FILE *out, const char *prog, const char *cn_fmt, const char *eng_fmt, ...)
    MOTDHELP_PRINTF;

#endif /* MOTDHELP_H */
