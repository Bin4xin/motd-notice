/*
 * motdctl.c —— 分级 SSH 登录横幅（MOTD）系统控制器
 *
 * 子命令：
 *   collect              采集系统状态，原子写入 /run/motd-state/
 *   render               读取 /run/motd-state/ 与 /etc/motd-notice/todo.list，输出横幅
 *                        （尊重折叠：没变的区块只留一行）
 *   show                 强制展开全部区块，不写 last-seen（纯查看）
 *   add <日期> <H|M|L> <描述>   追加待办
 *   done <序号>          完成待办（重建文件，原子替换）
 *   list                 列出待办（done 使用的序号来源）
 *
 * 约束：仅 POSIX C + libc，无第三方依赖；render 路径不 fork 任何子进程。
 */

/*
 * 特性宏：
 *   Linux 走 _XOPEN_SOURCE 700（strptime / strtok_r / localtime_r 等）。
 *   macOS 不能定义 _XOPEN_SOURCE —— 那会把 sys/sysctl.h 依赖的 u_int / u_char /
 *   u_short 等 BSD 类型藏起来（真机 clang 12 实测报 unknown type name）；
 *   _DARWIN_C_SOURCE 才是 macOS 上「POSIX + BSD + Darwin」的正确开关。
 */
#ifdef __APPLE__
#  define _DARWIN_C_SOURCE 1
#else
#  define _XOPEN_SOURCE 700
#  define _DEFAULT_SOURCE
#endif

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>

/* macOS 没有 O_DIRECTORY；目录用 O_RDONLY 打开即可（后面的 fsync 失败也无妨）。 */
#ifndef O_DIRECTORY
#  define O_DIRECTORY 0
#endif
#include <unistd.h>
#ifdef __APPLE__
#  include <sys/sysctl.h>
#  include <sys/time.h>
#else
#  include <utmp.h>
#endif

/* 帮助文案、-l 语言解析、中英消息; 同时带来 PROG_VERSION / MOTD_STATE_DIR /
 * MOTD_VAR_DIR / MOTD_TODO_DIR / TODO_MAX_SHOW / TODO_DESC_MAX 这几个两边共用的常量 */
#include "motdhelp.h"

#define PROG          "motdctl"

/*
 * 运行时路径：环境变量优先（用户级安装 / 免 root 自测），否则用平台默认。
 *
 * motdhelp.h 里的 STATE_DIR / VAR_DIR / TODO_DIR / TODO_FILE 是给帮助文案用的
 * 编译期字面量；这里把同名宏换成运行时取值，调用点一行都不用改。
 */
static const char *motd_dir(const char *envname, const char *dflt)
{
    const char *v = getenv(envname);

    return (v && v[0] != '\0') ? v : dflt;
}

/* 拼 <dir>/<name>；八个缓冲区轮转，同一条语句里用几个派生路径也不会互相覆盖。 */
static const char *motd_path(const char *envname, const char *dflt, const char *name)
{
    static char bufs[8][PATH_MAX];
    static int idx;
    char *b = bufs[idx];

    idx = (idx + 1) % 8;
    if (snprintf(b, sizeof(bufs[0]), "%s/%s", motd_dir(envname, dflt), name) >= (int)sizeof(bufs[0]))
        b[0] = '\0';
    return b;
}

#undef STATE_DIR
#undef VAR_DIR
#undef TODO_DIR
#undef TODO_FILE
#define STATE_DIR (motd_dir("MOTD_NOTICE_STATE_DIR", MOTD_STATE_DIR))
#define VAR_DIR   (motd_dir("MOTD_NOTICE_VAR_DIR",   MOTD_VAR_DIR))
#define TODO_DIR  (motd_dir("MOTD_NOTICE_TODO_DIR",  MOTD_TODO_DIR))
#define TODO_FILE (motd_path("MOTD_NOTICE_TODO_DIR", MOTD_TODO_DIR, "todo.list"))

/* 路径常量（同样走运行时目录） */
#define LAST_SEEN_FILE (motd_path("MOTD_NOTICE_VAR_DIR", MOTD_VAR_DIR, "last-seen"))
#define SEEN_IPS_FILE  (motd_path("MOTD_NOTICE_VAR_DIR", MOTD_VAR_DIR, "seen-ips"))
#define DISK_LOG_FILE  (motd_path("MOTD_NOTICE_VAR_DIR", MOTD_VAR_DIR, "disk.log"))
#define TODO_LOCK      (motd_path("MOTD_NOTICE_TODO_DIR", MOTD_TODO_DIR, ".todo.lock"))

/* 家目录根：Linux 是 /home，macOS 是 /Users。 */
#ifdef __APPLE__
#  define HOME_ROOT "/Users"
#else
#  define HOME_ROOT "/home"
#endif

/* 行为常量 */
#define DISK_LOG_MAX_LINES 20000
#define DISK_WINDOW_DAYS   30
#define BACKUP_STALE_HOURS 48
#define CERT_WARN_DAYS     14
#define SSH_FAIL_THRESHOLD 20
#define GIT_MAX_REPOS      40
#define CMD_TIMEOUT_MS     20000

/* 颜色 */
#define C_RED   "\033[1;31m"
#define C_AMBER "\033[1;33m"
#define C_GREEN "\033[0;32m"
#define C_DIM   "\033[0;90m"
#define C_RESET "\033[0m"

enum { CLR_NONE = 0, CLR_RED, CLR_AMBER, CLR_GREEN, CLR_DIM };

/* 展开模式下横幅顶部的暗色分隔线（60 列） */
#define MOTD_RULE "────────────────────────────────────────────────────────────"

/* ------------------------------------------------------------------ */
/* 通用工具：动态字符串缓冲                                            */
/* ------------------------------------------------------------------ */

typedef struct {
    char  *data;
    size_t len;
    size_t cap;
} sb_t;

static void sb_init(sb_t *b)
{
    b->data = NULL;
    b->len  = 0;
    b->cap  = 0;
}

static void sb_free(sb_t *b)
{
    free(b->data);
    sb_init(b);
}

static bool sb_reserve(sb_t *b, size_t extra)
{
    size_t ncap;
    char *nd;

    if (b->len + extra + 1 <= b->cap)
        return true;

    ncap = b->cap ? b->cap : 256;
    while (ncap < b->len + extra + 1) {
        if (ncap > (size_t)-1 / 2)
            return false;
        ncap *= 2;
    }
    nd = realloc(b->data, ncap);
    if (!nd)
        return false;
    b->data = nd;
    b->cap  = ncap;
    return true;
}

static bool sb_append(sb_t *b, const char *s, size_t n)
{
    if (!sb_reserve(b, n))
        return false;
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
    return true;
}

static bool sb_puts(sb_t *b, const char *s)
{
    return sb_append(b, s, strlen(s));
}

static bool sb_putc(sb_t *b, char c)
{
    return sb_append(b, &c, 1);
}

static bool sb_printf(sb_t *b, const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0)
        return false;
    if (!sb_reserve(b, (size_t)n))
        return false;

    va_start(ap, fmt);
    n = vsnprintf(b->data + b->len, (size_t)n + 1, fmt, ap);
    va_end(ap);
    if (n < 0)
        return false;
    b->len += (size_t)n;
    return true;
}

/*
 * 横幅（render / show）与 list 标签的语言: 只有中文或英文。
 * 由 main 在解析完 -l 之后设置; 消息（motdhelp_msg）不受它影响。
 */
static lang_t g_blang = LANG_CN;

/* 纯字面量: 按横幅语言二选一 */
static const char *bt(const char *cn, const char *eng)
{
    return g_blang == LANG_ENG ? eng : cn;
}

/*
 * 带格式串的版本: 中英两份格式串共用同一组参数。
 * 位置与 motdhelp_msg 一致（cn 第 3 个、eng 第 4 个、变参从第 5 个开始），
 * 所以可以直接复用 MOTDHELP_PRINTF，两份格式串都会被 GCC 校验。
 */
static void bfmt(char *buf, size_t bufsz, const char *cn_fmt, const char *eng_fmt, ...)
    MOTDHELP_PRINTF;

static void bfmt(char *buf, size_t bufsz, const char *cn_fmt, const char *eng_fmt, ...)
{
    va_list ap;

    va_start(ap, eng_fmt);
    vsnprintf(buf, bufsz, g_blang == LANG_ENG ? eng_fmt : cn_fmt, ap);
    va_end(ap);
}

#if defined(__GNUC__) && !defined(__clang__)
#  define SB_L_PRINTF \
      __attribute__((format(printf, 2, 4))) __attribute__((format(printf, 3, 4)))
#else
#  define SB_L_PRINTF
#endif

/* sb_printf 的双语版: cn 第 2 个、eng 第 3 个、变参从第 4 个开始 */
static bool sb_printf_l(sb_t *b, const char *cn_fmt, const char *eng_fmt, ...)
    SB_L_PRINTF;

static bool sb_printf_l(sb_t *b, const char *cn_fmt, const char *eng_fmt, ...)
{
    va_list ap;
    int n;
    const char *fmt = g_blang == LANG_ENG ? eng_fmt : cn_fmt;

    va_start(ap, eng_fmt);
    n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0)
        return false;
    if (!sb_reserve(b, (size_t)n))
        return false;

    va_start(ap, eng_fmt);
    n = vsnprintf(b->data + b->len, (size_t)n + 1, fmt, ap);
    va_end(ap);
    if (n < 0)
        return false;
    b->len += (size_t)n;
    return true;
}

/* ------------------------------------------------------------------ */
/* SHA-256（自实现，避免第三方依赖）                                   */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t      state[8];
    uint64_t      bitlen;
    unsigned char buf[64];
    size_t        buflen;
} sha256_ctx_t;

static const uint32_t sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u,
    0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u,
    0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
    0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au,
    0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

#define ROTR32(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_transform(sha256_ctx_t *ctx, const unsigned char *data)
{
    uint32_t m[64], a, b, c, d, e, f, g, h, t1, t2;
    int i;

    for (i = 0; i < 16; i++)
        m[i] = ((uint32_t)data[i * 4] << 24) | ((uint32_t)data[i * 4 + 1] << 16) |
               ((uint32_t)data[i * 4 + 2] << 8) | (uint32_t)data[i * 4 + 3];
    for (i = 16; i < 64; i++) {
        uint32_t s0 = ROTR32(m[i - 15], 7) ^ ROTR32(m[i - 15], 18) ^ (m[i - 15] >> 3);
        uint32_t s1 = ROTR32(m[i - 2], 17) ^ ROTR32(m[i - 2], 19) ^ (m[i - 2] >> 10);
        m[i] = m[i - 16] + s0 + m[i - 7] + s1;
    }

    a = ctx->state[0]; b = ctx->state[1]; c = ctx->state[2]; d = ctx->state[3];
    e = ctx->state[4]; f = ctx->state[5]; g = ctx->state[6]; h = ctx->state[7];

    for (i = 0; i < 64; i++) {
        uint32_t S1 = ROTR32(e, 6) ^ ROTR32(e, 11) ^ ROTR32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t S0 = ROTR32(a, 2) ^ ROTR32(a, 13) ^ ROTR32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        t1 = h + S1 + ch + sha256_k[i] + m[i];
        t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }

    ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c; ctx->state[3] += d;
    ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
}

static void sha256_init(sha256_ctx_t *ctx)
{
    ctx->state[0] = 0x6a09e667u; ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u; ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu; ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu; ctx->state[7] = 0x5be0cd19u;
    ctx->bitlen = 0;
    ctx->buflen = 0;
}

static void sha256_update(sha256_ctx_t *ctx, const void *data, size_t len)
{
    const unsigned char *p = data;
    size_t i;

    for (i = 0; i < len; i++) {
        ctx->buf[ctx->buflen++] = p[i];
        if (ctx->buflen == 64) {
            sha256_transform(ctx, ctx->buf);
            ctx->bitlen += 512;
            ctx->buflen = 0;
        }
    }
}

static void sha256_final(sha256_ctx_t *ctx, unsigned char *out)
{
    size_t i = ctx->buflen;

    ctx->bitlen += (uint64_t)ctx->buflen * 8;
    ctx->buf[i++] = 0x80;
    if (i > 56) {
        while (i < 64)
            ctx->buf[i++] = 0x00;
        sha256_transform(ctx, ctx->buf);
        i = 0;
    }
    while (i < 56)
        ctx->buf[i++] = 0x00;

    ctx->buf[56] = (unsigned char)(ctx->bitlen >> 56);
    ctx->buf[57] = (unsigned char)(ctx->bitlen >> 48);
    ctx->buf[58] = (unsigned char)(ctx->bitlen >> 40);
    ctx->buf[59] = (unsigned char)(ctx->bitlen >> 32);
    ctx->buf[60] = (unsigned char)(ctx->bitlen >> 24);
    ctx->buf[61] = (unsigned char)(ctx->bitlen >> 16);
    ctx->buf[62] = (unsigned char)(ctx->bitlen >> 8);
    ctx->buf[63] = (unsigned char)(ctx->bitlen);
    sha256_transform(ctx, ctx->buf);

    for (i = 0; i < 4; i++) {
        out[i]      = (unsigned char)(ctx->state[0] >> (24 - i * 8));
        out[i + 4]  = (unsigned char)(ctx->state[1] >> (24 - i * 8));
        out[i + 8]  = (unsigned char)(ctx->state[2] >> (24 - i * 8));
        out[i + 12] = (unsigned char)(ctx->state[3] >> (24 - i * 8));
        out[i + 16] = (unsigned char)(ctx->state[4] >> (24 - i * 8));
        out[i + 20] = (unsigned char)(ctx->state[5] >> (24 - i * 8));
        out[i + 24] = (unsigned char)(ctx->state[6] >> (24 - i * 8));
        out[i + 28] = (unsigned char)(ctx->state[7] >> (24 - i * 8));
    }
}

static void sha256_hex(const void *data, size_t len, char out[65])
{
    static const char hex[] = "0123456789abcdef";
    unsigned char dg[32];
    sha256_ctx_t ctx;
    int i;

    sha256_init(&ctx);
    sha256_update(&ctx, data, len);
    sha256_final(&ctx, dg);
    for (i = 0; i < 32; i++) {
        out[i * 2]     = hex[dg[i] >> 4];
        out[i * 2 + 1] = hex[dg[i] & 0x0f];
    }
    out[64] = '\0';
}

/* ------------------------------------------------------------------ */
/* 文件与目录工具                                                      */
/* ------------------------------------------------------------------ */

static bool path_exists(const char *path)
{
    struct stat st;

    return stat(path, &st) == 0;
}

static bool mkdir_p(const char *path, mode_t mode)
{
    char tmp[PATH_MAX];
    size_t len, i;

    len = strlen(path);
    if (len == 0 || len >= sizeof(tmp))
        return false;
    memcpy(tmp, path, len + 1);
    if (tmp[len - 1] == '/')
        tmp[len - 1] = '\0';

    for (i = 1; tmp[i] != '\0'; i++) {
        if (tmp[i] != '/')
            continue;
        tmp[i] = '\0';
        if (mkdir(tmp, mode) != 0 && errno != EEXIST)
            return false;
        tmp[i] = '/';
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST)
        return false;
    return true;
}

/* 读取整个文件；成功返回 malloc 的缓冲区，失败返回 NULL。
 * 注意：/proc 等虚拟文件 st_size 为 0，必须使用可增长缓冲区。 */
static char *read_file(const char *path, size_t *outlen)
{
    int fd;
    struct stat st;
    char *buf;
    size_t total = 0, cap;

    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return NULL;
    if (fstat(fd, &st) != 0 || S_ISDIR(st.st_mode)) {
        close(fd);
        return NULL;
    }
    cap = (st.st_size > 0) ? (size_t)st.st_size + 1 : 8192;
    buf = malloc(cap);
    if (!buf) {
        close(fd);
        return NULL;
    }
    for (;;) {
        ssize_t n;

        if (total + 1 >= cap) {
            size_t ncap = cap * 2;
            char *nb = realloc(buf, ncap);
            if (!nb) {
                free(buf);
                close(fd);
                return NULL;
            }
            buf = nb;
            cap = ncap;
        }
        n = read(fd, buf + total, cap - total - 1);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            free(buf);
            close(fd);
            return NULL;
        }
        if (n == 0)
            break;
        total += (size_t)n;
    }
    buf[total] = '\0';
    close(fd);
    if (outlen)
        *outlen = total;
    return buf;
}

/*
 * 原子写：同目录写临时文件 -> fsync -> rename -> fsync 目录。
 * 保证任何时刻目标文件要么是旧内容，要么是完整新内容。
 */
static bool write_file_atomic(const char *path, const char *data, size_t len,
                              mode_t mode, uid_t uid, gid_t gid)
{
    char tmp[PATH_MAX];
    char dir[PATH_MAX];
    int fd, dfd;
    size_t off = 0;
    const char *slash;

    slash = strrchr(path, '/');
    if (!slash)
        return false;
    if ((size_t)(slash - path) >= sizeof(dir))
        return false;
    memcpy(dir, path, (size_t)(slash - path));
    dir[slash - path] = '\0';
    if (dir[0] == '\0')
        strcpy(dir, "/");

    if (snprintf(tmp, sizeof(tmp), "%s/.tmp.%s.%ld", dir, "motdctl", (long)getpid()) >= (int)sizeof(tmp))
        return false;

    fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
    if (fd < 0) {
        (void)unlink(tmp);
        return false;
    }
    (void)fchmod(fd, mode);
    if (geteuid() == 0) {
        if (fchown(fd, uid, gid) != 0) {
            /* 非 root 或不支持属主设置时忽略：属主仍由运行用户决定 */
        }
    }

    while (off < len) {
        ssize_t n = write(fd, data + off, len - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            close(fd);
            (void)unlink(tmp);
            return false;
        }
        off += (size_t)n;
    }
    if (fsync(fd) != 0) {
        close(fd);
        (void)unlink(tmp);
        return false;
    }
    if (close(fd) != 0) {
        (void)unlink(tmp);
        return false;
    }
    if (rename(tmp, path) != 0) {
        (void)unlink(tmp);
        return false;
    }
    dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) {
        (void)fsync(dfd);
        close(dfd);
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* 文本安全处理：ANSI 剔除、危险字符转义、显示宽度                       */
/* ------------------------------------------------------------------ */

/* 判断是否为 UTF-8 序列的合法起始字节长度。 */
static int utf8_seq_len(unsigned char c)
{
    if (c < 0x80)
        return 1;
    if ((c & 0xe0) == 0xc0)
        return 2;
    if ((c & 0xf0) == 0xe0)
        return 3;
    if ((c & 0xf8) == 0xf0)
        return 4;
    return 0;
}

static bool utf8_valid(const unsigned char *p, int len)
{
    int i;

    if (len == 1)
        return true;
    if (len < 2 || len > 4)
        return false;
    for (i = 1; i < len; i++) {
        if ((p[i] & 0xc0) != 0x80)
            return false;
    }
    if (len == 2 && p[0] < 0xc2)
        return false;
    if (len == 3 && p[0] == 0xe0 && p[1] < 0xa0)
        return false;
    if (len == 3 && p[0] == 0xed && p[1] >= 0xa0)
        return false;
    if (len == 4 && p[0] == 0xf0 && p[1] < 0x90)
        return false;
    if (len == 4 && p[0] == 0xf4 && p[1] >= 0x90)
        return false;
    return true;
}

/*
 * sanitize_text: 剔除 ANSI 转义序列与控制字符，保留合法的 UTF-8。
 * 外部可控文本（待办描述、主机名、包名等）在进入终端前必须经过此函数。
 */
static void sanitize_text(const char *in, sb_t *out)
{
    const unsigned char *p = (const unsigned char *)in;

    while (*p) {
        unsigned char c = *p;

        if (c == 0x1b) {
            /* ESC 序列：CSI / OSC / DCS 等，整段丢弃 */
            if (p[1] == '[') {
                p += 2;
                while (*p && !(*p >= 0x40 && *p <= 0x7e))
                    p++;
                if (*p)
                    p++;
                continue;
            }
            if (p[1] == ']' || p[1] == 'P' || p[1] == '^' || p[1] == '_') {
                p += 2;
                while (*p) {
                    if (*p == 0x07) { p++; break; }
                    if (*p == 0x1b && p[1] == '\\') { p += 2; break; }
                    p++;
                }
                continue;
            }
            p += 2;
            continue;
        }
        if (c < 0x20 || c == 0x7f) {
            /* 控制字符：制表/换行统一压成空格 */
            if (c == '\t' || c == '\n' || c == '\r')
                (void)sb_putc(out, ' ');
            p++;
            continue;
        }
        if (c < 0x80) {
            (void)sb_putc(out, (char)c);
            p++;
            continue;
        }
        {
            int len = utf8_seq_len(c);
            if (len > 0 && utf8_valid(p, len)) {
                (void)sb_append(out, (const char *)p, (size_t)len);
                p += len;
            } else {
                p++; /* 丢弃非法字节 */
            }
        }
    }
}

/*
 * escape_display: 对已 sanitize 的文本转义终端敏感字符。
 * 转义集合：\ ` | & < >
 */
static void escape_display(const char *in, sb_t *out)
{
    const char *p;

    for (p = in; *p; p++) {
        if (*p == '\\' || *p == '`' || *p == '|' || *p == '&' || *p == '<' || *p == '>')
            (void)sb_putc(out, '\\');
        (void)sb_putc(out, *p);
    }
}

/*
 * escape_field: 存储到 "|" 分隔字段时的转义。
 * 只转义反斜杠与竖线两个"结构性"字符，保证字段可无歧义切分；
 * 其余字符（空格、尖括号、反引号等）原样保留 —— 文件保持人类可读、可手工编辑。
 * 终端安全由渲染前的 escape_display 统一负责。
 */
static void escape_field(const char *in, sb_t *out)
{
    const char *p;

    for (p = in; *p; p++) {
        if (*p == '\\' || *p == '|')
            (void)sb_putc(out, '\\');
        (void)sb_putc(out, *p);
    }
}

/* 反转义：\x -> x */
static void unescape_field(const char *in, sb_t *out)
{
    const char *p;

    for (p = in; *p; p++) {
        if (*p == '\\' && p[1] != '\0') {
            p++;
            (void)sb_putc(out, *p);
        } else {
            (void)sb_putc(out, *p);
        }
    }
}

/* 计算字符串在终端中的显示宽度（CJK 记 2 列）。 */
static int u8_width(const char *s)
{
    const unsigned char *p = (const unsigned char *)s;
    int width = 0;

    while (*p) {
        unsigned int cp;
        int len = utf8_seq_len(*p);

        if (len == 0) {
            p++;
            continue;
        }
        if (len == 1) {
            cp = *p;
        } else {
            static const unsigned char mask[5] = { 0, 0x7f, 0x1f, 0x0f, 0x07 };
            int i;
            cp = (unsigned int)(p[0] & mask[len]);
            for (i = 1; i < len; i++)
                cp = (cp << 6) | (unsigned int)(p[i] & 0x3f);
        }
        p += (size_t)len;

        if (cp == 0)
            continue;
        if ((cp >= 0x0300 && cp <= 0x036f) || (cp >= 0x200b && cp <= 0x200f) ||
            (cp >= 0xfe00 && cp <= 0xfe0f) || cp == 0xfeff)
            continue; /* 组合字符 / 零宽字符 */
        if ((cp >= 0x1100 && cp <= 0x115f) || (cp >= 0x2e80 && cp <= 0xa4cf) ||
            (cp >= 0xac00 && cp <= 0xd7a3) || (cp >= 0xf900 && cp <= 0xfaff) ||
            (cp >= 0xfe30 && cp <= 0xfe6f) || (cp >= 0xff00 && cp <= 0xff60) ||
            (cp >= 0xffe0 && cp <= 0xffe6) || (cp >= 0x1f300 && cp <= 0x1faff) ||
            (cp >= 0x20000 && cp <= 0x3fffd))
            width += 2;
        else
            width += 1;
    }
    return width;
}

/* 按 UTF-8 字符边界截断到最多 max 字节。 */
static void truncate_utf8(const char *in, size_t max, sb_t *out)
{
    const unsigned char *p = (const unsigned char *)in;
    size_t used = 0;

    while (*p) {
        int len = utf8_seq_len(*p);
        if (len <= 0) {
            p++;
            continue;
        }
        if (used + (size_t)len > max)
            break;
        (void)sb_append(out, (const char *)p, (size_t)len);
        used += (size_t)len;
        p += len;
    }
}

/* ------------------------------------------------------------------ */
/* 子进程执行（带超时）                                                */
/* ------------------------------------------------------------------ */

static int64_t now_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (int64_t)ts.tv_sec * 1000 + (int64_t)ts.tv_nsec / 1000000;
}

/*
 * run_cmd: fork/exec 并捕获 stdout，超时后 kill 进程组。
 * 返回 >=0 为子进程退出码，-1 为执行失败，-2 为超时。
 */
static int run_cmd(char *const argv[], char **out, size_t *outlen, int timeout_ms)
{
    int pfd[2];
    pid_t pid;
    int status = 0;
    size_t total = 0, cap = 0;
    char *buf = NULL;
    int64_t deadline;

    if (out)
        *out = NULL;
    if (outlen)
        *outlen = 0;

    if (pipe(pfd) != 0)
        return -1;

    pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        int devnull;
        (void)setpgid(0, 0);
        devnull = open("/dev/null", O_WRONLY | O_CLOEXEC);
        if (devnull >= 0) {
            (void)dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO)
                close(devnull);
        }
        if (dup2(pfd[1], STDOUT_FILENO) < 0)
            _exit(127);
        close(pfd[0]);
        close(pfd[1]);
        execvp(argv[0], argv);
        _exit(127);
    }

    (void)setpgid(pid, pid);
    close(pfd[1]);
    deadline = now_ms() + timeout_ms;

    for (;;) {
        struct pollfd pfd_p;
        int wait_ms, r;
        ssize_t n;

        wait_ms = (int)(deadline - now_ms());
        if (wait_ms < 0)
            wait_ms = 0;
        pfd_p.fd = pfd[0];
        pfd_p.events = POLLIN;
        pfd_p.revents = 0;

        r = poll(&pfd_p, 1, wait_ms);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (r == 0) {
            (void)kill(-pid, SIGKILL);
            (void)kill(pid, SIGKILL);
            close(pfd[0]);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
                ;
            free(buf);
            return -2;
        }
        if (total + 65536 + 1 > cap) {
            size_t ncap = cap ? cap * 2 : 131072;
            char *nb = realloc(buf, ncap);
            if (!nb) {
                (void)kill(-pid, SIGKILL);
                close(pfd[0]);
                while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
                    ;
                free(buf);
                return -1;
            }
            buf = nb;
            cap = ncap;
        }
        n = read(pfd[0], buf + total, cap - total - 1);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n == 0)
            break;
        total += (size_t)n;
    }

    close(pfd[0]);
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
        ;

    if (buf) {
        buf[total] = '\0';
        if (out) {
            *out = buf;
            if (outlen)
                *outlen = total;
        } else {
            free(buf);
        }
    }

    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return -1;
}

/* 统计子串出现次数。 */
static long count_occurrences(const char *hay, const char *needle)
{
    size_t nlen = strlen(needle);
    long n = 0;
    const char *p;

    if (nlen == 0)
        return 0;
    for (p = hay; (p = strstr(p, needle)) != NULL; p += nlen)
        n++;
    return n;
}

/* ------------------------------------------------------------------ */
/* 时间工具                                                            */
/* ------------------------------------------------------------------ */

/* Howard Hinnant 算法：公历天数 -> Unix epoch 秒（UTC）。 */
static int64_t days_from_civil(int y, unsigned m, unsigned d)
{
    int64_t era, doe;
    unsigned yoe, doy;

    y -= (m <= 2);
    era = (y >= 0 ? y : y - 399) / 400;
    yoe = (unsigned)(y - era * 400);
    doy = (153u * (m + (m > 2 ? -3u : 9u)) + 2u) / 5u + d - 1u;
    doe = (int64_t)yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static int64_t timegm_portable(struct tm *tm)
{
    int64_t days = days_from_civil(tm->tm_year + 1900, (unsigned)tm->tm_mon + 1u,
                                   (unsigned)tm->tm_mday);
    return days * 86400 + tm->tm_hour * 3600 + tm->tm_min * 60 + tm->tm_sec;
}

/* 解析 "Thu 2026-12-10 22:30:00"（本地时间）返回 epoch，失败返回 -1。 */
static int64_t parse_local_datetime(const char *s)
{
    struct tm tm;
    time_t t;

    memset(&tm, 0, sizeof(tm));
    tm.tm_isdst = -1;
    if (strptime(s, "%a %Y-%m-%d %H:%M:%S", &tm) == NULL)
        return -1;
    t = mktime(&tm);
    if (t == (time_t)-1)
        return -1;
    return (int64_t)t;
}

/* 解析 "Dec 20 14:27:07 2026 GMT"（UTC）返回 epoch，失败返回 -1。 */
static int64_t parse_utc_datetime(const char *s)
{
    struct tm tm;

    memset(&tm, 0, sizeof(tm));
    tm.tm_isdst = 0;
    if (strptime(s, "%b %d %H:%M:%S %Y", &tm) == NULL)
        return -1;
    return timegm_portable(&tm);
}

/* 把 "2 天前" 之类的相对时间写入缓冲区。 */
static void humanize_age(int64_t epoch, time_t now, char *buf, size_t bufsz)
{
    int64_t diff;

    if (epoch <= 0) {
        bfmt(buf, bufsz, "未知", "unknown");
        return;
    }
    diff = (int64_t)now - epoch;
    if (diff < 0)
        diff = 0;
    if (diff < 60)
        bfmt(buf, bufsz, "刚刚", "just now");
    else if (diff < 3600)
        bfmt(buf, bufsz, "%lld 分钟前", "%lld min ago", (long long)(diff / 60));
    else if (diff < 86400)
        bfmt(buf, bufsz, "%lld 小时前", "%lld h ago", (long long)(diff / 3600));
    else
        bfmt(buf, bufsz, "%lld 天前", "%lld d ago", (long long)(diff / 86400));
}

/* 把秒数格式化成 "1 小时 54 分后" / "3 分 9 秒后"。 */
static void humanize_duration(int64_t secs, char *buf, size_t bufsz)
{
    if (secs < 0)
        secs = 0;
    if (secs < 60)
        bfmt(buf, bufsz, "%lld 秒后", "in %lld s", (long long)secs);
    else if (secs < 3600)
        bfmt(buf, bufsz, "%lld 分后", "in %lld min", (long long)(secs / 60));
    else if (secs < 86400) {
        int64_t h = secs / 3600, m = (secs % 3600) / 60;
        bfmt(buf, bufsz, "%lld 小时 %lld 分后", "in %lld h %lld min",
             (long long)h, (long long)m);
    } else {
        int64_t d = secs / 86400, h = (secs % 86400) / 3600;
        bfmt(buf, bufsz, "%lld 天 %lld 小时后", "in %lld d %lld h",
             (long long)d, (long long)h);
    }
}

/* ------------------------------------------------------------------ */
/* 状态仓库：/run/motd-state 下的 key=value 集合                        */
/* ------------------------------------------------------------------ */

typedef struct {
    char *key;
    char *value;
} kv_t;

typedef struct {
    kv_t   *items;
    size_t  n;
    size_t  cap;
} store_t;

static void store_init(store_t *s)
{
    s->items = NULL;
    s->n = 0;
    s->cap = 0;
}

static void store_free(store_t *s)
{
    size_t i;

    for (i = 0; i < s->n; i++) {
        free(s->items[i].key);
        free(s->items[i].value);
    }
    free(s->items);
    store_init(s);
}

static void store_put(store_t *s, const char *key, const char *value)
{
    if (s->n == s->cap) {
        size_t ncap = s->cap ? s->cap * 2 : 32;
        kv_t *ni = realloc(s->items, ncap * sizeof(*ni));
        if (!ni)
            return;
        s->items = ni;
        s->cap = ncap;
    }
    s->items[s->n].key = strdup(key);
    s->items[s->n].value = strdup(value);
    if (!s->items[s->n].key || !s->items[s->n].value) {
        free(s->items[s->n].key);
        free(s->items[s->n].value);
        return;
    }
    s->n++;
}

static const char *store_get(const store_t *s, const char *key)
{
    size_t i;

    for (i = 0; i < s->n; i++) {
        if (strcmp(s->items[i].key, key) == 0)
            return s->items[i].value;
    }
    return NULL;
}

static long store_get_long(const store_t *s, const char *key, long dflt)
{
    const char *v = store_get(s, key);
    char *end = NULL;
    long r;

    if (!v || !*v)
        return dflt;
    r = strtol(v, &end, 10);
    if (end == v)
        return dflt;
    return r;
}

static bool store_get_bool(const store_t *s, const char *key)
{
    const char *v = store_get(s, key);

    return v && strcmp(v, "1") == 0;
}

static int name_cmp(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* 读取目录下的所有状态文件（按文件名排序，保证顺序稳定）。 */
static void store_load(store_t *s, const char *dir)
{
    DIR *d = opendir(dir);
    struct dirent *de;
    char **names = NULL;
    size_t nnames = 0, cap = 0;
    size_t i;

    store_init(s);
    if (!d)
        return;

    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.')
            continue;
        if (nnames == cap) {
            size_t ncap = cap ? cap * 2 : 32;
            char **nn = realloc(names, ncap * sizeof(*nn));
            if (!nn) {
                free(names);
                closedir(d);
                store_free(s);
                return;
            }
            names = nn;
            cap = ncap;
        }
        names[nnames] = strdup(de->d_name);
        if (!names[nnames])
            break;
        nnames++;
    }
    closedir(d);

    if (nnames > 1)
        qsort(names, nnames, sizeof(*names), name_cmp);

    for (i = 0; i < nnames; i++) {
        char path[PATH_MAX];
        char *content;
        char *line, *save = NULL;

        if (snprintf(path, sizeof(path), "%s/%s", dir, names[i]) >= (int)sizeof(path)) {
            free(names[i]);
            continue;
        }
        free(names[i]);
        content = read_file(path, NULL);
        if (!content)
            continue;
        for (line = strtok_r(content, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            char *eq = strchr(line, '=');
            if (!eq || eq == line)
                continue;
            *eq = '\0';
            store_put(s, line, eq + 1);
        }
        free(content);
    }
    free(names);
}

/* ------------------------------------------------------------------ */
/* 采集层                                                              */
/* ------------------------------------------------------------------ */

/* 写一个 key=value 行，值先做 ANSI 剔除（渲染阶段再做显示转义）。 */
static void state_line(sb_t *out, const char *key, const char *value)
{
    sb_t clean;

    sb_init(&clean);
    sanitize_text(value ? value : "", &clean);
    sb_printf(out, "%s=%s\n", key, clean.data ? clean.data : "");
    sb_free(&clean);
}

static void state_line_num(sb_t *out, const char *key, long value)
{
    sb_printf(out, "%s=%ld\n", key, value);
}

/* 原子写入一个状态文件。 */
static bool write_state(const char *name, const sb_t *body)
{
    char path[PATH_MAX];

    if (snprintf(path, sizeof(path), "%s/%s", STATE_DIR, name) >= (int)sizeof(path))
        return false;
    return write_file_atomic(path, body->data ? body->data : "", body->len, 0644, 0, 0);
}

/* ---- 00-meta ---------------------------------------------------- */

/* 取系统启动时间（epoch 秒）；失败返回 0。 */
static int64_t boot_time_epoch(void)
{
#ifdef __APPLE__
    struct timeval tv;
    size_t len = sizeof(tv);
    int mib[2] = { CTL_KERN, KERN_BOOTTIME };

    memset(&tv, 0, sizeof(tv));
    if (sysctl(mib, 2, &tv, &len, NULL, 0) == 0)
        return (int64_t)tv.tv_sec;
    return 0;
#else
    char *content = read_file("/proc/stat", NULL);
    int64_t boot = 0;

    if (content) {
        char *p = strstr(content, "\nbtime ");
        if (p)
            boot = (int64_t)strtoll(p + 7, NULL, 10);
        free(content);
    }
    return boot;
#endif
}

static void collect_meta(sb_t *out)
{
    char host[256];
    int64_t boot_time = 0;
    int64_t uptime = 0;

    if (gethostname(host, sizeof(host)) != 0)
        snprintf(host, sizeof(host), "unknown");
    host[sizeof(host) - 1] = '\0';

    boot_time = boot_time_epoch();
#ifdef __APPLE__
    /* macOS 没有 /proc/uptime：运行时长 = 现在 - 启动时间。 */
    if (boot_time > 0)
        uptime = (int64_t)time(NULL) - boot_time;
#else
    {
        char *content = read_file("/proc/uptime", NULL);
        if (content) {
            uptime = (int64_t)strtoll(content, NULL, 10);
            free(content);
        }
    }
#endif

    state_line_num(out, "meta.collected_at", (long)time(NULL));
    state_line(out, "meta.hostname", host);
    state_line_num(out, "meta.boot_time", (long)boot_time);
    state_line_num(out, "meta.uptime_seconds", (long)uptime);
}

/* ---- 10-reboot -------------------------------------------------- */

static void collect_reboot(sb_t *out, int64_t boot_time)
{
    bool required = path_exists("/var/run/reboot-required") || path_exists("/run/reboot-required");
    char *content;
    sb_t pkgs;
    long count = 0;
    long uptime_days = 0;
    char *line, *save = NULL;

    if (boot_time > 0) {
        int64_t up = (int64_t)time(NULL) - boot_time;
        if (up > 0)
            uptime_days = (long)(up / 86400);
    }

    sb_init(&pkgs);
    content = read_file("/var/run/reboot-required.pkgs", NULL);
    if (!content)
        content = read_file("/run/reboot-required.pkgs", NULL);
    if (content) {
        for (line = strtok_r(content, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            sb_t one;
            sb_init(&one);
            while (*line == ' ' || *line == '\t')
                line++;
            if (*line == '\0')
                continue;
            sanitize_text(line, &one);
            if (pkgs.len > 0)
                (void)sb_puts(&pkgs, ", ");
            (void)sb_puts(&pkgs, one.data ? one.data : "");
            count++;
            sb_free(&one);
        }
        free(content);
    }

    state_line_num(out, "reboot.required", required ? 1 : 0);
    state_line_num(out, "reboot.uptime_days", uptime_days);
    state_line(out, "reboot.packages", pkgs.data ? pkgs.data : "");
    state_line_num(out, "reboot.package_count", count);
    sb_free(&pkgs);
}

/* ---- 11-fsck ---------------------------------------------------- */

/* 从 /proc/mounts 取得根文件系统所在设备。 */
static bool root_source_device(char *buf, size_t bufsz)
{
    char *content = read_file("/proc/mounts", NULL);
    char *line, *save = NULL;
    bool found = false;

    if (!content)
        return false;
    for (line = strtok_r(content, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *sp1 = strchr(line, ' ');
        char *sp2;
        if (!sp1)
            continue;
        sp2 = strchr(sp1 + 1, ' ');
        if (!sp2)
            continue;
        *sp2 = '\0';
        if (strcmp(sp1 + 1, "/") == 0) {
            snprintf(buf, bufsz, "%s", line);
            found = true;
            break;
        }
    }
    free(content);
    return found;
}

/* 去掉字符串开头的空格（tune2fs 的属性值前面带一个空格） */
static void trim_leading_space(char *s)
{
    while (*s == ' ')
        memmove(s, s + 1, strlen(s));
}

static void collect_fsck(sb_t *out)
{
    bool required = false;
    char reason[256] = "";
    char reason_en[256] = "";
    char dev[256] = "";

    if (path_exists("/forcefsck")) {
        required = true;
        snprintf(reason, sizeof(reason), "根文件系统已被 /forcefsck 标记，下次启动强制检查");
        snprintf(reason_en, sizeof(reason_en),
                 "root filesystem is flagged by /forcefsck, forced check on next boot");
    }

    if (!required && root_source_device(dev, sizeof(dev)) && strncmp(dev, "/dev/", 5) == 0) {
        char *argv[] = { "tune2fs", "-l", dev, NULL };
        char *out_buf = NULL;
        int rc = run_cmd(argv, &out_buf, NULL, CMD_TIMEOUT_MS);
        if (rc == 0 && out_buf) {
            char *p = strstr(out_buf, "Filesystem state:");
            if (p) {
                char *nl = strchr(p, '\n');
                if (nl)
                    *nl = '\0';
                if (strstr(p, "not clean") != NULL) {
                    const char *state = strstr(p, ":") ? strstr(p, ":") + 1 : "not clean";
                    required = true;
                    snprintf(reason, sizeof(reason), "文件系统状态不是 clean（%s）", state);
                    snprintf(reason_en, sizeof(reason_en),
                             "filesystem state is not clean (%s)", state);
                    trim_leading_space(reason);
                    trim_leading_space(reason_en);
                }
            }
        }
        free(out_buf);
    }

    if (!required) {
        char *content = read_file("/var/run/reboot-required.pkgs", NULL);
        if (!content)
            content = read_file("/run/reboot-required.pkgs", NULL);
        if (content) {
            if (strstr(content, "fsck") != NULL || strstr(content, "e2fsprogs") != NULL) {
                required = true;
                snprintf(reason, sizeof(reason), "重启待处理包中包含文件系统检查相关组件");
                snprintf(reason_en, sizeof(reason_en),
                         "packages pending reboot include filesystem check components");
            }
            free(content);
        }
    }

    state_line_num(out, "fsck.required", required ? 1 : 0);
    state_line(out, "fsck.reason", reason);
    /* 英文横幅读这一份; 老状态文件没有这个键时 render 回退 fsck.reason */
    state_line(out, "fsck.reason_en", reason_en);
}

/* ---- 20-backup -------------------------------------------------- */

/* 从 "systemctl show" 的输出里取某个属性。 */
static bool systemctl_prop(const char *buf, const char *prop, char *dst, size_t dstsz)
{
    const char *p;
    size_t plen = strlen(prop);

    if (!buf)
        return false;
    p = buf;
    while (*p) {
        if (strncmp(p, prop, plen) == 0 && p[plen] == '=') {
            const char *v = p + plen + 1;
            const char *e = strchr(v, '\n');
            size_t n = e ? (size_t)(e - v) : strlen(v);
            if (n >= dstsz)
                n = dstsz - 1;
            memcpy(dst, v, n);
            dst[n] = '\0';
            return true;
        }
        p = strchr(p, '\n');
        if (!p)
            break;
        p++;
    }
    return false;
}

static void collect_backup(sb_t *out)
{
    char *svc = NULL, *tmr = NULL;
    char load_state[64] = "", result[64] = "", exec_status[64] = "", ts[128] = "";
    char active_state[64] = "";
    int64_t last_epoch = 0;
    int64_t last_ok_epoch = 0;
    const char *state = "missing";
    char detail[512] = "";
    bool present = false;
    bool timer_present = false;
    int rc_svc = -1, rc_tmr = -1;

    {
        char *argv[] = { "systemctl", "show", "backup.service",
                         "-p", "LoadState", "-p", "Result", "-p", "ExecMainStatus",
                         "-p", "ExecMainExitTimestamp", NULL };
        rc_svc = run_cmd(argv, &svc, NULL, CMD_TIMEOUT_MS);
    }
    {
        char *argv[] = { "systemctl", "show", "backup.timer",
                         "-p", "LoadState", "-p", "ActiveState", NULL };
        rc_tmr = run_cmd(argv, &tmr, NULL, CMD_TIMEOUT_MS);
    }

    if (svc) {
        (void)systemctl_prop(svc, "LoadState", load_state, sizeof(load_state));
        (void)systemctl_prop(svc, "Result", result, sizeof(result));
        (void)systemctl_prop(svc, "ExecMainStatus", exec_status, sizeof(exec_status));
        (void)systemctl_prop(svc, "ExecMainExitTimestamp", ts, sizeof(ts));
    }
    if (tmr) {
        char tload[64] = "";
        (void)systemctl_prop(tmr, "LoadState", tload, sizeof(tload));
        (void)systemctl_prop(tmr, "ActiveState", active_state, sizeof(active_state));
        if (rc_tmr == 0 && tload[0] != '\0' && strcmp(tload, "not-found") != 0)
            timer_present = true;
    }

    /*
     * 只有 systemctl 真的答上来了才算「本机有备份单元」。
     * 查询失败（macOS 没有 systemd、精简容器没有 systemctl、D-Bus 挂了）时
     * load_state 是空串，旧逻辑会把它当成 present，渲染出
     * 「备份定时器从未成功执行 · 数据可能未被保护」的假告警 —— 真机实测踩到过。
     */
    present = (rc_svc == 0 && load_state[0] != '\0' && strcmp(load_state, "not-found") != 0)
              || timer_present;

    if (present && ts[0] != '\0')
        last_epoch = parse_local_datetime(ts);

    if (present && strcmp(result, "success") == 0 && strcmp(exec_status, "0") == 0) {
        last_ok_epoch = last_epoch;
        if (last_ok_epoch > 0) {
            int64_t age_h = ((int64_t)time(NULL) - last_ok_epoch) / 3600;
            if (age_h >= BACKUP_STALE_HOURS)
                state = "stale";
            else
                state = "ok";
        } else {
            state = "missing";
        }
    } else if (present && last_epoch > 0) {
        state = "failed";
    } else if (present) {
        state = "missing";
    }

    /* 失败时抓取最近的日志行作为原因。 */
    if (strcmp(state, "failed") == 0 || strcmp(state, "missing") == 0) {
        char *argv[] = { "journalctl", "-u", "backup.service", "-n", "5",
                         "--no-pager", "-o", "cat", NULL };
        char *log = NULL;
        if (run_cmd(argv, &log, NULL, CMD_TIMEOUT_MS) == 0 && log) {
            char *line = strchr(log, '\n');
            if (line)
                *line = '\0';
            if (log[0] != '\0') {
                sb_t clean;
                sb_init(&clean);
                sanitize_text(log, &clean);
                if (clean.data)
                    snprintf(detail, sizeof(detail), "%s", clean.data);
                sb_free(&clean);
            }
        }
        free(log);
    }

    free(svc);
    free(tmr);

    state_line_num(out, "backup.present", present ? 1 : 0);
    state_line(out, "backup.state", state);
    state_line_num(out, "backup.last_epoch", (long)last_epoch);
    state_line_num(out, "backup.last_ok_epoch", (long)last_ok_epoch);
    state_line(out, "backup.detail", detail);
    state_line(out, "backup.active_state", active_state);
}

/* ---- 21-disk ---------------------------------------------------- */

typedef struct {
    int64_t epoch;
    long    pct;
} sample_t;

static void collect_disk(sb_t *out)
{
    struct statvfs vfs;
    long pct = 0;
    long total_kb = 0;
    int64_t now = (int64_t)time(NULL);
    char *content = NULL;
    sample_t *samples = NULL;
    size_t nsamples = 0, cap = 0;
    long delta30 = 0;
    long weeks = -1;
    long prev_pct = -1;
    long history_days = 0;
    char *line, *save = NULL;
    int fd;
    FILE *fp;

    if (statvfs("/", &vfs) == 0 && vfs.f_blocks > 0) {
        unsigned long used = vfs.f_blocks - vfs.f_bfree;
        unsigned long avail = vfs.f_bavail;
        unsigned long denom = used + avail;
        if (denom > 0)
            pct = (long)((used * 100UL) / denom);
        if (pct > 100)
            pct = 100;
        total_kb = (long)((vfs.f_blocks - vfs.f_bfree) * (vfs.f_frsize / 1024));
    }

    /* 追加历史样本 */
    if (mkdir_p(VAR_DIR, 0755)) {
        fd = open(DISK_LOG_FILE, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (fd >= 0) {
            char rec[64];
            int n = snprintf(rec, sizeof(rec), "%lld,%ld\n", (long long)now, pct);
            if (n > 0)
                (void)!write(fd, rec, (size_t)n);
            close(fd);
        }
        /* 超过上限时裁剪，只保留最近的样本 */
        content = read_file(DISK_LOG_FILE, NULL);
        if (content) {
            long lines = 0;
            for (line = strtok_r(content, "\n", &save); line; line = strtok_r(NULL, "\n", &save))
                lines++;
            if (lines > DISK_LOG_MAX_LINES) {
                char tmp[PATH_MAX];
                snprintf(tmp, sizeof(tmp), "%s.tmp", DISK_LOG_FILE);
                fp = fopen(tmp, "w");
                if (fp) {
                    int skip = (int)(lines - DISK_LOG_MAX_LINES);
                    content = read_file(DISK_LOG_FILE, NULL);
                    if (content) {
                        char *l2, *s2 = NULL;
                        for (l2 = strtok_r(content, "\n", &s2); l2; l2 = strtok_r(NULL, "\n", &s2)) {
                            if (skip > 0) {
                                skip--;
                                continue;
                            }
                            fprintf(fp, "%s\n", l2);
                        }
                        free(content);
                    }
                    fflush(fp);
                    (void)fsync(fileno(fp));
                    fclose(fp);
                    (void)rename(tmp, DISK_LOG_FILE);
                }
                content = NULL;
            }
        }
    }

    /* 读取历史并计算趋势 */
    content = read_file(DISK_LOG_FILE, NULL);
    if (content) {
        for (line = strtok_r(content, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            char *comma = strchr(line, ',');
            char *end = NULL;
            int64_t ep;
            long p;

            if (!comma)
                continue;
            ep = (int64_t)strtoll(line, &end, 10);
            if (end != comma)
                continue;
            p = strtol(comma + 1, &end, 10);
            if (end == comma + 1)
                continue;
            if (nsamples == cap) {
                size_t ncap = cap ? cap * 2 : 256;
                sample_t *ns = realloc(samples, ncap * sizeof(*ns));
                if (!ns)
                    break;
                samples = ns;
                cap = ncap;
            }
            samples[nsamples].epoch = ep;
            samples[nsamples].pct = p;
            nsamples++;
        }
        free(content);
    }

    if (nsamples > 0) {
        int64_t target = now - (int64_t)DISK_WINDOW_DAYS * 86400;
        size_t i, chosen = 0;
        bool found = false;

        for (i = 0; i < nsamples; i++) {
            if (samples[i].epoch <= target) {
                if (!found || samples[i].epoch > samples[chosen].epoch) {
                    chosen = i;
                    found = true;
                }
            }
        }
        if (!found) {
            /* 没有满 30 天的样本：用最早的一条 */
            for (i = 1; i < nsamples; i++) {
                if (samples[i].epoch < samples[chosen].epoch)
                    chosen = i;
            }
        }
        prev_pct = samples[chosen].pct;
        delta30 = pct - prev_pct;
        history_days = (long)((now - samples[chosen].epoch) / 86400);
        if (history_days < 1)
            history_days = 1;
        if (delta30 > 0) {
            double per_week = (double)delta30 * 7.0 / (double)history_days;
            double w = (double)(100 - pct) / per_week;
            weeks = (w < 0) ? 0 : (long)(w + 0.5);
        } else {
            weeks = -1;
        }
    }
    free(samples);

    state_line_num(out, "disk.usage_pct", pct);
    state_line_num(out, "disk.prev_pct", prev_pct);
    state_line_num(out, "disk.delta30", delta30);
    state_line_num(out, "disk.weeks", weeks);
    state_line_num(out, "disk.history_days", history_days);
    state_line_num(out, "disk.samples", (long)nsamples);
    state_line_num(out, "disk.total_kb", total_kb);
}

/* ---- 30-failed-units -------------------------------------------- */

static void collect_failed_units(sb_t *out)
{
    char *argv[] = { "systemctl", "--failed", "--no-legend", "--plain", "--no-pager", NULL };
    char *buf = NULL;
    char *line, *save = NULL;
    long count = 0;
    sb_t list;
    size_t listed = 0;

    sb_init(&list);
    if (run_cmd(argv, &buf, NULL, CMD_TIMEOUT_MS) == 0 && buf) {
        for (line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            char *sp = line;
            char *name;
            while (*sp == ' ' || *sp == '\t')
                sp++;
            if (*sp == '\0')
                continue;
            name = sp;
            while (*sp && *sp != ' ' && *sp != '\t')
                sp++;
            if (*sp)
                *sp = '\0';
            count++;
            if (listed < 10) {
                sb_t one;
                sb_init(&one);
                sanitize_text(name, &one);
                if (list.len > 0)
                    (void)sb_puts(&list, ", ");
                (void)sb_puts(&list, one.data ? one.data : "");
                listed++;
                sb_free(&one);
            }
        }
    }
    free(buf);

    state_line_num(out, "failed.count", count);
    state_line(out, "failed.units", list.data ? list.data : "");
    sb_free(&list);
}

/* ---- 31-cert-expiry --------------------------------------------- */

static void collect_certs(sb_t *out)
{
    DIR *d;
    struct dirent *de;
    int64_t now = (int64_t)time(NULL);
    long count = 0;

    d = opendir("/etc/letsencrypt/live");
    if (!d) {
        state_line_num(out, "cert.count", 0);
        return;
    }
    while ((de = readdir(d)) != NULL) {
        char path[PATH_MAX];
        char *argv[] = { "openssl", "x509", "-enddate", "-noout", "-in", path, NULL };
        char *buf = NULL;
        int64_t expiry;
        long days;

        if (de->d_name[0] == '.')
            continue;
        if (snprintf(path, sizeof(path), "/etc/letsencrypt/live/%s/cert.pem", de->d_name) >= (int)sizeof(path))
            continue;
        if (!path_exists(path))
            continue;
        if (run_cmd(argv, &buf, NULL, CMD_TIMEOUT_MS) != 0 || !buf) {
            free(buf);
            continue;
        }
        {
            const char *p = strstr(buf, "notAfter=");
            if (!p) {
                free(buf);
                continue;
            }
            p += 9;
            expiry = parse_utc_datetime(p);
        }
        free(buf);
        if (expiry <= 0)
            continue;
        days = (long)((expiry - now) / 86400);
        if (days < CERT_WARN_DAYS) {
            sb_t key;
            sb_init(&key);
            sb_printf(&key, "cert.item.%s", de->d_name);
            state_line_num(out, key.data ? key.data : "cert.item", days);
            sb_free(&key);
            count++;
        }
    }
    closedir(d);
    state_line_num(out, "cert.count", count);
}

/* ---- 40-updates ------------------------------------------------- */

#ifdef __APPLE__
/* softwareupdate -l 要走网络，实测十几秒；给足超时，采集本来就是慢路径。 */
#define SW_UPDATE_TIMEOUT_MS 120000
#define BREW_TIMEOUT_MS      240000

/* ASCII 大小写不敏感的子串查找（不依赖 strcasestr 的可见性）。 */
static bool contains_ci(const char *hay, const char *needle)
{
    size_t nlen = strlen(needle);
    size_t i;

    if (nlen == 0)
        return true;
    for (i = 0; hay[i] != '\0'; i++) {
        size_t j;
        for (j = 0; j < nlen; j++) {
            char a = hay[i + j], b = needle[j];
            if (a == '\0')
                return false;
            if (a >= 'A' && a <= 'Z')
                a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z')
                b = (char)(b - 'A' + 'a');
            if (a != b)
                break;
        }
        if (j == nlen)
            return true;
    }
    return false;
}

static void collect_updates(sb_t *out)
{
    long total = 0, security = 0, brew_outdated = 0;
    char *buf = NULL;
    char *argv[] = { "softwareupdate", "-l", NULL };

    /*
     * 输出形如：
     *   Software Update found the following new or updated software:
     *   * Label: macOS Catalina Security Update 2026-001-10.15.8
     *        Title: ..., Recommended: YES, Action: restart,
     * 没有更新时是 "No new software available."。
     */
    if (run_cmd(argv, &buf, NULL, SW_UPDATE_TIMEOUT_MS) == 0 && buf) {
        char *line, *save = NULL;
        for (line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            while (*line == ' ' || *line == '\t')
                line++;
            if (strncmp(line, "* Label:", 8) != 0)
                continue;
            total++;
            if (contains_ci(line, "security"))
                security++;
        }
    }
    free(buf);

    /*
     * brew outdated 要拉 JSON API（真机实测 80s+），默认不采；
     * 需要时设 MOTD_NOTICE_BREW=1。只认「单个包名」行，滤掉 brew 的进度/警告噪声。
     */
    {
        const char *want = getenv("MOTD_NOTICE_BREW");
        if (want && want[0] == '1') {
            char *b2 = NULL;
            char *argv2[] = { "env", "HOMEBREW_NO_AUTO_UPDATE=1", "brew", "outdated", "--quiet", NULL };
            if (run_cmd(argv2, &b2, NULL, BREW_TIMEOUT_MS) == 0 && b2) {
                char *line, *save = NULL;
                for (line = strtok_r(b2, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
                    if (line[0] == '\0' || strchr(line, ' ') != NULL || strchr(line, '\t') != NULL)
                        continue;
                    brew_outdated++;
                }
            }
            free(b2);
        }
    }

    state_line_num(out, "updates.total", total + brew_outdated);
    state_line_num(out, "updates.security", security);
    state_line_num(out, "updates.esm", 0);
    state_line_num(out, "updates.brew", brew_outdated);
}
#else
static void collect_updates(sb_t *out)
{
    char *content = read_file("/var/lib/update-notifier/updates-available", NULL);
    long total = 0, security = 0, esm = 0;
    char *line, *save = NULL;

    if (content) {
        for (line = strtok_r(content, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            const char *p = line;
            const char *semi;

            while (*p == ' ' || *p == '\t')
                p++;
            if (*p == '\0')
                continue;
            semi = strchr(p, ';');
            if (semi && semi != p) {
                total++;
                if (strstr(p, "-security") != NULL || strstr(p, "/security") != NULL ||
                    strstr(p, "security") != NULL)
                    security++;
            }
        }
        free(content);
    }

    if (total == 0) {
        /* 摘要格式："N updates can be applied immediately." */
        content = read_file("/var/lib/update-notifier/updates-available", NULL);
        if (content) {
            char *p = strstr(content, "updates can be applied immediately");
            if (p) {
                long n = strtol(p, NULL, 10);
                /* 回退到行首数字 */
                char *q = p;
                while (q > content && q[-1] != '\n')
                    q--;
                n = strtol(q, NULL, 10);
                total = (n > 0) ? n : 0;
            }
            p = strstr(content, "additional security updates");
            if (p) {
                char *q = p;
                while (q > content && q[-1] != '\n')
                    q--;
                esm = strtol(q, NULL, 10);
                if (esm < 0)
                    esm = 0;
            }
            free(content);
        }
    }

    state_line_num(out, "updates.total", total);
    state_line_num(out, "updates.security", security);
    state_line_num(out, "updates.esm", esm);
}

#endif /* __APPLE__ */

/* ---- 41-ssh-fail ------------------------------------------------ */

static long parse_after_colon(const char *buf, const char *key)
{
    const char *p = buf;
    size_t klen = strlen(key);

    if (!buf)
        return -1;
    while (*p) {
        if (strncmp(p, key, klen) == 0) {
            const char *v = p + klen;
            while (*v == ' ' || *v == '\t' || *v == ':')
                v++;
            return strtol(v, NULL, 10);
        }
        p = strchr(p, '\n');
        if (!p)
            break;
        p++;
    }
    return -1;
}

static void collect_ssh_fail(sb_t *out)
{
    long count = 0;
    long banned = 0;
    long total_banned = 0;
    bool have_f2b = false;
    size_t i;
    static const char *units[] = { "ssh", "sshd", NULL };

    for (i = 0; units[i]; i++) {
        char *argv[] = { "journalctl", "-u", (char *)units[i], "--since", "-24h",
                         "--no-pager", "-o", "cat", NULL };
        char *buf = NULL;
        if (run_cmd(argv, &buf, NULL, CMD_TIMEOUT_MS) == 0 && buf)
            count += count_occurrences(buf, "Failed password");
        free(buf);
    }

    {
        char *argv[] = { "fail2ban-client", "status", "sshd", NULL };
        char *buf = NULL;
        if (run_cmd(argv, &buf, NULL, CMD_TIMEOUT_MS) == 0 && buf) {
            long cur = parse_after_colon(buf, "Currently banned");
            long tot = parse_after_colon(buf, "Total banned");
            have_f2b = true;
            banned = (cur > 0) ? cur : 0;
            total_banned = (tot > 0) ? tot : 0;
        }
        free(buf);
    }

    state_line_num(out, "sshfail.count", count);
    state_line_num(out, "sshfail.banned", banned);
    state_line_num(out, "sshfail.total_banned", total_banned);
    state_line_num(out, "sshfail.fail2ban", have_f2b ? 1 : 0);
}

/* ---- 42-lastlog ------------------------------------------------- */

/* 判断字符串是否为已知 IP（用于决定是否脱敏显示）。 */
static bool looks_like_ipv4(const char *s)
{
    int parts = 0;
    const char *p = s;

    while (*p) {
        int digits = 0;
        while (*p >= '0' && *p <= '9') {
            p++;
            digits++;
        }
        if (digits == 0 || digits > 3)
            return false;
        parts++;
        if (*p == '.') {
            p++;
            continue;
        }
        break;
    }
    return parts == 4 && *p == '\0';
}

/* 掩码：192.168.142.1 -> 192.168.142.x */
static void mask_ip(const char *ip, char *buf, size_t bufsz)
{
    const char *last_dot = strrchr(ip, '.');

    if (ip[0] == '\0') {
        bfmt(buf, bufsz, "未知", "unknown");
        return;
    }
    if (looks_like_ipv4(ip) && last_dot) {
        size_t n = (size_t)(last_dot - ip);
        if (n + 2 < bufsz) {
            memcpy(buf, ip, n);
            buf[n] = '\0';
            strncat(buf, ".x", bufsz - strlen(buf) - 1);
            return;
        }
    }
    if (strchr(ip, ':') != NULL) {
        /* IPv6：只保留前 3 组 */
        int groups = 0;
        const char *p = ip;
        size_t out = 0;
        while (*p && out + 1 < bufsz) {
            buf[out++] = *p;
            if (*p == ':') {
                groups++;
                if (groups == 3) {
                    buf[out++] = 'x';
                    break;
                }
            }
            p++;
        }
        buf[out] = '\0';
        return;
    }
    snprintf(buf, bufsz, "%s", ip);
}

/* 记录并比对登录来源：写 seen-ips，返回是否新来源与已见来源数量。 */
static void track_seen_ip(const char *host, bool *new_ip, long *seen_count)
{
    char *seen;
    bool found = false;
    long count = 0;

    *new_ip = false;
    *seen_count = 0;
    if (!host || host[0] == '\0')
        return;

    seen = read_file(SEEN_IPS_FILE, NULL);
    if (seen) {
        char *line, *save = NULL;
        for (line = strtok_r(seen, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            count++;
            if (strcmp(line, host) == 0)
                found = true;
        }
        free(seen);
    }
    *seen_count = count;

    if (!found) {
        *new_ip = true;
        if (mkdir_p(VAR_DIR, 0755)) {
            int fd = open(SEEN_IPS_FILE, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
            if (fd >= 0) {
                char rec[300];
                int n = snprintf(rec, sizeof(rec), "%s\n", host);
                if (n > 0)
                    (void)!write(fd, rec, (size_t)n);
                close(fd);
            }
        }
    }
}

#ifdef __APPLE__
/*
 * 解析 last 的 "Sat Dec 19 18:54"（没有年份）→ epoch。
 * 年份先取今年；算出来比现在还晚（跨年日志）就回退一年。
 */
static int64_t parse_last_datetime(const char *s, time_t now)
{
    struct tm tm, cur;
    time_t t;

    memset(&tm, 0, sizeof(tm));
    tm.tm_isdst = -1;
    if (strptime(s, "%a %b %d %H:%M", &tm) == NULL)
        return -1;
    if (localtime_r(&now, &cur) == NULL)
        return -1;
    tm.tm_year = cur.tm_year;
    t = mktime(&tm);
    if (t == (time_t)-1)
        return -1;
    if ((int64_t)t > (int64_t)now + 86400) {
        tm.tm_year -= 1;
        t = mktime(&tm);
        if (t == (time_t)-1)
            return -1;
    }
    return (int64_t)t;
}

static void collect_lastlog(sb_t *out)
{
    char *argv[] = { "last", NULL };
    char *buf = NULL;
    int64_t last = 0;
    char host[256] = "";
    char user[64] = "";
    bool new_ip = false;
    long seen_count = 0;
    long lines = 0;

    /*
     * macOS 没有 /var/log/wtmp，utmpx 里的 ut_host 也全是空的（真机实测），
     * 只有 `last` 的文本输出带来源地址，所以解析它。
     * 行格式：<user> <tty> [host] <周> <月> <日> <HH:MM> ...
     * 只认带 host 的行 —— 与 Linux 版「只统计远程登录」的口径一致。
     */
    if (run_cmd(argv, &buf, NULL, CMD_TIMEOUT_MS) == 0 && buf) {
        char *line, *save = NULL;

        for (line = strtok_r(buf, "\n", &save); line && lines < 400;
             line = strtok_r(NULL, "\n", &save)) {
            char *tok[24];
            char *tsave = NULL, *t;
            char when[128];
            size_t ntok = 0, i;

            lines++;
            for (t = strtok_r(line, " \t", &tsave); t && ntok < 24; t = strtok_r(NULL, " \t", &tsave))
                tok[ntok++] = t;
            if (ntok < 4)
                continue;

            /* 找「周 月 日 时:分」起点：带 host 的行在第 4 个 token（i == 3）。 */
            for (i = 2; i + 3 < ntok; i++) {
                int64_t ep;

                snprintf(when, sizeof(when), "%s %s %s %s",
                         tok[i], tok[i + 1], tok[i + 2], tok[i + 3]);
                ep = parse_last_datetime(when, time(NULL));
                if (ep <= 0)
                    continue;
                if (i == 3 && ep > last) {
                    last = ep;
                    snprintf(user, sizeof(user), "%s", tok[0]);
                    snprintf(host, sizeof(host), "%s", tok[2]);
                }
                break;
            }
        }
    }
    free(buf);

    track_seen_ip(host, &new_ip, &seen_count);

    state_line_num(out, "lastlog.last_epoch", (long)last);
    state_line(out, "lastlog.last_user", user);
    state_line(out, "lastlog.last_ip", host);
    state_line_num(out, "lastlog.new_ip", new_ip ? 1 : 0);
    state_line_num(out, "lastlog.seen_count", seen_count);
}
#else
static void collect_lastlog(sb_t *out)
{
    FILE *fp;
    struct utmp rec;
    int64_t last = 0;
    char host[256] = "";
    char user[64] = "";
    bool new_ip = false;
    long seen_count = 0;

    fp = fopen("/var/log/wtmp", "rb");
    if (fp) {
        while (fread(&rec, sizeof(rec), 1, fp) == 1) {
            if (rec.ut_type != USER_PROCESS && rec.ut_type != 7)
                continue;
            if (rec.ut_host[0] == '\0')
                continue;
            if ((int64_t)rec.ut_tv.tv_sec > last) {
                last = (int64_t)rec.ut_tv.tv_sec;
                snprintf(host, sizeof(host), "%s", rec.ut_host);
                snprintf(user, sizeof(user), "%s", rec.ut_user);
            }
        }
        fclose(fp);
    }

    track_seen_ip(host, &new_ip, &seen_count);

    state_line_num(out, "lastlog.last_epoch", (long)last);
    state_line(out, "lastlog.last_user", user);
    state_line(out, "lastlog.last_ip", host);
    state_line_num(out, "lastlog.new_ip", new_ip ? 1 : 0);
    state_line_num(out, "lastlog.seen_count", seen_count);
}

#endif /* __APPLE__ */

/* ---- 50-git ----------------------------------------------------- */

static long git_unpushed_count(const char *dir)
{
    char *argv[] = { "git", "-c", "safe.directory=*", "-C", (char *)dir,
                     "log", "@{u}..HEAD", "--oneline", NULL };
    char *buf = NULL;
    long n = 0;
    char *line, *save = NULL;

    if (run_cmd(argv, &buf, NULL, CMD_TIMEOUT_MS) == 0 && buf) {
        for (line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            if (line[0] != '\0')
                n++;
        }
        free(buf);
        return n;
    }
    free(buf);

    /* 没有上游分支：退化为「所有本地分支中未推送的提交」 */
    {
        char *argv2[] = { "git", "-c", "safe.directory=*", "-C", (char *)dir,
                          "log", "--branches", "--not", "--remotes", "--oneline", NULL };
        buf = NULL;
        if (run_cmd(argv2, &buf, NULL, CMD_TIMEOUT_MS) == 0 && buf) {
            for (line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
                if (line[0] != '\0')
                    n++;
            }
        }
        free(buf);
    }
    return n;
}

#ifdef __APPLE__
/* macOS 上放仓库的常见容器目录（相对家目录）。 */
static const char *const DARWIN_REPO_CONTAINERS[] = {
    "Projects", "Developer", "src", "Code", NULL
};

/* ~/Desktop、~/Documents、~/Downloads 受 macOS TCC（隐私与安全性）保护。 */
static const char *const DARWIN_PROTECTED_CONTAINERS[] = {
    "Desktop", "Documents", "Downloads", NULL
};

static bool darwin_is_protected_container(const char *name)
{
    size_t i;

    for (i = 0; DARWIN_PROTECTED_CONTAINERS[i] != NULL; i++)
        if (strcmp(name, DARWIN_PROTECTED_CONTAINERS[i]) == 0)
            return true;
    return false;
}

/*
 * 要不要扫 TCC 保护目录（~/Desktop、~/Documents、~/Downloads）。
 *
 * 默认不扫。LaunchAgent 由 launchd 拉起、没有 GUI 会话，可执行文件一旦 open /
 * opendir 这些目录，macOS 会弹授权框并把进程挂住 —— 真机实测 collect 卡在 open()
 * 里十几分钟不返回（tccd 日志：kTCCServiceSystemPolicyAllFiles does not allow
 * prompting; returning denied）。
 *
 * 需要扫的时候：给 ~/.local/bin/motdctl 授予「完全磁盘访问权限」，再设
 * MOTD_NOTICE_GIT_PROTECTED=1（空或 0 = 不扫）。
 */
static bool darwin_scan_protected(void)
{
    const char *v = getenv("MOTD_NOTICE_GIT_PROTECTED");

    if (v == NULL || v[0] == '\0' || strcmp(v, "0") == 0)
        return false;
    return true;
}

/* 扫 <user>/<container>/<repo>/.git；口径与主循环一致（只统计有未推送提交的仓库）。 */
static void git_scan_container(const char *user, const char *container,
                               sb_t *out, long *repos, long *commits, int *checked)
{
    char dir[PATH_MAX];
    DIR *d;
    struct dirent *de;

    if (*checked >= GIT_MAX_REPOS)
        return;
    if (snprintf(dir, sizeof(dir), "%s/%s", user, container) >= (int)sizeof(dir))
        return;
    d = opendir(dir);
    if (!d)
        return;
    while ((de = readdir(d)) != NULL && *checked < GIT_MAX_REPOS) {
        char repo[PATH_MAX];
        char gitdir[PATH_MAX];
        long n;

        if (de->d_name[0] == '.')
            continue;
        if (snprintf(repo, sizeof(repo), "%s/%s", dir, de->d_name) >= (int)sizeof(repo))
            continue;
        if (snprintf(gitdir, sizeof(gitdir), "%s/.git", repo) >= (int)sizeof(gitdir))
            continue;
        if (!path_exists(gitdir))
            continue;
        n = git_unpushed_count(repo);
        (*checked)++;
        if (n > 0) {
            sb_t key;
            sb_init(&key);
            sb_printf(&key, "git.repo.%s", repo);
            state_line_num(out, key.data ? key.data : "git.repo", n);
            sb_free(&key);
            (*repos)++;
            *commits += n;
        }
    }
    closedir(d);
}
#endif /* __APPLE__ */

static void collect_git(sb_t *out)
{
    long repos = 0;
    long commits = 0;
    int checked = 0;
    char *users[64];
    size_t nusers = 0;
    size_t i;
    DIR *d;
#ifdef __APPLE__
    bool scan_protected = darwin_scan_protected();
#endif

    d = opendir(HOME_ROOT);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL && nusers < 64) {
            char path[PATH_MAX];
            if (de->d_name[0] == '.')
                continue;
            if (snprintf(path, sizeof(path), "%s/%s", HOME_ROOT, de->d_name) >= (int)sizeof(path))
                continue;
            users[nusers] = strdup(path);
            if (!users[nusers])
                break;
            nusers++;
        }
        closedir(d);
    }

    for (i = 0; i < nusers && checked < GIT_MAX_REPOS; i++) {
        DIR *ud = opendir(users[i]);
        struct dirent *de;

        if (!ud)
            continue;
        while ((de = readdir(ud)) != NULL && checked < GIT_MAX_REPOS) {
            char repo[PATH_MAX];
            char gitdir[PATH_MAX];
            long n;

            if (de->d_name[0] == '.')
                continue;
#ifdef __APPLE__
            /* TCC 保护目录默认不碰（见 darwin_scan_protected 的注释） */
            if (!scan_protected && darwin_is_protected_container(de->d_name))
                continue;
#endif
            if (snprintf(repo, sizeof(repo), "%s/%s", users[i], de->d_name) >= (int)sizeof(repo))
                continue;
            if (snprintf(gitdir, sizeof(gitdir), "%s/.git", repo) >= (int)sizeof(gitdir))
                continue;
            if (!path_exists(gitdir))
                continue;
            n = git_unpushed_count(repo);
            checked++;
            if (n > 0) {
                sb_t key;
                sb_init(&key);
                sb_printf(&key, "git.repo.%s", repo);
                state_line_num(out, key.data ? key.data : "git.repo", n);
                sb_free(&key);
                repos++;
                commits += n;
            }
        }
        closedir(ud);
    }
#ifdef __APPLE__
    /*
     * macOS 的仓库很少直接放在家目录根下，普遍在 ~/Projects、~/Developer 之类的
     * 容器目录里（真机实测 ~/Desktop/oh-my-sentinel-zsh 就扫不到）。
     * 只在 macOS 多看这一层，Linux 的扫描口径保持原样。
     * ~/Desktop、~/Documents、~/Downloads 受 TCC 保护，默认跳过（见
     * darwin_scan_protected），设 MOTD_NOTICE_GIT_PROTECTED=1 才扫。
     */
    for (i = 0; i < nusers && checked < GIT_MAX_REPOS; i++) {
        size_t c;
        for (c = 0; DARWIN_REPO_CONTAINERS[c] != NULL && checked < GIT_MAX_REPOS; c++)
            git_scan_container(users[i], DARWIN_REPO_CONTAINERS[c], out, &repos, &commits, &checked);
        if (scan_protected) {
            for (c = 0; DARWIN_PROTECTED_CONTAINERS[c] != NULL && checked < GIT_MAX_REPOS; c++)
                git_scan_container(users[i], DARWIN_PROTECTED_CONTAINERS[c], out, &repos, &commits, &checked);
        }
    }
#endif

    for (i = 0; i < nusers; i++)
        free(users[i]);

#ifndef __APPLE__
    /* /root 下的仓库（macOS 没有 /root） */
    if (checked < GIT_MAX_REPOS) {
        DIR *rd = opendir("/root");
        if (rd) {
            struct dirent *de;
            while ((de = readdir(rd)) != NULL && checked < GIT_MAX_REPOS) {
                char repo[PATH_MAX];
                char gitdir[PATH_MAX];
                long n;

                if (de->d_name[0] == '.')
                    continue;
                if (snprintf(repo, sizeof(repo), "/root/%s", de->d_name) >= (int)sizeof(repo))
                    continue;
                if (snprintf(gitdir, sizeof(gitdir), "%s/.git", repo) >= (int)sizeof(gitdir))
                    continue;
                if (!path_exists(gitdir))
                    continue;
                n = git_unpushed_count(repo);
                checked++;
                if (n > 0) {
                    sb_t key;
                    sb_init(&key);
                    sb_printf(&key, "git.repo.%s", repo);
                    state_line_num(out, key.data ? key.data : "git.repo", n);
                    sb_free(&key);
                    repos++;
                    commits += n;
                }
            }
            closedir(rd);
        }
    }
#endif /* !__APPLE__ */

    state_line_num(out, "git.repos", repos);
    state_line_num(out, "git.commits", commits);
    state_line_num(out, "git.scanned", checked);
}

/* ---- 51-cron --------------------------------------------------- */

static void collect_cron(sb_t *out)
{
    char *argv[] = { "systemctl", "list-timers", "--all", "--no-pager", "--no-legend", NULL };
    char *buf = NULL;
    char unit[256] = "";
    int64_t next = 0;
    char *line, *save = NULL;

    if (run_cmd(argv, &buf, NULL, CMD_TIMEOUT_MS) == 0 && buf) {
        /*
         * 输出列：NEXT(星期 日期 时间 时区) LEFT LAST PASSED UNIT ACTIVATES
         * 未激活的定时器 NEXT 为 "-"，必须逐行找第一条能解析出时间的记录。
         */
        for (line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            char *tok[64];
            size_t ntok = 0;
            char *tsave = NULL;
            char *t;
            char when[128];
            int64_t when_epoch;
            size_t i;
            char this_unit[256] = "";

            for (t = strtok_r(line, " \t", &tsave); t && ntok < 64; t = strtok_r(NULL, " \t", &tsave))
                tok[ntok++] = t;
            if (ntok < 4)
                continue;

            snprintf(when, sizeof(when), "%s %s %s", tok[0], tok[1], tok[2]);
            when_epoch = parse_local_datetime(when);

            for (i = 0; i < ntok; i++) {
                size_t l = strlen(tok[i]);
                if (l > 6 && strcmp(tok[i] + l - 6, ".timer") == 0) {
                    snprintf(this_unit, sizeof(this_unit), "%s", tok[i]);
                    break;
                }
            }
            if (this_unit[0] == '\0') {
                for (i = 0; i < ntok; i++) {
                    size_t l = strlen(tok[i]);
                    if (l > 8 && strcmp(tok[i] + l - 8, ".service") == 0) {
                        snprintf(this_unit, sizeof(this_unit), "%s", tok[i]);
                        break;
                    }
                }
            }

            if (when_epoch > 0) {
                next = when_epoch;
                snprintf(unit, sizeof(unit), "%s", this_unit);
                break;
            }
            if (unit[0] == '\0' && this_unit[0] != '\0')
                snprintf(unit, sizeof(unit), "%s", this_unit);
        }
    }
    free(buf);

    state_line(out, "cron.unit", unit);
    state_line_num(out, "cron.next_epoch", (long)next);
    state_line_num(out, "cron.left", (long)(next > 0 ? next - (int64_t)time(NULL) : 0));
}

/* ------------------------------------------------------------------ */
/* 待办列表解析                                                        */
/* ------------------------------------------------------------------ */

typedef struct {
    char *raw;      /* 原始行 */
    char *desc;     /* 解转义 + 清洗后的描述 */
    int   year, mon, day;
    int   prio;     /* 0=H 1=M 2=L */
    long  days;     /* 距今天数，负数表示逾期 */
    bool  valid;
    size_t off;     /* 该行在 todo.list 中的起始字节偏移 */
    size_t len;     /* 该行长度（不含行尾换行符） */
} todo_t;

/* 按未转义的 '|' 切分字段（保留反斜杠，稍后统一反转义）。 */
static size_t split_escaped(const char *line, char **fields, size_t maxfields)
{
    size_t n = 0;
    const char *p = line;
    const char *start = line;

    if (maxfields == 0)
        return 0;
    for (;;) {
        if (*p == '\\' && p[1] != '\0') {
            p += 2;
            continue;
        }
        if (*p == '|' || *p == '\0') {
            if (n + 1 < maxfields) {
                size_t len = (size_t)(p - start);
                char *f = malloc(len + 1);
                if (!f)
                    return n;
                memcpy(f, start, len);
                f[len] = '\0';
                fields[n++] = f;
            }
            if (*p == '\0')
                break;
            start = p + 1;
        }
        p++;
    }
    return n;
}

static void free_fields(char **fields, size_t n)
{
    size_t i;

    for (i = 0; i < n; i++)
        free(fields[i]);
}

static char *trim_dup(const char *s)
{
    const char *start = s;
    char *out;
    size_t n;

    while (*start == ' ' || *start == '\t')
        start++;
    n = strlen(start);
    while (n > 0 && (start[n - 1] == ' ' || start[n - 1] == '\t'))
        n--;
    out = malloc(n + 1);
    if (!out)
        return NULL;
    memcpy(out, start, n);
    out[n] = '\0';
    return out;
}

static bool valid_date(int y, int m, int d)
{
    static const int mdays[13] = { 0, 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    int lim;

    if (y < 1970 || y > 2999 || m < 1 || m > 12 || d < 1)
        return false;
    lim = mdays[m];
    if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0))
        lim = 29;
    return d <= lim;
}

/*
 * 优先级字段必须是「整个字段就是一个字母」：H/h、M/m、L/l。
 *
 * 旧实现只看首字符，于是描述只要以 h/m/l 开头（例如 "macOS 横幅联调"、"hello"）
 * 就会被当成优先级吃掉 —— 描述被吞掉不说，一旦剩下的字段全是「优先级」，
 * 描述缓冲区从未分配，后面 desc.data[end] = '\0' 直接写空指针（真机 ASan 实测 SIGSEGV）。
 */
static int prio_of(const char *s)
{
    if (s[0] == '\0' || s[1] != '\0')
        return -1;
    switch (s[0]) {
    case 'H': case 'h': return 0;
    case 'M': case 'm': return 1;
    case 'L': case 'l': return 2;
    default: return -1;
    }
}

/*
 * 解析一行待办。
 * 格式：YYYY-MM-DD | H|M|L | 描述
 * 优先级字段允许写成 H、M、L 或 H|M|L；描述中的竖线必须转义为 \|。
 */
static bool parse_todo_line(const char *line, todo_t *t)
{
    char *fields[64];
    size_t nf, i, idx;
    char *date_s = NULL;
    int y, m, d;

    memset(t, 0, sizeof(*t));
    t->raw = strdup(line);
    if (!t->raw)
        return false;

    nf = split_escaped(line, fields, 64);
    if (nf < 3) {
        free_fields(fields, nf);
        free(t->raw);
        t->raw = NULL;
        return false;
    }

    date_s = trim_dup(fields[0]);
    if (!date_s || sscanf(date_s, "%d-%d-%d", &y, &m, &d) != 3 || !valid_date(y, m, d)) {
        free(date_s);
        free_fields(fields, nf);
        free(t->raw);
        t->raw = NULL;
        return false;
    }
    free(date_s);
    t->year = y;
    t->mon = m;
    t->day = d;

    idx = 1;
    t->prio = -1;
    while (idx < nf) {
        char *f = trim_dup(fields[idx]);
        int p = f ? prio_of(f) : -1;
        free(f);
        if (p < 0)
            break;
        if (t->prio < 0)
            t->prio = p;
        idx++;
    }
    if (t->prio < 0) {
        free_fields(fields, nf);
        free(t->raw);
        t->raw = NULL;
        return false;
    }

    /* 剩余字段拼回描述 */
    {
        sb_t desc;
        sb_t clean;
        const char *base;

        sb_init(&desc);
        for (i = idx; i < nf; i++) {
            if (i > idx)
                (void)sb_puts(&desc, " | ");
            {
                sb_t one;
                sb_init(&one);
                unescape_field(fields[i], &one);
                (void)sb_puts(&desc, one.data ? one.data : "");
                sb_free(&one);
            }
        }

        /*
         * 描述可能一个字节都没有（日期后面全是优先级字段），此时 desc.data 仍是 NULL；
         * 旧代码无条件写 desc.data[end] = '\0'，等于往空指针写 —— 必须先判空。
         */
        sb_init(&clean);
        if (desc.data) {
            size_t begin = 0;
            size_t end = desc.len;

            while (begin < end && (desc.data[begin] == ' ' || desc.data[begin] == '\t'))
                begin++;
            while (end > begin && (desc.data[end - 1] == ' ' || desc.data[end - 1] == '\t'))
                end--;
            desc.data[end] = '\0';
            base = desc.data + begin;
        } else {
            base = "";
        }
        sanitize_text(base, &clean);
        t->desc = clean.data ? strdup(clean.data) : strdup("");
        sb_free(&clean);
        sb_free(&desc);
    }

    free_fields(fields, nf);
    if (!t->desc) {
        free(t->raw);
        t->raw = NULL;
        return false;
    }
    t->valid = true;
    return true;
}

/*
 * 解析待办文件的内容（不修改 content）。
 *
 * 每条有效记录都带回它在原文件中的字节偏移 off/len，
 * "done" 子命令据此精确删除对应行，不必重新拼装整份文件。
 * 空行与 # 开头的注释行被跳过（不计入损坏行数）。
 */
static todo_t *parse_todo_content(const char *content, size_t total,
                                  long *corrupt, long *total_lines, size_t *nvalid)
{
    todo_t *items = NULL;
    size_t n = 0, cap = 0;
    long bad = 0, lines = 0;
    size_t pos = 0;

    if (corrupt)
        *corrupt = 0;
    if (total_lines)
        *total_lines = 0;
    if (nvalid)
        *nvalid = 0;
    if (!content)
        return NULL;

    while (pos < total) {
        size_t start = pos;
        size_t len, tlen;
        char *line;

        while (pos < total && content[pos] != '\n')
            pos++;
        len = pos - start;
        if (pos < total)
            pos++;    /* 跳过行尾换行符 */

        lines++;

        /* 行尾的 \r 和空白不参与解析，但长度 len 保留原样，便于精确删除 */
        tlen = len;
        while (tlen > 0 && (content[start + tlen - 1] == '\r' ||
                           content[start + tlen - 1] == ' ' ||
                           content[start + tlen - 1] == '\t'))
            tlen--;

        line = malloc(tlen + 1);
        if (!line)
            break;
        memcpy(line, content + start, tlen);
        line[tlen] = '\0';

        if (tlen == 0 || line[0] == '#') {
            free(line);
            continue;
        }

        if (n == cap) {
            size_t ncap = cap ? cap * 2 : 16;
            todo_t *ni = realloc(items, ncap * sizeof(*ni));
            if (!ni) {
                free(line);
                break;
            }
            items = ni;
            cap = ncap;
        }
        if (!parse_todo_line(line, &items[n])) {
            bad++;
            free(line);
            continue;
        }
        items[n].off = start;
        items[n].len = len;
        n++;
        free(line);
    }

    if (corrupt)
        *corrupt = bad;
    if (total_lines)
        *total_lines = lines;
    if (nvalid)
        *nvalid = n;
    if (n == 0) {
        free(items);
        return NULL;
    }
    return items;
}

/* 解析整个 todo.list，返回条目数组；损坏行数写入 corrupt，有效条目数写入 nvalid。 */
static todo_t *parse_todo_file(long *corrupt, long *total_lines, size_t *nvalid)
{
    size_t total = 0;
    char *content = read_file(TODO_FILE, &total);
    todo_t *items;

    if (!content)
        return NULL;
    items = parse_todo_content(content, total, corrupt, total_lines, nvalid);
    free(content);
    return items;
}

/* 距今天数（正数=还有几天，负数=逾期）。 */
static long days_until(int y, int m, int d, time_t now)
{
    struct tm t;
    time_t today;

    memset(&t, 0, sizeof(t));
    t.tm_year = y - 1900;
    t.tm_mon = m - 1;
    t.tm_mday = d;
    t.tm_isdst = -1;
    today = mktime(&t);
    if (today == (time_t)-1)
        return 0;
    return (long)((today - now) / 86400);
}

static int todo_cmp(const void *a, const void *b)
{
    const todo_t *x = a, *y = b;
    int c;

    if (x->days != y->days)
        return (x->days < y->days) ? -1 : 1;
    if (x->prio != y->prio)
        return (x->prio < y->prio) ? -1 : 1;
    c = strcmp(x->desc, y->desc);
    if (c != 0)
        return c;
    /* 描述相同的条目按文件顺序排，保证 list / 横幅 / done 的序号完全一致 */
    if (x->off != y->off)
        return (x->off < y->off) ? -1 : 1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* 渲染层                                                              */
/* ------------------------------------------------------------------ */

typedef struct {
    char *prefix;        /* 可选：单独着色的前缀，例如 [逾期] */
    char *text;          /* 正文（未转义，输出时统一转义） */
    char *cmd;           /* 可选：可执行命令 */
    int   color;         /* 正文颜色 */
    int   prefix_color;  /* 前缀颜色 */
} item_t;

typedef struct {
    item_t *items;
    size_t  n;
    size_t  cap;
} items_t;

static void items_init(items_t *it)
{
    it->items = NULL;
    it->n = 0;
    it->cap = 0;
}

static void items_free(items_t *it)
{
    size_t i;

    for (i = 0; i < it->n; i++) {
        free(it->items[i].prefix);
        free(it->items[i].text);
        free(it->items[i].cmd);
    }
    free(it->items);
    items_init(it);
}

static void items_add(items_t *it, int color, int prefix_color,
                      const char *prefix, const char *text, const char *cmd)
{
    item_t *e;

    if (it->n == it->cap) {
        size_t ncap = it->cap ? it->cap * 2 : 8;
        item_t *ni = realloc(it->items, ncap * sizeof(*ni));
        if (!ni)
            return;
        it->items = ni;
        it->cap = ncap;
    }
    e = &it->items[it->n];
    memset(e, 0, sizeof(*e));
    e->color = color;
    e->prefix_color = prefix_color;
    e->prefix = prefix ? strdup(prefix) : NULL;
    e->text = strdup(text ? text : "");
    e->cmd = cmd ? strdup(cmd) : NULL;
    if (!e->text) {
        free(e->prefix);
        free(e->cmd);
        return;
    }
    it->n++;
}

static const char *color_seq(int color)
{
    switch (color) {
    case CLR_RED:   return C_RED;
    case CLR_AMBER: return C_AMBER;
    case CLR_GREEN: return C_GREEN;
    case CLR_DIM:   return C_DIM;
    default:        return NULL;
    }
}

/*
 * 是否输出颜色。
 *
 * 注意：pam_motd 生成 MOTD 时用的是 `env -i PATH=...`，环境变量被全部清空，
 * 所以在这条登录路径上 TERM 必然是空的。如果把"没有 TERM"当成"不支持颜色"，
 * 登录横幅就永远是无色的。因此：
 *   - NO_COLOR 非空        -> 关掉
 *   - TERM 明确等于 dumb   -> 关掉
 *   - TERM 为空（pam 路径）-> 按支持颜色处理
 */
static bool color_enabled(void)
{
    const char *no_color = getenv("NO_COLOR");
    const char *term = getenv("TERM");

    if (no_color && no_color[0] != '\0')
        return false;
    if (term && term[0] != '\0' && strcmp(term, "dumb") == 0)
        return false;
    return true;
}

/* ---- 第一梯队：需要处理 ------------------------------------------ */

static void build_critical(const store_t *st, items_t *out, time_t now)
{
    char buf[512];

    /* 1. 重启需求 */
    if (store_get_bool(st, "reboot.required")) {
        long days = store_get_long(st, "reboot.uptime_days", 0);
        const char *pkgs = store_get(st, "reboot.packages");

        if (days > 0)
            bfmt(buf, sizeof(buf), "内核已更新待重启 · 已运行 %ld 天",
                 "kernel updated, reboot pending · up %ld day(s)", days);
        else
            bfmt(buf, sizeof(buf), "内核已更新待重启 · 需要重启以加载新内核",
                 "kernel updated, reboot pending · reboot to load the new kernel");
        items_add(out, CLR_RED, CLR_NONE, NULL, buf, "sudo reboot");

        if (pkgs && *pkgs) {
            bfmt(buf, sizeof(buf), "待重启软件包 %s · 相关服务仍运行旧版本",
                 "packages pending reboot %s · services still run the old version", pkgs);
            items_add(out, CLR_RED, CLR_NONE, NULL, buf, "sudo apt-get upgrade");
        }
    }

    /* 2. 下次启动 fsck */
    if (store_get_bool(st, "fsck.required")) {
        const char *reason = store_get(st, "fsck.reason");
        if (g_blang == LANG_ENG) {
            const char *en = store_get(st, "fsck.reason_en");
            if (en && *en)
                reason = en;      /* 老状态文件没有这个键时回退中文原文 */
        }
        bfmt(buf, sizeof(buf), "根文件系统需要 fsck 检查 · %s",
             "root filesystem needs an fsck check · %s",
             (reason && *reason) ? reason
                                 : bt("文件系统未标记为 clean", "filesystem is not marked clean"));
        items_add(out, CLR_RED, CLR_NONE, NULL, buf, "sudo reboot");
    }

    /* 3. 备份状态 */
    {
        const char *bstate = store_get(st, "backup.state");
        const char *detail = store_get(st, "backup.detail");
        long last_epoch = store_get_long(st, "backup.last_epoch", 0);
        long last_ok = store_get_long(st, "backup.last_ok_epoch", 0);
        bool bpresent = store_get_bool(st, "backup.present");
        char when[32] = "";

        if (!bpresent) {
            /* 本机没有 backup 单元，不做打扰 */
        } else if (bstate && strcmp(bstate, "failed") == 0) {
            struct tm tm;
            time_t t = (time_t)last_epoch;
            if (t > 0 && localtime_r(&t, &tm))
                strftime(when, sizeof(when), "%m-%d", &tm);
            else
                bfmt(when, sizeof(when), "未知", "unknown");
            if (detail && *detail)
                bfmt(buf, sizeof(buf), "备份 %s 失败：%s · 备份链已中断",
                     "backup %s failed: %s · backup chain broken", when, detail);
            else
                bfmt(buf, sizeof(buf), "备份 %s 失败 · 备份链已中断",
                     "backup %s failed · backup chain broken", when);
            items_add(out, CLR_RED, CLR_NONE, NULL, buf, "systemctl status backup.timer");
        } else if (bstate && strcmp(bstate, "stale") == 0) {
            struct tm tm;
            time_t t = (time_t)last_ok;
            if (t > 0 && localtime_r(&t, &tm))
                strftime(when, sizeof(when), "%m-%d", &tm);
            else
                bfmt(when, sizeof(when), "未知", "unknown");
            bfmt(buf, sizeof(buf), "备份超过 %d 小时未成功 · 上次成功 %s",
                 "backup has not succeeded for over %d h · last success %s",
                 BACKUP_STALE_HOURS, when);
            items_add(out, CLR_AMBER, CLR_NONE, NULL, buf, "systemctl list-timers backup.timer");
        } else if (bstate && strcmp(bstate, "missing") == 0) {
            bfmt(buf, sizeof(buf), "备份定时器从未成功执行 · 数据可能未被保护",
                 "backup timer has never succeeded · data may be unprotected");
            items_add(out, CLR_AMBER, CLR_NONE, NULL, buf, "systemctl status backup.timer");
        }
    }

    /* 4. 失败的 systemd 单元 */
    {
        long count = store_get_long(st, "failed.count", 0);
        const char *units = store_get(st, "failed.units");

        if (count > 0) {
            if (units && *units)
                bfmt(buf, sizeof(buf), "%ld 个 systemd 单元失败：%s · 服务可能未按预期运行",
                     "%ld systemd unit(s) failed: %s · services may not run as expected",
                     count, units);
            else
                bfmt(buf, sizeof(buf), "%ld 个 systemd 单元失败 · 服务可能未按预期运行",
                     "%ld systemd unit(s) failed · services may not run as expected", count);
            items_add(out, CLR_RED, CLR_NONE, NULL, buf, "systemctl --failed");
        }
    }

    /* 5. 证书到期 */
    {
        size_t i;
        for (i = 0; i < st->n; i++) {
            const char *k = st->items[i].key;
            long days;
            const char *name;

            if (strncmp(k, "cert.item.", 10) != 0)
                continue;
            name = k + 10;
            days = strtol(st->items[i].value, NULL, 10);
            if (days < 0)
                bfmt(buf, sizeof(buf), "证书 %s 已过期 %ld 天 · HTTPS 访问将失败",
                     "certificate %s expired %ld day(s) ago · HTTPS will fail",
                     name, -days);
            else
                bfmt(buf, sizeof(buf), "证书 %s 将在 %ld 天后过期 · 过期后 HTTPS 不可用",
                     "certificate %s expires in %ld day(s) · HTTPS will be unavailable afterwards",
                     name, days);
            items_add(out, CLR_RED, CLR_NONE, NULL, buf, "sudo certbot renew");
        }
    }
    (void)now;
}

/* ---- 第二 / 三梯队：有变化 ---------------------------------------- */

static void build_changes(const store_t *st, items_t *out, time_t now)
{
    char buf[1024];

    /* 磁盘趋势 */
    {
        long pct = store_get_long(st, "disk.usage_pct", -1);
        long prev = store_get_long(st, "disk.prev_pct", -1);
        long delta = store_get_long(st, "disk.delta30", 0);
        long weeks = store_get_long(st, "disk.weeks", -1);

        if (pct >= 0 && (pct > 80 || (weeks >= 0 && weeks <= 12))) {
            if (prev >= 0) {
                if (weeks >= 0)
                    bfmt(buf, sizeof(buf),
                         "磁盘 /  %ld%% → %ld%% (+%ld%%/30天) · 预计 %ld 周写满",
                         "disk /  %ld%% → %ld%% (+%ld%%/30d) · full in about %ld week(s)",
                         prev, pct, delta, weeks);
                else
                    bfmt(buf, sizeof(buf),
                         "磁盘 /  %ld%% → %ld%% (+%ld%%/30天) · 增长平稳，暂不会写满",
                         "disk /  %ld%% → %ld%% (+%ld%%/30d) · growth is flat, no risk of filling up soon",
                         prev, pct, delta);
            } else {
                bfmt(buf, sizeof(buf), "磁盘 /  %ld%% · 历史样本不足，暂无法预测写满时间",
                     "disk /  %ld%% · not enough history to predict when it fills up", pct);
            }
            items_add(out, CLR_AMBER, CLR_NONE, NULL, buf, NULL);
        }
    }

    /* 待安装更新 */
    {
        long total = store_get_long(st, "updates.total", 0);
        long sec = store_get_long(st, "updates.security", 0);

        if (total > 0) {
            if (sec > 0) {
                bfmt(buf, sizeof(buf), "待安装更新 %ld 个（其中安全更新 %ld 个）· 存在已知漏洞",
                     "%ld update(s) pending (%ld security) · known vulnerabilities present",
                     total, sec);
                items_add(out, CLR_RED, CLR_NONE, NULL, buf, NULL);
            } else {
                bfmt(buf, sizeof(buf), "待安装更新 %ld 个", "%ld update(s) pending", total);
                items_add(out, CLR_NONE, CLR_NONE, NULL, buf, NULL);
            }
        }
    }

    /* 未推送提交 */
    {
        long commits = store_get_long(st, "git.commits", 0);
        if (commits > 0) {
            sb_t detail;
            size_t i;
            sb_init(&detail);
            for (i = 0; i < st->n && detail.len < 300; i++) {
                const char *k = st->items[i].key;
                const char *v = st->items[i].value;
                long n;
                const char *name;

                if (strncmp(k, "git.repo.", 9) != 0)
                    continue;
                name = k + 9;
                n = strtol(v, NULL, 10);
                if (detail.len > 0)
                    (void)sb_puts(&detail, bt("、", ", "));
                {
                    sb_t one;
                    sb_init(&one);
                    sanitize_text(name, &one);
                    sb_printf(&detail, "%s (+%ld)", one.data ? one.data : "", n);
                    sb_free(&one);
                }
            }
            bfmt(buf, sizeof(buf), "未推送提交 %ld 个 · %s", "%ld unpushed commit(s) · %s", commits,
                 detail.data ? detail.data : bt("存在未推送的提交", "there are unpushed commits"));
            sb_free(&detail);
            items_add(out, CLR_AMBER, CLR_NONE, NULL, buf, NULL);
        }
    }

    /* SSH 暴力破解 */
    {
        long fails = store_get_long(st, "sshfail.count", 0);
        long banned = store_get_long(st, "sshfail.banned", 0);
        bool f2b = store_get_bool(st, "sshfail.fail2ban");

        if (fails > SSH_FAIL_THRESHOLD) {
            if (f2b && banned > 0)
                bfmt(buf, sizeof(buf),
                     "SSH 暴力破解尝试 %ld 次（24 小时内）· fail2ban 已封禁 %ld 个地址",
                     "%ld SSH brute-force attempts (last 24 h) · fail2ban banned %ld address(es)",
                     fails, banned);
            else if (f2b)
                bfmt(buf, sizeof(buf),
                     "SSH 暴力破解尝试 %ld 次（24 小时内）· fail2ban 尚未封禁任何地址",
                     "%ld SSH brute-force attempts (last 24 h) · fail2ban has not banned any address",
                     fails);
            else
                bfmt(buf, sizeof(buf),
                     "SSH 暴力破解尝试 %ld 次（24 小时内）· 未启用 fail2ban",
                     "%ld SSH brute-force attempts (last 24 h) · fail2ban is not enabled", fails);
            items_add(out, CLR_RED, CLR_NONE, NULL, buf, NULL);
        }
    }

    /* 新登录来源 */
    if (store_get_bool(st, "lastlog.new_ip")) {
        const char *ip = store_get(st, "lastlog.last_ip");
        const char *user = store_get(st, "lastlog.last_user");
        char masked[128];

        mask_ip(ip ? ip : "", masked, sizeof(masked));
        if (user && *user)
            bfmt(buf, sizeof(buf), "检测到新登录来源 %s（用户 %s）· 与历史来源不同",
                 "new login source %s (user %s) · differs from previous sources", masked, user);
        else
            bfmt(buf, sizeof(buf), "检测到新登录来源 %s · 与历史来源不同",
                 "new login source %s · differs from previous sources", masked);
        items_add(out, CLR_AMBER, CLR_NONE, NULL, buf, NULL);
    }
    (void)now;
}

/* ---- 第三梯队：待办 ---------------------------------------------- */

static long build_todo(items_t *out, time_t now)
{
    long corrupt = 0, lines = 0;
    size_t nvalid = 0, i;
    todo_t *todos = parse_todo_file(&corrupt, &lines, &nvalid);
    char buf[512];

    if (!todos || nvalid == 0)
        return corrupt;

    for (i = 0; i < nvalid; i++) {
        todos[i].days = days_until(todos[i].year, todos[i].mon, todos[i].day, now);
    }
    qsort(todos, nvalid, sizeof(*todos), todo_cmp);

    for (i = 0; i < nvalid && i < TODO_MAX_SHOW; i++) {
        const char *marker;
        int mcolor;

        if (todos[i].days < 0) {
            marker = bt("[逾期] ", "[overdue] ");
            mcolor = CLR_RED;
        } else if (todos[i].days == 0) {
            marker = bt("[今天] ", "[today] ");
            mcolor = CLR_AMBER;
        } else if (todos[i].days <= 3) {
            marker = bt("[本周] ", "[this week] ");
            mcolor = CLR_AMBER;
        } else {
            marker = bt("[稍后] ", "[later] ");
            mcolor = CLR_DIM;
        }
        snprintf(buf, sizeof(buf), "%02d-%02d %s", todos[i].mon, todos[i].day, todos[i].desc);
        items_add(out, CLR_NONE, mcolor, marker, buf, NULL);
    }

    if (nvalid > TODO_MAX_SHOW) {
        bfmt(buf, sizeof(buf), "…还有 %zu 项", "...and %zu more", nvalid - TODO_MAX_SHOW);
        items_add(out, CLR_DIM, CLR_NONE, NULL, buf, NULL);
    }

    for (i = 0; i < nvalid; i++) {
        free(todos[i].raw);
        free(todos[i].desc);
    }
    free(todos);
    return corrupt;
}

/* ---- 区块（section）与折叠逻辑 ------------------------------------ */

typedef struct {
    const char *key;
    const char *title;
    int         color;
    items_t    *items;
    char        hash[65];
    bool        changed;
} section_t;

static void section_hash(const items_t *it, char out[65])
{
    sb_t b;
    size_t i;

    sb_init(&b);
    for (i = 0; i < it->n; i++) {
        if (it->items[i].prefix)
            (void)sb_puts(&b, it->items[i].prefix);
        (void)sb_puts(&b, it->items[i].text);
        if (it->items[i].cmd)
            (void)sb_puts(&b, it->items[i].cmd);
        (void)sb_putc(&b, '\n');
    }
    sha256_hex(b.data ? b.data : "", b.len, out);
    sb_free(&b);
}

static void put_prefix(sb_t *out, const item_t *e, bool color_on)
{
    const char *seq = color_on ? color_seq(e->prefix_color) : NULL;

    if (!e->prefix)
        return;
    if (seq)
        (void)sb_puts(out, seq);
    (void)sb_puts(out, e->prefix);
    if (seq)
        (void)sb_puts(out, C_RESET);
}

static void put_body(sb_t *out, const item_t *e, bool color_on)
{
    const char *seq = color_on ? color_seq(e->color) : NULL;
    sb_t esc;

    sb_init(&esc);
    escape_display(e->text ? e->text : "", &esc);
    if (seq)
        (void)sb_puts(out, seq);
    (void)sb_puts(out, esc.data ? esc.data : "");
    if (seq)
        (void)sb_puts(out, C_RESET);
    sb_free(&esc);
}

/*
 * 条目在终端上的实际占宽：先按渲染规则转义再量宽，
 * 否则 "含 | 与 <b>" 这类描述会因为多出的反斜杠把命令列挤歪。
 */
static int item_visible_width(const item_t *e)
{
    sb_t esc;
    int w;

    sb_init(&esc);
    escape_display(e->text ? e->text : "", &esc);
    w = u8_width(esc.data ? esc.data : "");
    sb_free(&esc);
    if (e->prefix)
        w += u8_width(e->prefix);
    return w;
}

/* 区块标题：▸ 需要处理 (2)，折叠时追加"· 与上次相同"。 */
static void print_heading(sb_t *out, const section_t *s, bool color_on, bool full)
{
    const char *seq = color_on ? color_seq(s->color) : NULL;

    if (seq)
        (void)sb_puts(out, seq);
    (void)sb_printf(out, "▸ %s (%zu)", s->title, s->items->n);
    if (seq)
        (void)sb_puts(out, C_RESET);
    if (!full) {
        if (color_on)
            (void)sb_puts(out, C_DIM);
        (void)sb_puts(out, bt(" · 与上次相同", " · same as last time"));
        if (color_on)
            (void)sb_puts(out, C_RESET);
    }
    (void)sb_putc(out, '\n');
}

/* 打印一个区块（full=完整列出；否则折叠成一行）。 */
static void print_section(sb_t *out, const section_t *s, bool color_on, bool full)
{
    size_t i;
    size_t col = 0;      /* 命令列的起始位置（相对行首） */
    size_t numw = 1;     /* 序号宽度 */
    size_t total = 0;    /* 带命令的条目数 */
    size_t num = 0;      /* 当前序号 */

    if (s->items->n == 0)
        return;

    print_heading(out, s, color_on, full);
    if (!full)
        return;

    for (i = 0; i < s->items->n; i++) {
        const item_t *e = &s->items->items[i];

        if (!e->cmd)
            continue;
        total++;
        {
            int w = item_visible_width(e);
            if ((size_t)w > col)
                col = (size_t)w;
        }
    }
    if (col > 0) {
        col += 2;
        if (col < 44)
            col = 44;
        if (col > 72)
            col = 72;
    }
    for (i = total; i >= 10; i /= 10)
        numw++;

    for (i = 0; i < s->items->n; i++) {
        const item_t *e = &s->items->items[i];
        bool numbered = (s->color == CLR_RED && e->cmd != NULL);

        (void)sb_puts(out, "  ");
        if (numbered) {
            /* 需要处理区：右对齐的序号，暗色 */
            num++;
            if (color_on)
                (void)sb_puts(out, C_DIM);
            (void)sb_printf(out, "%*zu. ", (int)numw, num);
            if (color_on)
                (void)sb_puts(out, C_RESET);
        } else if (!e->prefix) {
            /* 无序号无标签：用暗色圆点做标记 */
            if (color_on)
                (void)sb_puts(out, C_DIM);
            (void)sb_puts(out, "· ");
            if (color_on)
                (void)sb_puts(out, C_RESET);
        }

        put_prefix(out, e, color_on);
        put_body(out, e, color_on);

        if (e->cmd) {
            int w = item_visible_width(e);
            size_t pad = (col > (size_t)w) ? col - (size_t)w : 1;
            size_t k;

            for (k = 0; k < pad; k++)
                (void)sb_putc(out, ' ');
            if (color_on)
                (void)sb_puts(out, C_DIM);
            (void)sb_puts(out, "→ ");
            if (color_on)
                (void)sb_puts(out, C_RESET);
            (void)sb_puts(out, e->cmd);
        }
        (void)sb_putc(out, '\n');
    }
    (void)sb_putc(out, '\n');
}

/* 读取 last-seen 中的哈希值。 */
static void load_seen(const char *path, store_t *seen)
{
    char *content = read_file(path, NULL);
    char *line, *save = NULL;

    store_init(seen);
    if (!content)
        return;
    for (line = strtok_r(content, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *eq = strchr(line, '=');
        if (!eq || eq == line)
            continue;
        *eq = '\0';
        store_put(seen, line, eq + 1);
    }
    free(content);
}

/*
 * 渲染横幅。
 *
 * force == false : 正常模式（登录路径）。与 last-seen 比对，没变的区块折叠，
 *                  渲染后按需更新 last-seen —— 所以同一份内容只完整展开一次。
 * force == true  : show 子命令。所有有内容的区块一律展开，且完全不碰 last-seen，
 *                  纯只读查看，不会影响下次登录看到的折叠状态。
 */
static int cmd_render(bool force)
{
    store_t st, seen;
    items_t crit, chg, todo;
    section_t secs[3];
    time_t now = time(NULL);
    bool color = color_enabled();
    sb_t out, status;
    long corrupt = 0;
    size_t i;
    bool any_item = false, any_changed = false;
    char rendered_hash[65];

    store_load(&st, STATE_DIR);
    if (!force)
        load_seen(LAST_SEEN_FILE, &seen);
    else
        store_init(&seen);

    items_init(&crit);
    items_init(&chg);
    items_init(&todo);

    build_critical(&st, &crit, now);
    build_changes(&st, &chg, now);
    corrupt = build_todo(&todo, now);

    memset(secs, 0, sizeof(secs));
    secs[0].key = "critical"; secs[0].title = bt("需要处理", "Needs attention"); secs[0].color = CLR_RED;   secs[0].items = &crit;
    secs[1].key = "changes";  secs[1].title = bt("有变化", "Changes");        secs[1].color = CLR_AMBER; secs[1].items = &chg;
    secs[2].key = "todo";     secs[2].title = bt("待办", "Todo");            secs[2].color = CLR_NONE;  secs[2].items = &todo;

    for (i = 0; i < 3; i++) {
        const char *old;
        section_hash(secs[i].items, secs[i].hash);
        old = store_get(&seen, secs[i].key);
        if (force)
            secs[i].changed = secs[i].items->n > 0;
        else
            secs[i].changed = secs[i].items->n > 0 && (!old || strcmp(old, secs[i].hash) != 0);
        if (secs[i].items->n > 0) {
            any_item = true;
            if (secs[i].changed)
                any_changed = true;
        }
    }

    sb_init(&out);
    sb_init(&status);

    if (any_item && any_changed) {
        /*
         * 展开模式：先画一条暗色分隔线，把"系统信息"和"通知"分开，
         * 再逐个区块输出。折叠/空状态不画，保证空状态只有一行。
         */
        if (color)
            (void)sb_puts(&out, C_DIM);
        (void)sb_puts(&out, MOTD_RULE);
        if (color)
            (void)sb_puts(&out, C_RESET);
        (void)sb_putc(&out, '\n');

        for (i = 0; i < 3; i++) {
            if (secs[i].items->n == 0)
                continue;
            print_section(&out, &secs[i], color, secs[i].changed);
        }
    }

    /* 状态行：三种形态 —— 空、折叠、展开 */
    {
        const char *unit = store_get(&st, "cron.unit");
        long left = store_get_long(&st, "cron.left", 0);
        long last_epoch = store_get_long(&st, "lastlog.last_epoch", 0);
        const char *ip = store_get(&st, "lastlog.last_ip");
        char age[64], dur[64], masked[128];
        sb_t info;

        sb_init(&info);
        if (unit && *unit) {
            humanize_duration((int64_t)left, dur, sizeof(dur));
            (void)sb_printf_l(&info, "下次计划 %s %s", "next run %s %s", unit, dur);
        }
        if (last_epoch > 0) {
            humanize_age((int64_t)last_epoch, now, age, sizeof(age));
            if (info.len)
                (void)sb_puts(&info, " · ");
            (void)sb_printf_l(&info, "上次登录 %s", "last login %s", age);
        }
        if (ip && *ip) {
            mask_ip(ip, masked, sizeof(masked));
            if (info.len)
                (void)sb_puts(&info, " · ");
            (void)sb_printf(&info, "%s", masked);
        }
        if (corrupt > 0) {
            if (info.len)
                (void)sb_puts(&info, " · ");
            (void)sb_printf_l(&info, "todo.list 有 %ld 行格式损坏",
                              "%ld malformed line(s) in todo.list", corrupt);
        }

        if (!any_item) {
            /* 空状态：一行说明一切正常 */
            sb_puts(&status, bt("其余一切正常", "everything else is fine"));
            if (info.len)
                (void)sb_printf(&status, " · %s", info.data);
        } else if (!any_changed) {
            /* 全部折叠：只报数量，不重复罗列，并给出展开的入口 */
            sb_printf_l(&status, "自上次查看后无变化 · 需处理 %zu 项 · 待办 %zu 项",
                        "no changes since last view · %zu item(s) need attention · %zu todo(s)",
                        crit.n, todo.n);
            if (info.len)
                (void)sb_printf(&status, " · %s", info.data);
            /* 提示用暗色，跟前面的"事实"区分开 */
            (void)sb_puts(&status, " · ");
            if (color)
                (void)sb_puts(&status, C_DIM);
            (void)sb_puts(&status, PROG " show");
            if (color)
                (void)sb_puts(&status, C_RESET);
        } else {
            /* 展开：只补充"接下来该看什么" */
            if (info.len)
                sb_puts(&status, info.data);
            else
                sb_puts(&status, bt("其余一切正常", "everything else is fine"));
        }
        sb_free(&info);
    }

    {
        const char *seq = color ? C_GREEN : NULL;
        if (seq)
            (void)sb_puts(&out, seq);
        (void)sb_printf_l(&out, "（%s）", "(%s)", status.data ? status.data : "");
        if (seq)
            (void)sb_puts(&out, C_RESET);
        (void)sb_putc(&out, '\n');
    }

    sha256_hex(out.data ? out.data : "", out.len, rendered_hash);

    fwrite(out.data ? out.data : "", 1, out.len, stdout);
    fflush(stdout);

    /* 更新 last-seen：仅当区块哈希变化时才落盘，避免每次登录都写文件。
     * show 模式完全跳过 —— 查看不该消费掉「已看过」的状态。 */
    if (!force) {
        bool changed = false;
        for (i = 0; i < 3; i++) {
            const char *old = store_get(&seen, secs[i].key);
            if (!old || strcmp(old, secs[i].hash) != 0)
                changed = true;
        }
        if (changed) {
            sb_t ls;
            sb_init(&ls);
            sb_printf(&ls, "critical=%s\n", secs[0].hash);
            sb_printf(&ls, "changes=%s\n", secs[1].hash);
            sb_printf(&ls, "todo=%s\n", secs[2].hash);
            sb_printf(&ls, "rendered=%s\n", rendered_hash);
            sb_printf(&ls, "updated=%ld\n", (long)now);
            if (mkdir_p(VAR_DIR, 0755))
                (void)write_file_atomic(LAST_SEEN_FILE, ls.data ? ls.data : "", ls.len, 0644, 0, 0);
            sb_free(&ls);
        }
    }

    sb_free(&out);
    sb_free(&status);
    items_free(&crit);
    items_free(&chg);
    items_free(&todo);
    store_free(&seen);
    store_free(&st);
    return 0;
}

/* ------------------------------------------------------------------ */
/* 子命令实现                                                          */
/* ------------------------------------------------------------------ */

/* 取文件锁，避免并发写入。 */
/*
 * 取文件写锁。busy 非 NULL 时，区分「锁被别的进程占用」（EACCES/EAGAIN）与
 * 「根本打不开 / 其他错误」，前者置 *busy = true。
 */
static int lock_take_ex(const char *path, bool blocking, bool *busy)
{
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    struct flock fl;

    if (busy)
        *busy = false;
    if (fd < 0)
        return -1;
    memset(&fl, 0, sizeof(fl));
    fl.l_type = F_WRLCK;
    fl.l_whence = SEEK_SET;
    fl.l_start = 0;
    fl.l_len = 0;
    if (fcntl(fd, blocking ? F_SETLKW : F_SETLK, &fl) != 0) {
        if (busy && (errno == EACCES || errno == EAGAIN))
            *busy = true;
        close(fd);
        return -1;
    }
    return fd;
}

static int lock_take(const char *path, bool blocking)
{
    return lock_take_ex(path, blocking, NULL);
}

static void lock_release(int fd)
{
    if (fd >= 0) {
        struct flock fl;
        memset(&fl, 0, sizeof(fl));
        fl.l_type = F_UNLCK;
        fl.l_whence = SEEK_SET;
        (void)fcntl(fd, F_SETLK, &fl);
        close(fd);
    }
}

/*
 * 采集看门狗：任何一个采集器卡住（TCC 授权弹窗、失效的网络挂载、FIFO 等）都不该
 * 让 LaunchAgent / systemd 永远挂着。超时后静默退出（exit 0），下个间隔自动重试。
 * 默认 300 秒，可用 MOTD_NOTICE_COLLECT_TIMEOUT 覆盖（正整数秒，其余取值忽略）。
 */
static void collect_watchdog(int sig)
{
    static const char msg[] =
        "motdctl: collect timed out, aborting (will retry on the next interval)\n"
        "motdctl: 采集超时，已中止（下次间隔自动重试）\n";
    ssize_t n;

    (void)sig;
    n = write(STDERR_FILENO, msg, sizeof(msg) - 1);
    (void)n;
    _exit(0);
}

static void collect_arm_watchdog(void)
{
    const char *v = getenv("MOTD_NOTICE_COLLECT_TIMEOUT");
    long sec = 300;
    struct sigaction sa;

    if (v != NULL && v[0] != '\0') {
        char *end = NULL;
        long n = strtol(v, &end, 10);

        if (end != v && *end == '\0' && n > 0)
            sec = n;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = collect_watchdog;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; /* 不设 SA_RESTART：被信号打断的阻塞系统调用必须能退出 */
    (void)sigaction(SIGALRM, &sa, NULL);
    alarm((unsigned int)sec);
}

static int cmd_collect(void)
{
    int lockfd = -1;
    char lockpath[PATH_MAX];
    sb_t b;
    int64_t boot_time;

    collect_arm_watchdog();

    if (!mkdir_p(STATE_DIR, 0755)) {
        motdhelp_msg(stderr, PROG, "无法创建状态目录 %s: %s", "cannot create state directory %s: %s", STATE_DIR, strerror(errno));
        return 1;
    }
    snprintf(lockpath, sizeof(lockpath), "%s/.lock", STATE_DIR);
    /*
     * 采集锁最多等 10 秒（20 次 × 0.5 秒）。
     *
     * 旧实现是无限期阻塞（F_SETLKW）：只要另一个采集进程卡住，当前进程就永远挂着。
     * macOS 真机上实测踩到过 —— LaunchAgent 的 collect 与安装脚本里的 collect 并发，
     * 两个进程一起挂死。拿不到锁说明别人正在采，状态本来就是新的，直接跳过更安全；
     * 不是争用（打不开锁文件等）时沿用旧行为：警告后不带锁继续。
     */
    {
        bool busy = false;
        int tries;

        for (tries = 0; tries < 20; tries++) {
            lockfd = lock_take_ex(lockpath, false, &busy);
            if (lockfd >= 0 || !busy)
                break;
            {
                struct timespec ts;
                ts.tv_sec = 0;
                ts.tv_nsec = 500000000L; /* 0.5 秒 */
                (void)nanosleep(&ts, NULL);
            }
        }
        if (lockfd < 0 && busy) {
            motdhelp_msg(stderr, PROG,
                         "已有采集进程在运行（%s 被占用），本次跳过",
                         "another collect is running (%s is locked), skipping this run",
                         lockpath);
            return 0;
        }
    }
    if (lockfd < 0)
        motdhelp_msg(stderr, PROG, "警告：无法获取采集锁，可能与其他采集进程并发", "warning: cannot take the collect lock, possibly concurrent with another collect");

    boot_time = boot_time_epoch();

    sb_init(&b);
    collect_meta(&b);
    if (!write_state("00-meta", &b))
        motdhelp_msg(stderr, PROG, "警告：写入 00-meta 失败", "warning: failed to write 00-meta");
    sb_free(&b);

    sb_init(&b);
    collect_reboot(&b, boot_time);
    if (!write_state("10-reboot", &b))
        motdhelp_msg(stderr, PROG, "警告：写入 10-reboot 失败", "warning: failed to write 10-reboot");
    sb_free(&b);

    sb_init(&b);
    collect_fsck(&b);
    if (!write_state("11-fsck", &b))
        motdhelp_msg(stderr, PROG, "警告：写入 11-fsck 失败", "warning: failed to write 11-fsck");
    sb_free(&b);

    sb_init(&b);
    collect_backup(&b);
    if (!write_state("20-backup", &b))
        motdhelp_msg(stderr, PROG, "警告：写入 20-backup 失败", "warning: failed to write 20-backup");
    sb_free(&b);

    sb_init(&b);
    collect_disk(&b);
    if (!write_state("21-disk", &b))
        motdhelp_msg(stderr, PROG, "警告：写入 21-disk 失败", "warning: failed to write 21-disk");
    sb_free(&b);

    sb_init(&b);
    collect_failed_units(&b);
    if (!write_state("30-failed-units", &b))
        motdhelp_msg(stderr, PROG, "警告：写入 30-failed-units 失败", "warning: failed to write 30-failed-units");
    sb_free(&b);

    sb_init(&b);
    collect_certs(&b);
    if (!write_state("31-cert-expiry", &b))
        motdhelp_msg(stderr, PROG, "警告：写入 31-cert-expiry 失败", "warning: failed to write 31-cert-expiry");
    sb_free(&b);

    sb_init(&b);
    collect_updates(&b);
    if (!write_state("40-updates", &b))
        motdhelp_msg(stderr, PROG, "警告：写入 40-updates 失败", "warning: failed to write 40-updates");
    sb_free(&b);

    sb_init(&b);
    collect_ssh_fail(&b);
    if (!write_state("41-ssh-fail", &b))
        motdhelp_msg(stderr, PROG, "警告：写入 41-ssh-fail 失败", "warning: failed to write 41-ssh-fail");
    sb_free(&b);

    sb_init(&b);
    collect_lastlog(&b);
    if (!write_state("42-lastlog", &b))
        motdhelp_msg(stderr, PROG, "警告：写入 42-lastlog 失败", "warning: failed to write 42-lastlog");
    sb_free(&b);

    sb_init(&b);
    collect_git(&b);
    if (!write_state("50-git", &b))
        motdhelp_msg(stderr, PROG, "警告：写入 50-git 失败", "warning: failed to write 50-git");
    sb_free(&b);

    sb_init(&b);
    collect_cron(&b);
    if (!write_state("51-cron", &b))
        motdhelp_msg(stderr, PROG, "警告：写入 51-cron 失败", "warning: failed to write 51-cron");
    sb_free(&b);

    lock_release(lockfd);
    return 0;
}

/* ---- add -------------------------------------------------------- */

static int cmd_add(int argc, char **argv)
{
    int y, m, d;
    int p;
    sb_t desc, esc, line;
    int lockfd;
    int fd;
    const char *prio;

    if (argc < 5) {
        print_help_cmd_to(stderr, PROG, "add", motdhelp_lang());
        return 2;
    }
    if (sscanf(argv[2], "%d-%d-%d", &y, &m, &d) != 3 || !valid_date(y, m, d)) {
        motdhelp_msg(stderr, PROG, "日期格式错误（应为 YYYY-MM-DD）：%s", "invalid date format (expected YYYY-MM-DD): %s", argv[2]);
        return 2;
    }
    p = prio_of(argv[3]);
    if (p < 0) {
        motdhelp_msg(stderr, PROG, "优先级只能是 H、M 或 L：%s", "priority must be H, M or L: %s", argv[3]);
        return 2;
    }
    prio = (p == 0) ? "H" : (p == 1) ? "M" : "L";

    /* 拼接描述 -> 剔除控制字符 -> 截断到 192 字节 */
    sb_init(&desc);
    {
        int i;
        for (i = 4; i < argc; i++) {
            if (i > 4)
                (void)sb_putc(&desc, ' ');
            (void)sb_puts(&desc, argv[i]);
        }
    }
    {
        sb_t clean, trunc;
        sb_init(&clean);
        sb_init(&trunc);
        sanitize_text(desc.data ? desc.data : "", &clean);
        truncate_utf8(clean.data ? clean.data : "", TODO_DESC_MAX, &trunc);
        sb_free(&desc);
        sb_free(&clean);
        desc = trunc;
    }
    if (!desc.data || desc.len == 0) {
        motdhelp_msg(stderr, PROG, "描述为空", "the description is empty");
        sb_free(&desc);
        return 2;
    }

    sb_init(&esc);
    escape_field(desc.data, &esc);
    sb_free(&desc);

    /*
     * 写入前自检：parse_todo_line 允许「date | H | M | 描述」这种多个优先级字段，
     * 会把描述开头那些恰好是 H/M/L 的字段当成优先级吃掉。add 落盘的是
     * 「date | 优先级 | 描述」，所以描述的第一个字段只要恰好是 H/M/L，
     * 写进去之后就读不回来（丢字段，甚至整条描述变空）—— 直接拒绝，不静默丢数据。
     * 判断复用解析器同一套 split_escaped / trim_dup / prio_of，规则不会走偏。
     */
    {
        char *fields[2];
        size_t nf = split_escaped(esc.data ? esc.data : "", fields, 2);

        if (nf > 0) {
            char *f = trim_dup(fields[0]);
            int eaten = f ? prio_of(f) : -1;

            if (eaten >= 0) {
                motdhelp_msg(stderr, PROG,
                    "描述的第一个字段不能恰好是 H、M 或 L（会被当成优先级字段吃掉）：%s",
                    "the first field of the description must not be exactly H, M or L (it would be eaten as a priority field): %s",
                    f ? f : "");
                free(f);
                free_fields(fields, nf);
                sb_free(&esc);
                return 2;
            }
            free(f);
            free_fields(fields, nf);
        }
    }

    if (!mkdir_p(TODO_DIR, 0755)) {
        motdhelp_msg(stderr, PROG, "无法创建目录 %s: %s", "cannot create directory %s: %s", TODO_DIR, strerror(errno));
        sb_free(&esc);
        return 1;
    }

    lockfd = lock_take(TODO_LOCK, true);
    if (lockfd < 0)
        motdhelp_msg(stderr, PROG, "警告：无法获取待办锁", "warning: cannot take the todo lock");

    sb_init(&line);
    sb_printf(&line, "%04d-%02d-%02d | %s | %s\n", y, m, d, prio, esc.data ? esc.data : "");
    sb_free(&esc);

    fd = open(TODO_FILE, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) {
        motdhelp_msg(stderr, PROG, "无法写入 %s: %s", "cannot write %s: %s", TODO_FILE, strerror(errno));
        sb_free(&line);
        lock_release(lockfd);
        return 1;
    }
    {
        size_t off = 0;
        while (off < line.len) {
            ssize_t n = write(fd, line.data + off, line.len - off);
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                break;
            }
            off += (size_t)n;
        }
        (void)fsync(fd);
    }
    close(fd);
    sb_free(&line);
    lock_release(lockfd);

    motdhelp_msg(stdout, PROG, "已添加待办：%04d-%02d-%02d %s", "todo added: %04d-%02d-%02d %s", y, m, d, prio);
    return 0;
}

/* ---- done ------------------------------------------------------- */

static int cmd_done(int argc, char **argv)
{
    long want;
    char *end = NULL;
    char *content;
    size_t total = 0;
    long corrupt = 0, lines = 0;
    size_t nvalid = 0, i;
    todo_t *todos;
    time_t now;
    size_t cut_start = 0, cut_end = 0;
    int lockfd;
    size_t nlen = 0;

    if (argc < 3) {
        print_help_cmd_to(stderr, PROG, "done", motdhelp_lang());
        return 2;
    }
    want = strtol(argv[2], &end, 10);
    if (end == argv[2] || *end != '\0' || want < 1) {
        motdhelp_msg(stderr, PROG, "序号无效：%s", "invalid index: %s", argv[2]);
        return 2;
    }

    /* 先加锁再读，避免与 add 之类的写操作抢跑 */
    if (!mkdir_p(TODO_DIR, 0755)) {
        motdhelp_msg(stderr, PROG, "无法创建目录 %s: %s", "cannot create directory %s: %s", TODO_DIR, strerror(errno));
        return 1;
    }
    lockfd = lock_take(TODO_LOCK, true);
    if (lockfd < 0)
        motdhelp_msg(stderr, PROG, "警告：无法获取待办锁", "warning: cannot take the todo lock");

    content = read_file(TODO_FILE, &total);
    if (!content) {
        motdhelp_msg(stderr, PROG, "无法读取 %s（文件不存在或不可读）", "cannot read %s (missing or unreadable)", TODO_FILE);
        lock_release(lockfd);
        return 1;
    }

    /*
     * 序号必须与 list / 横幅一致：先解析、按紧急度排序，再取第 want 条。
     * 之前这里按文件顺序编号，与 list 的排序不一致，done 会删错行。
     */
    todos = parse_todo_content(content, total, &corrupt, &lines, &nvalid);
    if (!todos || nvalid == 0) {
        motdhelp_msg(stderr, PROG, "没有序号为 %ld 的待办（当前共 0 条）", "no todo with index %ld (0 items in total)", want);
        free(content);
        lock_release(lockfd);
        return 1;
    }
    now = time(NULL);
    for (i = 0; i < nvalid; i++)
        todos[i].days = days_until(todos[i].year, todos[i].mon, todos[i].day, now);
    qsort(todos, nvalid, sizeof(*todos), todo_cmp);

    if ((size_t)want > nvalid) {
        motdhelp_msg(stderr, PROG, "没有序号为 %ld 的待办（当前共 %zu 条）", "no todo with index %ld (%zu items in total)", want, nvalid);
        for (i = 0; i < nvalid; i++) {
            free(todos[i].raw);
            free(todos[i].desc);
        }
        free(todos);
        free(content);
        lock_release(lockfd);
        return 1;
    }

    /* 记录要删除的那一行的字节区间 */
    cut_start = todos[want - 1].off;
    cut_end = cut_start + todos[want - 1].len;
    if (cut_end < total && content[cut_end] == '\n')
        cut_end++;      /* 连同行尾换行符一起删掉 */

    for (i = 0; i < nvalid; i++) {
        free(todos[i].raw);
        free(todos[i].desc);
    }
    free(todos);

    /* 重建：只保留其它行，整体原子替换，不落半成品 */
    {
        char *newcontent = malloc(total + 1);
        size_t off = 0;

        if (!newcontent) {
            motdhelp_msg(stderr, PROG, "内存不足", "out of memory");
            free(content);
            lock_release(lockfd);
            return 1;
        }
        if (cut_start > 0) {
            memcpy(newcontent + off, content, cut_start);
            off += cut_start;
        }
        if (cut_end < total) {
            memcpy(newcontent + off, content + cut_end, total - cut_end);
            off += total - cut_end;
        }
        newcontent[off] = '\0';
        nlen = off;

        if (!write_file_atomic(TODO_FILE, newcontent, nlen, 0644, 0, 0)) {
            motdhelp_msg(stderr, PROG, "写入 %s 失败：%s", "failed to write %s: %s", TODO_FILE, strerror(errno));
            free(newcontent);
            free(content);
            lock_release(lockfd);
            return 1;
        }
        free(newcontent);
    }
    free(content);
    lock_release(lockfd);

    motdhelp_msg(stdout, PROG, "已完成待办 #%ld", "todo #%ld done", want);
    return 0;
}

/* ---- list ------------------------------------------------------- */

static int cmd_list(void)
{
    long corrupt = 0, lines = 0;
    size_t nvalid = 0, i;
    todo_t *todos = parse_todo_file(&corrupt, &lines, &nvalid);
    time_t now = time(NULL);

    if (!todos || nvalid == 0) {
        motdhelp_msg(stdout, PROG, "（没有待办）", "(no todo items)");
        if (corrupt > 0)
            motdhelp_msg(stdout, PROG, "提示：%s 中有 %ld 行格式损坏",
                         "note: %s has %ld malformed line(s)", TODO_FILE, corrupt);
        return 0;
    }
    for (i = 0; i < nvalid; i++)
        todos[i].days = days_until(todos[i].year, todos[i].mon, todos[i].day, now);
    qsort(todos, nvalid, sizeof(*todos), todo_cmp);

    for (i = 0; i < nvalid; i++) {
        /*
         * 标签跟随横幅语言（显式 -l > MOTD_NOTICE_LANG > 本机 locale > 中文），
         * 与横幅「待办」区用同一套标签，两边永远对得上。
         */
        const char *marker;
        if (todos[i].days < 0)
            marker = bt("[逾期]", "[overdue]");
        else if (todos[i].days == 0)
            marker = bt("[今天]", "[today]");
        else if (todos[i].days <= 3)
            marker = bt("[本周]", "[this week]");
        else
            marker = bt("[稍后]", "[later]");
        printf("%2zu. %s %04d-%02d-%02d %s\n", i + 1, marker, todos[i].year, todos[i].mon,
               todos[i].day, todos[i].desc);
    }
    if (corrupt > 0)
        motdhelp_msg(stdout, PROG, "提示：%s 中有 %ld 行格式损坏（已跳过）",
                     "note: %s has %ld malformed line(s) (skipped)", TODO_FILE, corrupt);
    for (i = 0; i < nvalid; i++) {
        free(todos[i].raw);
        free(todos[i].desc);
    }
    free(todos);
    return 0;
}

int main(int argc, char **argv)
{
    lang_t lang;

    /*
     * 先把 -l / --lang <LANG> 从 argv 里摘掉: 它决定后面所有输出（帮助、报错）的语言。
     * 非法值回退中英双语; -l 缺参数时返回 -1。
     */
    argc = motdhelp_parse_lang(argc, argv, PROG);
    if (argc < 0)
        return 2;
    lang = motdhelp_lang();
    /*
     * 横幅 / list 标签没有「双语」这一档: 显式 -l > MOTD_NOTICE_LANG > 本机 locale > 中文。
     * 登录路径（pam_motd 的 env -i）没有 locale，落回中文，与改动前一致。
     */
    g_blang = motdhelp_banner_lang();

    if (argc < 2) {
        print_help_to(stderr, PROG, lang);
        return 2;
    }

    /* motdctl help [子命令] / motdctl --help / motdctl about */
    if (motdhelp_is_help_word(argv[1])) {
        if (argc >= 3 && motdhelp_is_subcommand(argv[2])) {
            print_help_cmd(PROG, argv[2], lang);
            return 0;
        }
        print_help(PROG, lang);
        return 0;
    }

    /* motdctl <子命令> about|--help|-h|help -> 该子命令的详细说明 */
    if (argc >= 3 && motdhelp_is_help_word(argv[2]) && motdhelp_is_subcommand(argv[1])) {
        print_help_cmd(PROG, argv[1], lang);
        return 0;
    }

    if (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-V") == 0) {
        printf("%s %s\n", PROG, PROG_VERSION);
        return 0;
    }

    if (strcmp(argv[1], "collect") == 0)
        return cmd_collect();
    if (strcmp(argv[1], "render") == 0)
        return cmd_render(false);
    if (strcmp(argv[1], "show") == 0)
        return cmd_render(true);
    if (strcmp(argv[1], "add") == 0)
        return cmd_add(argc, argv);
    if (strcmp(argv[1], "done") == 0)
        return cmd_done(argc, argv);
    if (strcmp(argv[1], "list") == 0)
        return cmd_list();

    motdhelp_msg(stderr, PROG, "未知子命令：%s", "unknown subcommand: %s", argv[1]);
    fputc('\n', stderr);
    print_help_to(stderr, PROG, lang);
    return 2;
}
