/* test_adbgen.c —— 通道「代」的回归测试（真实 src/adb.c + 手写假 adbd）
 *
 * 为什么必须有这个测试
 * --------------------
 * 现场最贵的一个 bug：1 fps 快照轮询时，第一帧之后就不再出画面，日志里是
 *
 *     下行 14880 字节 · recv 1 次 14880
 *     快照: 连接成功但只收到 0 字节，没有 HTTP 头
 *
 * 14880 正好是一整张 JPEG —— 也就是【HTTP 响应头那 100 多字节没了】。
 *
 * 原因不在手机、不在转发泵，而在 ADB 通道号复用：
 *   · 本端通道号 local_id 恒等于「槽位下标+1」，一条连接关掉后立刻会被
 *     下一条连接复用（单服务场景下永远是 1）；
 *   · 对端通道号 remote_id 是 adbd 发的，逐代递增、从不复用。
 *   旧代迟到的 WRTE 和 新代正常的 WRTE 在 a1 上完全一样，旧代码只按 a1
 *   找通道 —— 于是旧代的数据被 append 进新代的缓冲（或者反过来，新代的
 *   头被 append 进正在关闭的槽位、那里 adb_recv 一律返回 -2，数据"确认了
 *   却没人收"）。两种都表现为：**字节流从中间开始**。
 *
 * 这个测试用一台手写假 adbd 精确复现「第二代 + 旧代迟到包」，断言：
 *   ① 新代只收到自己的数据，字节序完整（STALE 一个字节都不能进来）；
 *   ② 迟到的包仍然要回 OKAY（不回会把 adbd 那条已废弃的通道卡住）；
 *   ③ 未知通道的 CLSE 不能被回复（否则两边可能对打 CLSE）。
 *
 * 编译（本文件只依赖 POSIX，与 host/test_adb.c 相同）：
 *   gcc -O1 -g -Wall -DCL_HOST_TEST -DADBP_HOST_TEST -Isrc -Ihost \
 *       -o /tmp/test_adbgen host/test_adbgen.c src/adb.c src/adb_crypto.c \
 *       src/bdsc_blob.c host/cllog_stub.c -lpthread
 *
 * 判据：全部通过时退出码 0；任何一条不符退出码 1，并把实际拿到的字节打出来。
 */
#include <arpa/inet.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "clhost.h"
#include "adb.h"

#define CNXN 0x4E584E43u
#define AUTH 0x48545541u
#define OPEN 0x4E45504Fu
#define OKAY 0x59414B4Fu
#define CLSE 0x45534C43u
#define WRTE 0x45545257u

static int g_fail;

static void chk(int ok, const char *what)
{
    printf("  %s %s\n", ok ? "✅" : "❌", what);
    if (!ok) g_fail++;
}

/* ── ADB 报文（小端 24 字节头） ── */
static int send_msg(int fd, unsigned int cmd, unsigned int a0, unsigned int a1,
                    const char *data, int len)
{
    unsigned char h[24];
    int i;
    unsigned int v[6];
    v[0] = cmd; v[1] = a0; v[2] = a1;
    v[3] = (unsigned int)len; v[4] = 0; v[5] = cmd ^ 0xFFFFFFFFu;
    for (i = 0; i < 6; i++) {
        h[i * 4 + 0] = (unsigned char)(v[i]);
        h[i * 4 + 1] = (unsigned char)(v[i] >> 8);
        h[i * 4 + 2] = (unsigned char)(v[i] >> 16);
        h[i * 4 + 3] = (unsigned char)(v[i] >> 24);
    }
    if (send(fd, h, 24, 0) != 24) return -1;
    if (len > 0 && send(fd, data, (size_t)len, 0) != len) return -1;
    return 0;
}

static unsigned int get_le32(const unsigned char *p)
{
    return (unsigned int)p[0] | ((unsigned int)p[1] << 8) |
           ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
}

/* 返回 1 = 收到一个包；0 = 超时；-1 = 对端关了 */
static int recv_msg(int fd, int timeout_ms, unsigned int *cmd,
                    unsigned int *a0, unsigned int *a1,
                    char *data, int cap, int *len)
{
    unsigned char h[24];
    int got = 0, n;
    struct timeval tv;
    fd_set rf;

    *len = 0;
    while (got < 24) {
        FD_ZERO(&rf);
        FD_SET(fd, &rf);
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        n = select(fd + 1, &rf, NULL, NULL, &tv);
        if (n == 0) return 0;
        if (n < 0) return -1;
        n = (int)recv(fd, h + got, (size_t)(24 - got), 0);
        if (n <= 0) return -1;
        got += n;
    }
    *cmd = get_le32(h + 0);
    *a0  = get_le32(h + 4);
    *a1  = get_le32(h + 8);
    *len = (int)get_le32(h + 12);
    if (*cmd != (get_le32(h + 20) ^ 0xFFFFFFFFu)) return -1;
    if (*len > 0) {
        if (*len > cap) return -1;
        got = 0;
        while (got < *len) {
            n = (int)recv(fd, data + got, (size_t)(*len - got), 0);
            if (n <= 0) return -1;
            got += n;
        }
    }
    return 1;
}

/* ── 假 adbd 的剧本 ── */
typedef struct {
    int fd;
    int ok;
} ADBD;

static int g_gen2_opened;   /* 剧本走到第二代了吗（主线程据此决定何时收尾） */

static void *adbd_main(void *p)
{
    ADBD *s = (ADBD *)p;
    int fd = s->fd;
    unsigned int cmd, a0, a1;
    int len, r;
    char buf[512];

    s->ok = 0;

    /* ① 握手：收到 CNXN 就回 CNXN（不走 AUTH，这条测试不测认证） */
    if (recv_msg(fd, 5000, &cmd, &a0, &a1, buf, (int)sizeof buf, &len) != 1) return 0;
    if (cmd != CNXN) { printf("    假adbd: 期望 CNXN，收到 0x%08x\n", cmd); return 0; }
    if (send_msg(fd, CNXN, ADB_VERSION, ADB_MAXDATA_REQ, "fake-adbd", 9) < 0) return 0;

    /* ② 第一代：OPEN → OKAY(remote=11) → HEAD1 / BODY1 */
    if (recv_msg(fd, 5000, &cmd, &a0, &a1, buf, (int)sizeof buf, &len) != 1) return 0;
    if (cmd != OPEN) { printf("    假adbd: 期望 OPEN，收到 0x%08x\n", cmd); return 0; }
    if (send_msg(fd, OKAY, 11, a0, NULL, 0) < 0) return 0;
    if (send_msg(fd, WRTE, 11, a0, "HEAD1", 5) < 0) return 0;
    if (recv_msg(fd, 5000, &cmd, &a0, &a1, buf, (int)sizeof buf, &len) != 1) return 0;
    if (cmd != OKAY) { printf("    假adbd: HEAD1 没收到 OKAY（收到 0x%08x）\n", cmd); return 0; }
    if (send_msg(fd, WRTE, 11, a1, "BODY1", 5) < 0) return 0;
    if (recv_msg(fd, 5000, &cmd, &a0, &a1, buf, (int)sizeof buf, &len) != 1) return 0;
    if (cmd != OKAY) { printf("    假adbd: BODY1 没收到 OKAY\n"); return 0; }

    /* ③ 等本端关掉第一代（CLSE），不回复 */
    if (recv_msg(fd, 8000, &cmd, &a0, &a1, buf, (int)sizeof buf, &len) != 1) return 0;
    if (cmd != CLSE) { printf("    假adbd: 期望 CLSE，收到 0x%08x\n", cmd); return 0; }

    /* ④ 第二代：OPEN → OKAY(remote=12) 之后，
     *    先塞一条【旧代(remote=11) 迟到的 WRTE】，再发新代的数据。
     *    这正是现场「头丢了、JPEG 到了」那个交叉点。 */
    if (recv_msg(fd, 8000, &cmd, &a0, &a1, buf, (int)sizeof buf, &len) != 1) return 0;
    if (cmd != OPEN) { printf("    假adbd: 期望第二次 OPEN，收到 0x%08x\n", cmd); return 0; }
    if (send_msg(fd, OKAY, 12, a0, NULL, 0) < 0) return 0;

    /* 旧代迟到包：local 号相同、remote 号是上一代的 11 */
    if (send_msg(fd, WRTE, 11, a0, "STALE", 5) < 0) return 0;
    if (recv_msg(fd, 5000, &cmd, &a0, &a1, buf, (int)sizeof buf, &len) != 1) return 0;
    if (cmd != OKAY) {
        printf("    假adbd: 迟到包【没有】收到 OKAY —— 对端通道会被卡住\n");
    } else {
        s->ok |= 2;                  /* 位 2 = 「迟到包也回了 OKAY」 */
    }

    if (send_msg(fd, WRTE, 12, a1, "HEAD2", 5) < 0) return 0;
    if (recv_msg(fd, 5000, &cmd, &a0, &a1, buf, (int)sizeof buf, &len) != 1) return 0;
    if (cmd != OKAY) { printf("    假adbd: HEAD2 没收到 OKAY\n"); return 0; }
    if (send_msg(fd, WRTE, 12, a1, "BODY2", 5) < 0) return 0;
    if (recv_msg(fd, 5000, &cmd, &a0, &a1, buf, (int)sizeof buf, &len) != 1) return 0;
    if (cmd != OKAY) { printf("    假adbd: BODY2 没收到 OKAY\n"); return 0; }

    g_gen2_opened = 1;

    /* ⑤ 未知通道的 CLSE：本端【绝不能】回一条 CLSE。
     *   这里等 600ms，看看有没有东西回来。 */
    if (send_msg(fd, CLSE, 77, 99, NULL, 0) < 0) return 0;
    r = recv_msg(fd, 600, &cmd, &a0, &a1, buf, (int)sizeof buf, &len);
    if (r == 0) {
        s->ok |= 4;                  /* 位 3 = 「没回 CLSE」 */
    } else {
        printf("    假adbd: 未知通道的 CLSE 收到了回应（0x%08x），协议违规\n", cmd);
    }
    usleep(200 * 1000);
    s->ok |= 1;
    return 0;
}

/* 简单的子串查找（不用 memmem：GNU 扩展，MSYS2/Cygwin 下有但标准 C 没有） */
static int has_substr(const char *hay, int n, const char *needle)
{
    int k, m = (int)strlen(needle);
    for (k = 0; k + m <= n; k++)
        if (memcmp(hay + k, needle, (size_t)m) == 0) return 1;
    return 0;
}

/* ── 本端 ADB_IO 走一条 socket ── */
static int io_fd;

static int io_read(void *ctx, unsigned char *buf, int len, int timeout_ms)
{
    struct timeval tv;
    fd_set rf;
    int n;
    (void)ctx;
    FD_ZERO(&rf);
    FD_SET(io_fd, &rf);
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    n = select(io_fd + 1, &rf, NULL, NULL, &tv);
    if (n == 0) return 0;
    if (n < 0) return -1;
    n = (int)recv(io_fd, buf, (size_t)len, 0);
    return (n <= 0) ? -1 : n;
}

static int io_write(void *ctx, const unsigned char *buf, int len)
{
    int sent = 0, n;
    (void)ctx;
    while (sent < len) {
        n = (int)send(io_fd, buf + sent, (size_t)(len - sent), 0);
        if (n <= 0) return -1;
        sent += n;
    }
    return len;
}

/* 收满 n 字节进 out；返回实际收到的字节数 */
static int read_exact(ADB *a, int chan, char *out, int n, int budget_ms)
{
    int got = 0;
    struct timeval t0, t1;
    gettimeofday(&t0, NULL);
    while (got < n) {
        int r;
        adb_pump(a, 100);
        r = adb_recv(a, chan, (unsigned char *)out + got, n - got);
        if (r > 0) got += r;
        gettimeofday(&t1, NULL);
        if ((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_usec - t0.tv_usec) / 1000 > budget_ms)
            break;
    }
    return got;
}

int main(void)
{
    int ls, c1, c2, port, rc, n;
    struct sockaddr_in sa;
    socklen_t sl;
    pthread_t th;
    ADBD srv;
    ADB a;
    ADB_IO io;
    char got[128];

    setvbuf(stdout, NULL, _IONBF, 0);
    signal(SIGPIPE, SIG_IGN);

    printf("── 通道「代」回归测试（真实 adb.c + 手写假 adbd）──\n");

    memset(&a, 0, sizeof a);

    /* 起假 adbd 监听 */
    ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls < 0) { printf("socket 失败\n"); return 1; }
    {
        int on = 1;
        setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
    }
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = inet_addr("127.0.0.1");
    sa.sin_port = 0;                     /* 让系统挑端口，绝不和别人撞 */
    if (bind(ls, (struct sockaddr *)&sa, sizeof sa) != 0) { printf("bind 失败\n"); return 1; }
    if (listen(ls, 1) != 0) { printf("listen 失败\n"); return 1; }
    sl = sizeof sa;
    if (getsockname(ls, (struct sockaddr *)&sa, &sl) != 0) { printf("getsockname 失败\n"); return 1; }
    port = ntohs(sa.sin_port);

    c1 = socket(AF_INET, SOCK_STREAM, 0);
    if (connect(c1, (struct sockaddr *)&sa, sizeof sa) != 0) { printf("connect 失败\n"); return 1; }
    c2 = accept(ls, NULL, NULL);
    if (c2 < 0) { printf("accept 失败\n"); return 1; }
    close(ls);
    printf("  假 adbd 端口 %d\n", port);

    srv.fd = c2; srv.ok = 0;
    pthread_create(&th, NULL, adbd_main, &srv);

    io_fd = c1;
    io.read = io_read; io.write = io_write; io.ctx = NULL;

    rc = adb_connect(&a, io);
    chk(rc == 0, "ADB 握手（假 adbd 直接回 CNXN）");

    /* 第一代 */
    rc = adb_open(&a, "tcp:8848");
    chk(rc > 0, "第一代 OPEN 拿到通道");
    memset(got, 0, sizeof got);
    n = read_exact(&a, rc, got, 10, 4000);
    chk(n == 10 && memcmp(got, "HEAD1BODY1", 10) == 0, "第一代收到完整 HEAD1+BODY1");
    if (n != 10) printf("     实际 %d 字节: %.10s\n", n, got);

    /* 关掉第一代，让槽位进入 closing */
    adb_close_chan(&a, rc);
    {
        /* 冷却期 600ms：这里等过去，模拟 1 fps 轮询（每轮间隔 1 秒） */
        struct timespec ts;
        ts.tv_sec = 0; ts.tv_nsec = 800 * 1000 * 1000;
        nanosleep(&ts, NULL);
        adb_reap_closing(&a);
    }

    /* 第二代：同一个 local 号会被复用，而旧代的迟到包紧跟其后到达 */
    rc = adb_open(&a, "tcp:8848");
    chk(rc > 0, "第二代 OPEN 拿到通道（复用同一个 local_id）");
    memset(got, 0, sizeof got);
    n = read_exact(&a, rc, got, 10, 4000);
    if (n != 10) printf("     实际 %d 字节: %.10s\n", n, got);
    chk(n == 10 && memcmp(got, "HEAD2BODY2", 10) == 0,
        "第二代只收到自己的 HEAD2+BODY2（旧代迟到包被丢弃）");
    chk(!has_substr(got, n, "STALE"), "新代缓冲里没有混进旧代的 STALE");

    /* 收尾：让假 adbd 跑完最后两步 */
    {
        struct timespec ts;
        int waited = 0;
        while (!g_gen2_opened && waited < 30) {
            ts.tv_sec = 0; ts.tv_nsec = 100 * 1000 * 1000;
            nanosleep(&ts, NULL);
            waited++;
        }
        ts.tv_nsec = 900 * 1000 * 1000;
        ts.tv_sec = 0;
        nanosleep(&ts, NULL);
    }

    chk((srv.ok & 2) != 0, "迟到的旧代包仍然回了 OKAY（adbd 不会被卡住）");
    chk((srv.ok & 4) != 0, "未知通道的 CLSE 没有回 CLSE（协议不被污染）");

    close(c1);
    pthread_join(th, NULL);

    printf("\n%s\n", g_fail ? "❌ 有断言不符" : "✅ 全部通过");
    return g_fail ? 1 : 0;
}
