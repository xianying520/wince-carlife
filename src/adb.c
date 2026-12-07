/* adb.c — 见 adb.h 的说明。 */
#if defined(CL_HOST_TEST) || defined(ADBP_HOST_TEST)
#  include "clhost.h"      /* 电脑上跑测试：GetTickCount 等由它提供 */
#endif
#include "adb.h"

/* 主机测试（-DADBP_HOST_TEST）里没有 cllog.c，诊断日志宏化为空。
 * 车机形态才真正打日志。 */
#ifdef ADBP_HOST_TEST
#define SYNC_LOG(...) ((void)0)
#else
#include "cllog.h"
#define SYNC_LOG(...) cl_log(__VA_ARGS__)
#endif

/* ★ 密钥与签名：本项目 tools/adb_crypto.c 的实现已被 openssl 独立验签通过。
   用的正是手机上已点过「允许」的那把钥匙（指纹 BA72F3DE…），不用重新授权。*/
#include "adb_crypto.h"
#include "cllog.h"

/* ★ 显式声明这两个函数。
 *
 * 为什么必须写：tcc/cegcc 的 WinCE 头里没有它们的原型，编译器于是按
 * "隐式声明返回 int" 处理。strstr 的返回值被赋给 const char* 时，
 * 这个 int 会被当成指针 —— 在 32 位 ARM 上"恰好"能跑（指针也是 32 位），
 * 但这是运气，不是正确性：一旦工具链或目标换成 64 位，
 * 高位会被截断，得到一个非法指针，直接崩。
 *
 * memmove 同理（返回值没用到，但隐式声明会让编译器不知道参数类型，
 * 在某些 ABI 下同样会传错）。
 *
 * 这两个函数在 coredll / crt 里都有导出，只是头文件没暴露原型。 */
/* ⚠ 只在真正编到 WinCE 时才补这两个原型。
 *   原来判的是 #ifndef ADBP_HOST_TEST，但 CI 的 host 测试那一步没定义这个宏，
 *   于是 glibc 的 <string.h> 和这里的 unsigned int 形参打架，
 *   报 conflicting types for 'memmove'。
 *   改成按平台判断后，无论调用方有没有定义测试宏都安全。 */
#if defined(UNDER_CE) || defined(_WIN32_WCE)
void *memmove(void *dst, const void *src, unsigned int n);
char  *strstr(const char *haystack, const char *needle);
#endif

#include <string.h>
#include <stdlib.h>

/* ── 握手追踪 ──
 * 车机现场只有一次机会，所以「握手走到哪一步、在哪一步停的」必须能从
 * 日志里读出来。这里只提供一个极简的钩子：一个固定短语 + 两个数字，
 * 由上层（adbproxy → cl_log）负责格式化。
 * 不装钩子时全是空操作，电脑上的主机测试行为一点不变。 */
static void (*g_trace)(const char *what, unsigned int a, unsigned int b);

void adb_set_trace(void (*fn)(const char *what, unsigned int a, unsigned int b))
{
    g_trace = fn;
}

static void tr(const char *what, unsigned int a, unsigned int b)
{
    if (g_trace) g_trace(what, a, b);
}

/* ══ 接收缓冲（文件级，不放进 ADB 结构里）══════════════════════════════════
 *
 * ⚠ 为什么放在这儿而不是 ADB 结构里：ADB 会被调用方 memset，
 *   而 memset 会把里面的指针冲掉 —— 那块内存再也找不回来（泄漏），
 *   更糟的是「清零之前先 free」这种写法遇到未初始化的结构就是 free 野指针。
 *   电脑上的 host 联调程序正是踩了这个（退出码 -11）。
 *   放在文件级之后，ADB 结构里一个指针都没有，memset 怎么用都安全。
 *
 * 代价：整个进程只支持【一条 ADB 连接】。本项目就是一条（车机上 g_adb），
 *       电脑上的联调程序也是一次一条，所以这个限制没问题 —— 但要知道。 */
static unsigned char *g_rx[ADB_MAX_CHAN];      /* 每条通道的接收缓冲 */
/* adb_pump 的收包缓冲：只分配一次，见 adb_pump 里的说明 */
static unsigned char *g_pumpbuf;

/* ★★ 等待侧（adb_open / wait_okay）必须用和 adb_pump 同规格的缓冲。
 *
 *   现场（2026-11-07 22:17，画面出不来的那一轮）：
 *       117.271 ADB: 收到 85009 字节的大包（本端缓冲 4），完整读掉后丢弃
 *       128.737 [转发] 上行 400 字节 / 下行 0 字节
 *   手机明明发了整帧视频（85 KB），我们却因为 adb_open 的栈缓冲只有 1024 字节，
 *   把整包当成"超限"读掉扔了 —— 下行统计一直是 0，画面永远出不来。
 *
 *   为什么会撞上：七条通道是一条一条开的，开第 2 条时手机已经在往第 1 条
 *   （视频）推数据了；adb_open 在等 OKAY 的那几秒里收到的所有 WRTE 都走这里。
 *
 *   修：所有等待路径统一从 adb_wait_buf() 取缓冲，容量 = maxdata + 64。
 *   这样等 OKAY 期间收到的视频包会被正常分发到对应通道，不会丢。
 */
static unsigned char *g_waitbuf;
static int            g_waitcap;

static unsigned char *adb_wait_buf(int need)
{
    if (g_waitcap < need) {
        unsigned char *nb = (unsigned char *)realloc(g_waitbuf, (size_t)need);
        if (!nb) return 0;
        g_waitbuf = nb;
        g_waitcap = need;
    }
    return g_waitbuf;
}

static int            g_pumpcap;
static int            g_rxcap[ADB_MAX_CHAN];   /* 各自的容量 */
static unsigned char *g_pay;                   /* 包体累积缓冲 */
static int            g_paycap;

/* 这条 ADB 连接是否已经握手过。
 *
 * ⚠⚠ 它【绝不能放在 ADB 结构里】。放进去就会变成「调用方必须先清零」的约定，
 *   而只要有人（比如电脑上的联调程序）传进来一个没清零的栈变量，
 *   读到的就是随机值 —— 于是 adb_connect 会随机走进「已连接」分支，
 *   跳过握手、直接去开通道。CI 上就真的这么炸了：
 *     假 adbd 收到的第一个包是 CLSE（不是 CNXN），
 *     而程序自己报 MAXDATA=1413568073 = 0x54415649 = "IVAT"……
 *     那是把 "CNXN" 的字节当成了 maxdata —— 结构里的垃圾。
 *   放到文件级之后就没有这个约定了：ADB 结构怎么来的都无所谓。
 *
 * 为什么需要这个标记：车机上那个设备句柄【关不掉】（读线程阻塞在 ReadFile 里），
 * 所以改成整机只开一次、连接一直留着。既然还连着，就绝不能再发一次 CNXN ——
 * 那会把对端整条连接重置掉。新一轮开始时只回收通道即可。 */
static int g_connected;

/* ── 小端打包 / 解包（ADB 全部小端，别和 CarLife 的大端搞混）── */
static void put_le32(unsigned char *p, unsigned int v)
{
    p[0] = (unsigned char)(v);
    p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16);
    p[3] = (unsigned char)(v >> 24);
}

static unsigned int get_le32(const unsigned char *p)
{
    return (unsigned int)p[0]
         | ((unsigned int)p[1] << 8)
         | ((unsigned int)p[2] << 16)
         | ((unsigned int)p[3] << 24);
}

static int write_full(ADB *a, const unsigned char *buf, int len)
{
    int put = 0;
    while (put < len) {
        int r = a->io.write(a->io.ctx, buf + put, len - put);
        if (r <= 0)
            return -1;
        put += r;
    }
    return put;
}

/* 发一个包。magic = command 取反，这是 ADB 的固定规矩。 */
static int send_msg(ADB *a, unsigned int cmd, unsigned int a0,
                    unsigned int a1, const unsigned char *data, int len)
{
    unsigned char h[24];

    put_le32(h +  0, cmd);
    put_le32(h +  4, a0);
    put_le32(h +  8, a1);
    put_le32(h + 12, (unsigned int)len);
    put_le32(h + 16, 0);                       /* crc：ADB 已经不再校验，填 0 */
    put_le32(h + 20, cmd ^ 0xFFFFFFFFu);       /* magic */

    if (write_full(a, h, 24) < 0)
        return -1;
    if (len > 0 && write_full(a, data, len) < 0)
        return -1;
    return 0;
}

/* 收一个包。data 缓冲由调用者提供，容量 cap；实际长度写回 *len。
 * 载荷比 cap 大时算协议错（正常不会）。
 *
 * 返回：1 = 收到一个完整包；0 = 超时（进度【保留】，下次接着收）；<0 = 出错。
 *
 * ⚠⚠ 这里最要紧的一条：**超时时一个字节都不能丢**。
 *   包很可能是分几次到的，而调用方（握手 / 开通道 / 跑命令）是
 *   按「超时了就重试」来写的。如果超时才把已读到的半截包丢掉，
 *   下次再读就从包的中间开始解 —— 整条流从此永久错位，
 *   后面每一个包都会 magic 校验失败（-2）。
 *   现场日志里 [11.495] 超时之后紧跟 [14.134]「读设备失败 (0x2)」，就是这个。 */
static int recv_msg(ADB *a, unsigned int *cmd, unsigned int *a0,
                    unsigned int *a1, unsigned char *data, int cap,
                    int *len, int timeout_ms)
{
    unsigned int dlen, magic;
    int r;

    /* 上次的包体还没收完 —— 绝不能回头去读包头，那是包体中间的字节 */
    if (a->pay_need > 0) {
        *cmd = a->pend_cmd;
        *a0  = a->pend_a0;
        *a1  = a->pend_a1;
        goto payload;
    }

    while (a->hdr_have < 24) {
        r = a->io.read(a->io.ctx, a->hdr + a->hdr_have,
                       24 - a->hdr_have, timeout_ms);
        if (r == 0) return 0;                  /* 超时：进度留着 */
        if (r < 0)  { a->hdr_have = 0; return -1; }
        a->hdr_have += r;
    }
    a->hdr_have = 0;

    *cmd  = get_le32(a->hdr +  0);
    *a0   = get_le32(a->hdr +  4);
    *a1   = get_le32(a->hdr +  8);
    dlen  = get_le32(a->hdr + 12);
    magic = get_le32(a->hdr + 20);

    /* magic 校验：能在很大程度上挡掉"设备其实没在说 ADB 协议"这种错，
     * 比如打开的是别的流驱动 —— 那种情况下会看到乱七八糟的字节。 */
    /* ★ magic 不符时必须把原始字节打出来。
     *   用户日志里出现过「读线程读到 176 字节，然后读设备失败 (0x2)」——
     *   手机确实回了东西，但我们不知道是什么，因为这里直接 return -2 什么也不说。
     *   把这 24 字节打出来，就能看出是对端发的不是 ADB 帧，
     *   还是我们解析错位了。 */
    /* ★ 全 0 的包头 = 设备"空读"，不是协议错。
     *
     * 现场日志（2026-11-06 21:28）：
     *     [#00016] 已发 CNXN，等手机应答
     *     [#00017] magic 不符，原始头 (0x0, 0x0)        ← 30 秒后
     *     [#00019] 读设备失败 (0x2, 0x0)                 ← 其实是 -2，不是 GetLastError
     *
     * 这台车机的 adb 驱动在"没有数据"时会阻塞约 30 秒，然后【ReadFile 返回成功、
     * 但缓冲原封不动】（全 0），而不是返回 FALSE。于是 24 个 0 被当成包头，
     * magic 必然不符 → 上层把它报成「ADB 设备读写失败」。
     * 这个假象把真正的结论盖住了：手机一个字节都没回。
     *
     * 合法的 ADB 包 cmd 不可能是 0（CNXN/AUTH/OPEN/OKAY/CLSE/WRTE... 都非 0），
     * 所以"24 字节全 0"只可能是空读 —— 当成没数据（返回 0），让上层按超时重试，
     * 别把它升级成致命错误。 */
    if (*cmd == 0 && magic == 0 && dlen == 0) {
        static int warned;
        a->hdr_have = 0;
        if (warned < 3) {
            warned++;
            cl_log("ADB: 设备读回 24 字节全 0（空读，非协议错）—— 手机侧没有任何应答");
        }
        return 0;
    }

    if (magic != (*cmd ^ 0xFFFFFFFFu)) {
        tr("magic 不符，原始头", *cmd, magic);
        cl_log("ADB: magic 不符 cmd=0x%x magic=0x%x 头=%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x",
               *cmd, magic,
               a->hdr[0],a->hdr[1],a->hdr[2],a->hdr[3],
               a->hdr[4],a->hdr[5],a->hdr[6],a->hdr[7],
               a->hdr[8],a->hdr[9],a->hdr[10],a->hdr[11]);
        return -2;
    }
    /* ★★ 载荷比调用者缓冲还大时，【必须把它完整读掉】，否则整条流会错位。
     *
     *   现场（2026-11-07 03:18 出画后）：
     *       326.805 ADB: 载荷长度超限 dlen=157875 cap=1024
     *       327.202 ADB: magic 不符 0xc1080000 ...
     *   视频的 WRTE 包远大于 adb_open 那 1KB 的栈缓冲。旧代码在这里直接
     *   return -2，包体还留在设备里没读 —— 下一次读就从包体中间开始解析，
     *   之后每个包的 magic 都对不上，整条 ADB 流永久报废。
     *   表现就是：出第一帧画面之后立刻卡死，然后无限重连。
     *
     *   现在：把包体读干净、丢弃，返回 2（"超限已丢弃"），流仍然对齐，
     *   调用方跳过这一包继续。 */
    if ((int)dlen > cap) {
        static int warned;
        if (warned < 3) {
            warned++;
            cl_log("ADB: 收到 %u 字节的大包（本端缓冲 %d），完整读掉后丢弃",
                   dlen, cap);
        }
        a->pend_cmd = *cmd;
        a->pend_a0  = *a0;
        a->pend_a1  = *a1;
        a->pay_need = (int)dlen;
        a->pay_have = 0;
        a->pay_drop = 1;
        goto payload;
    }

    a->pend_cmd = *cmd;
    a->pend_a0  = *a0;
    a->pend_a1  = *a1;
    a->pay_need = (int)dlen;
    a->pay_have = 0;

payload:
    if (a->pay_need > 0) {
        if (g_paycap < a->pay_need) {
            unsigned char *nb = (unsigned char *)realloc(g_pay,
                                                         (size_t)a->pay_need);
            if (!nb) { a->pay_need = 0; a->pay_have = 0; return -1; }
            g_pay    = nb;
            g_paycap = a->pay_need;
        }
        while (a->pay_have < a->pay_need) {
            r = a->io.read(a->io.ctx, g_pay + a->pay_have,
                           a->pay_need - a->pay_have, timeout_ms);
            if (r == 0) return 0;              /* 超时：进度留着，下次接着收 */
            if (r < 0)  { a->pay_need = 0; a->pay_have = 0; return -1; }
            a->pay_have += r;
        }
        if (a->pay_drop) {
            a->pay_drop = 0;
            a->pay_need = 0;
            a->pay_have = 0;
            *len = 0;
            return 2;                  /* 包体已完整读掉并丢弃，流仍然对齐 */
        }
        memcpy(data, g_pay, (size_t)a->pay_need);
        *len = a->pay_need;
        a->pay_need = 0;
        a->pay_have = 0;
    } else {
        *len = 0;
    }
    return 1;                          /* 收到一个完整包 */
}

/* ── base64：AUTH 的公钥载荷要用 ── */
static int b64_encode(const unsigned char *in, int n, char *out, int cap)
{
    static const char *T =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int i = 0, o = 0;

    while (i + 2 < n) {
        unsigned int v = ((unsigned int)in[i] << 16) |
                         ((unsigned int)in[i + 1] << 8) | in[i + 2];
        if (o + 4 >= cap) return -1;
        out[o++] = T[(v >> 18) & 63];
        out[o++] = T[(v >> 12) & 63];
        out[o++] = T[(v >> 6) & 63];
        out[o++] = T[v & 63];
        i += 3;
    }
    if (i < n) {
        unsigned int v = (unsigned int)in[i] << 16;
        int rem = n - i;
        if (rem == 2)
            v |= (unsigned int)in[i + 1] << 8;
        if (o + 4 >= cap) return -1;
        out[o++] = T[(v >> 18) & 63];
        out[o++] = T[(v >> 12) & 63];
        out[o++] = (rem == 2) ? T[(v >> 6) & 63] : '=';
        out[o++] = '=';
    }
    out[o] = 0;
    return o;
}

/* ── 通道缓冲 ── */
static int chan_append(ADB *a, int idx, const unsigned char *d, int n)
{
    ADB_CHAN *c = &a->ch[idx];

    if (n <= 0) return 0;

    /* 先把已取走的部分丢掉，腾出空间 */
    if (c->rx_head > 0) {
        memmove(g_rx[idx], g_rx[idx] + c->rx_head,
                (size_t)(c->rx_len - c->rx_head));
        c->rx_len -= c->rx_head;
        c->rx_head = 0;
    }

    if (c->rx_len + n > g_rxcap[idx]) {
        int ncap = g_rxcap[idx] ? g_rxcap[idx] : 65536;
        unsigned char *nb;
        while (ncap < c->rx_len + n)
            ncap *= 2;
        nb = (unsigned char *)realloc(g_rx[idx], (size_t)ncap);
        if (!nb) return -1;
        g_rx[idx]  = nb;
        g_rxcap[idx] = ncap;
    }
    memcpy(g_rx[idx] + c->rx_len, d, (size_t)n);
    c->rx_len += n;
    return 0;
}

/* 返回通道下标；找不到返回 -1。
 * （以前返回指针，现在改成下标 —— 因为接收缓冲不在结构里了，
 *   要拿缓冲必须同时有下标。） */
static int chan_by_local(ADB *a, unsigned int local_id)
{
    if (local_id < 1 || local_id > ADB_MAX_CHAN)
        return -1;
    if (!a->ch[local_id - 1].used)
        return -1;
    return (int)(local_id - 1);
}

/* 处理一个已经收到的包。返回 0 正常，<0 致命。 */
static int handle_msg(ADB *a, unsigned int cmd, unsigned int a0,
                      unsigned int a1, const unsigned char *data, int len)
{
    switch (cmd) {
    case ADB_WRTE: {
        /* arg0 = 对端在这条通道上的 id，arg1 = 我们的 id */
        int ci = chan_by_local(a, a1);
        ADB_CHAN *c = (ci >= 0) ? &a->ch[ci] : 0;
        int take = 0;

        /* ★★ 迟到的数据必须按「代」过滤，否则会错投到新连接上。
         *
         *   本端通道号（local_id）是「下标+1」，一条连接关掉后同一个号会被
         *   下一条连接复用；而对端通道号（remote_id）是 adbd 自己发的，逐代
         *   递增、从不复用。所以「旧代迟到的 WRTE」和「新代正常的 WRTE」
         *   在 a1 上完全一样，只能靠 a0 区分。
         *
         *   现场症状（1 fps 快照轮询）：
         *     下行 14880 字节 · recv 1 次 14880     ← 只有 JPEG，没有 HTTP 头
         *     快照: 连接成功但只收到 0 字节，没有 HTTP 头
         *   头那 100 多字节落在【上一代】的缓冲里被丢掉了，JPEG 落在新代上 ——
         *   因为旧代的槽位在关闭后仍会 append（下面那条 ACK 照发），
         *   而 adb_recv 对 closing 槽位一律返回 -2，数据就"确认了但没人收"。
         *
         *   remote_id < 0 时（OPEN 的 OKAY 还没到）无法校验，照旧收下：
         *   adb_open 的等待循环里手机就可能已经开始推数据，丢了更糟。 */
        if (c && !c->closing && c->remote_id < 0) {
            take = 1;
        } else if (c && !c->closing) {
            if ((unsigned int)c->remote_id == a0) {
                take = 1;
            } else {
                static int nstale;
                if (nstale < 8) {
                    nstale++;
                    cl_log("ADB: 丢弃迟到数据（local=%u 收到 remote=%u，本代 remote=%d）",
                           a1, a0, c->remote_id);
                }
            }
        }
        if (take)
            chan_append(a, ci, data, len);
        /* 收到就必须回 OKAY，否则对端不会再发 —— ADB 是严格应答式的。
         * 即使是丢弃的迟到包也要回：不回会把对端那条（已废弃的）通道
         * 永远卡在发送队列里，连带拖慢还活着的通道。
         * ⚠ 应答里的 arg0 直接用收到的 a0，不要用 c->remote_id：
         *   在 OPEN 刚发出、OKAY 还没回来的那段时间里 remote_id 还没有值，
         *   用它会把对端自己的通道号填错（-1）。a0 就是对端的通道号，
         *   任何时候填它都对。 */
        send_msg(a, ADB_OKAY, a0, a1, 0, 0);
        return 0;
    }
    case ADB_CLSE: {
        int ci = chan_by_local(a, a1);
        ADB_CHAN *c = (ci >= 0) ? &a->ch[ci] : 0;
        /* ★ 未知通道的 CLSE 直接丢弃，【绝不能回一个 CLSE】。
         *   CLSE 是「双方各自关闭」语义，给一条不存在的通道回关闭通知属于
         *   协议违规；对端若照章回一条，两边就可能来回打到天亮。
         *   现场表现：连接关闭后 ADB 上行被一串 24 字节的 CLSE 占满，
         *   真正要走通的请求挤不进去（这颗驱动一次只能塞一个包）。 */
        if (!c)
            return 0;
        /* ⚠⚠ 通道号是复用的：一条 CLSE 的 a1 可能命中一条【刚占位、
         *   还没收到 OKAY】的新通道，而它实际是在确认上一条旧通道关闭。
         *   如果不加这个判断，新通道会被误标成 closed —— 之后 adb_send
         *   一律返回 -2，表象是「通道明明开好了却发不出去」。
         *   这是主机端到端测试抓出来的（sync: 通道紧跟在多条 shell 之后打开）。 */
        if (c && c->remote_id < 0 && !c->closed) {
            /* 通道还没建立，这条 CLSE 一定不是给它的 */
            return 0;
        }
        /* ★★ 通道号复用的第二个坑（比上面那个更隐蔽）：
         *
         *   本端通道号（local_id）是「下标+1」，会被复用；
         *   对端通道号（remote_id）是 adbd 自己发的，通常递增不复用。
         *   所以一条迟到的 CLSE 完全可能 a1 命中一条【新建的】通道，
         *   而它真正要关的是【上一条同号的老通道】。
         *
         *   判据：CLSE 的 a0 是对端通道号。如果它和本通道记的 remote_id
         *   对不上，这条 CLSE 就是在关别的（或已经没了的）通道 —— 忽略，
         *   绝不能把当前这条好通道标记成 closed。
         *
         *   现场表现：通道 open 成功了，紧接着发第一个包就失败
         *   （adb_send 看到 c->closed 直接返回 -2）。
         *   主机端到端测试抓到的就是它：bdsc 推送（13KB，多块 DATA）
         *   紧跟在一条 localfilesystem 通道关闭之后，通道号恰好复用。 */
        if (c && c->remote_id >= 0 && a0 != (unsigned int)c->remote_id) {
            SYNC_LOG("ADB: 忽略 CLSE（a1=%u a0=%u）—— 与通道 remote_id=%d 不符",
                     a1, a0, c->remote_id);
            return 0;
        }
        if (c && c->closed) {
            /* 这条已经关过了，说明收到的是对方的"关闭确认"，不能再回一个 ——
             * 两边都无脑回确认会变成互相来回打不完的 CLSE。 */
            return 0;
        }
        if (c) {
            /* ★ 手机主动关通道要留痕。首帧画面之后流突然断掉，
             *   到底是手机关的还是我们关的，全靠这一行（2026-11-07 03:43）。 */
            static int nclse;
            if (nclse < 12) {
                nclse++;
                cl_log("ADB: 手机关闭通道（local_id=%u remote_id=%d）—— 共 %d 次",
                       a1, c->remote_id, nclse);
            }
        }
        if (c)
            c->closed = 1;
        send_msg(a, ADB_CLSE, a0, a1, 0, 0);
        return 0;
    }
    case ADB_OKAY: {
        /* 记账，别扔。谁读到这个包不确定（adb_pump 和 wait_okay 都会读），
         * 但确认只有一次，扔了就没人再给。见 adb.h 里 okay_pending 的说明。 */
        int ci = chan_by_local(a, a1);
        if (ci >= 0 && a->ch[ci].okay_pending < 4096)
            a->ch[ci].okay_pending++;
        return 0;
    }
    default:
        return 0;      /* 认证阶段的 AUTH / 未知命令，忽略 */
    }
}

/* 等一个针对指定本地通道的 OKAY。期间可能收到别的包（比如另一条通道
 * 推来的视频帧），必须顺手处理掉，否则会丢数据。 */
/* ★★ 这个缓冲【必须放在堆上，绝不能放在栈上】。
 *
 *   原来写的是 unsigned char buf[ADB_MAXDATA_REQ + 64]，
 *   而 ADB_MAXDATA_REQ = 256*1024 —— 也就是**单帧在栈上要 256 KB**。
 *   转发线程是 CreateThread(NULL, 0, ...) 建的，dwStackSize=0 表示用默认值；
 *   WinCE 的默认线程栈只有几十 KB 到 1 MB（且**不保证** PE 里写的 2 MB），
 *   ARM11 上提交 256 KB 栈帧，超过已提交页就立刻 data abort ——
 *   表现就是「程序执行非法操作，将被关闭」，而且**没有任何日志**，
 *   因为栈溢出发生在函数入口，连第一条语句都没执行。
 *
 *   改成堆上一次性分配（每线程首次使用时分配并缓存），
 *   栈占用从 256 KB 降到 8 字节。 */
static int wait_okay(ADB *a, unsigned int local_id, int timeout_ms)
{
    unsigned int cmd, a0, a1;
    int len, r;
    unsigned char *buf = adb_wait_buf((int)a->maxdata + 64);

    if (!buf) return -1;

    /* 先查账：这条应答可能已经被别的读路径（adb_pump / adb_open_poll）
     * 提前读走并记在 okay_pending 里了。不查就会白等到超时。 */
    {
        int ci = chan_by_local(a, local_id);
        if (ci >= 0 && a->ch[ci].okay_pending > 0) {
            a->ch[ci].okay_pending--;
            return 0;
        }
    }

    for (;;) {
        r = recv_msg(a, &cmd, &a0, &a1, buf, (int)a->maxdata + 64, &len, timeout_ms);
        if (r == 2) continue;          /* 超大包已丢弃，继续等 */
        if (r <= 0)
            return -1;                 /* 超时也算失败：该来应答却一直不来 */

        if (cmd == ADB_OKAY) {
            if (a1 == local_id)
                return 0;           /* 我们要等的那个 */
            /* 别人的应答：记账后继续等，绝不能扔（见 adb.h okay_pending）*/
            {
                int ci = chan_by_local(a, a1);
                if (ci >= 0 && a->ch[ci].okay_pending < 4096)
                    a->ch[ci].okay_pending++;
            }
            continue;
        }
        if (cmd == ADB_WRTE || cmd == ADB_CLSE) {
            r = handle_msg(a, cmd, a0, a1, buf, len);
            if (r < 0) return -1;
            continue;
        }
        /* 认证阶段之外的 AUTH / 未知命令，当作可忽略 */
    }
}

/* 释放通道表里所有接收缓冲并把表清零。
 * ⚠ 以前各处直接 memset 整张表，缓冲指针就被冲掉了 —— 每次都漏一块内存，
 *   而 open_transport 一轮最多会重连 60 次。 */
static void free_chans(ADB *a)
{
    int i;
    for (i = 0; i < ADB_MAX_CHAN; i++) {
        if (g_rx[i]) {
            free(g_rx[i]);
            g_rx[i] = 0;
        }
        g_rxcap[i] = 0;
        memset(&a->ch[i], 0, sizeof(a->ch[i]));
    }
}

void adb_forget(ADB *a)
{
    if (!a) return;
    free_chans(a);
    g_connected  = 0;
    a->hdr_have  = 0;
    a->pay_need  = 0;
    a->pay_have  = 0;
}

static int send_rsa_public_key(ADB *a)
{
    unsigned char blob[524];
    char b64[1024];
    char payload[1200];
    int bl, n;

    adb_pubkey(blob);
    bl = 524;

    n = b64_encode(blob, bl, b64, (int)sizeof(b64));
    if (n < 0)
        return -1;

    /* 格式与 adb 的公钥文件一致：base64 + 空格 + 名字，末尾补 0。
     * 手机端就是按这个格式解析的，不能省掉末尾的 0。 */
    {
        const char *name = " adbkey@wince";
        int nl = (int)strlen(name);
        if (n + nl + 1 > (int)sizeof(payload))
            return -1;
        memcpy(payload, b64, (size_t)n);
        memcpy(payload + n, name, (size_t)nl);
        payload[n + nl] = 0;
        return send_msg(a, ADB_AUTH, ADB_AUTH_RSAPUBKEY, 0,
                        (const unsigned char *)payload, n + nl + 1);
    }
}

int adb_connect(ADB *a, ADB_IO io)
{
    /* 现代 adbd 的 banner 不带结尾 0，带上去反而可能被当成特征名的一部分 */
    static const char banner[] = "host::features=shell_v2,cmd,stat_v2";
    unsigned int cmd, a0, a1;
    unsigned char *buf;
    int len, r, tries = 0;

    buf = adb_wait_buf((int)ADB_MAXDATA_REQ + 64);
    if (!buf) return -5;

    /* ── 关键分支：设备句柄没换过，这条连接还活着 ──────────────────────
     *
     * 这正是车机上的常态：那个设备句柄【关不掉】（读线程阻塞在 ReadFile 里，
     * 关一个正在被读的句柄是未定义行为），所以整机只开一次、连接一直留着。
     *
     * 既然还连着，就【绝对不能再发一次 CNXN】—— 对端收到会把它当成新连接，
     * 把整条传输重置掉。这时候该做的只有一件事：把上一轮留下的通道收干净，
     * 然后直接接着用。 */
    if (g_connected) {
        int i;
        a->io = io;
        for (i = 0; i < ADB_MAX_CHAN; i++) {
            if (a->ch[i].used)
                adb_close_chan(a, i + 1);      /* 礼貌地告诉对端：这条我不要了 */
        }
        adb_pump(a, 60);                        /* 顺手把对端的应答收一轮 */
        free_chans(a);
        a->hdr_have = 0;
        a->pay_need = 0;
        a->pay_have = 0;
        return 0;
    }

    /* 缓冲都在文件级（g_rx / g_pay），先还给它们，再把结构清零。
     * 顺序随意 —— 结构里一个指针都没有，memset 不会造成任何泄漏。 */
    free_chans(a);
    if (g_pay) { free(g_pay); g_pay = 0; g_paycap = 0; }
    memset(a, 0, sizeof(*a));
    a->io = io;
    a->maxdata = ADB_MAXDATA_REQ;

    r = send_msg(a, ADB_CNXN, ADB_VERSION, ADB_MAXDATA_REQ,
                 (const unsigned char *)banner, (int)(sizeof(banner) - 1));
    if (r < 0) {
        tr("CNXN 写设备失败", 0, 0);
        return -5;
    }
    tr("已发 CNXN，等手机应答", 0, 0);

    for (;;) {
        /* 3 秒等一个应答。
         * ⚠ 这里是【等手机回第一包】的预算，不是"整个握手最多 3 秒"。
         *   adbd 收到 CNXN 是立刻回包的，3 秒已经是几十倍的余量；
         *   而每一轮尝试等得越短，同一个 120 秒的等待窗口里能重试的次数就越多 ——
         *   现场的真实情形是"用户手忙脚乱地开 USB 调试"，
         *   多试几次比一次等很久有用得多。 */
        /* 第一次等久一点：刚插上线时手机那边的 adbd 可能还没完全就绪，
         * 之后每次就按 3 秒算 —— 应答正常是几毫秒，够用。 */
        r = recv_msg(a, &cmd, &a0, &a1, buf, (int)ADB_MAXDATA_REQ + 64, &len,
                     (tries == 0) ? 8000 : 3000);
        if (r == 2) continue;          /* 超大包已丢弃 */
        /* ⚠ 这里必须把「超时」和「读设备出错」分开报。
         *   以前两者都返回 -1，现场屏幕上只会看到「认证失败（错误 -1）」，
         *   完全分不清是「手机根本没理我们」还是「ADB 设备读不了」——
         *   而这两种的处理办法完全不同。 */
        if (r == 0) { tr("等手机应答超时", 0, 0);        return -4; }
        /* ⚠ 这里以前一律打「读设备失败」，把 -2（包格式错）也算了进去。
         *   现场日志里的「读设备失败 (0x2)」其实根本不是读失败 ——
         *   0x2 是 recv_msg 的返回值取负，不是 GetLastError。
         *   两类原因必须分开说，否则只会把方向带偏。 */
        if (r < 0)  {
            if (r == -1) tr("读设备失败", 0, 0);
            else         tr("ADB 包格式错（magic/长度不符）", (unsigned)(-r), 0);
            return -5;
        }

        tr("收到包", cmd, (unsigned)len);

        if (cmd == ADB_CNXN) {
            /* 对端在自己 CNXN 的 arg0 里给出它接受的最大载荷，取小者 */
            if (a0 != 0 && a0 < a->maxdata)
                a->maxdata = a0;
            g_connected = 1;                   /* 记住：这条连接已经握手过了 */
            tr("握手完成 maxdata", a->maxdata, 0);
            return 0;
        }

        if (cmd == ADB_AUTH) {
            if (a0 != ADB_AUTH_TOKEN || len != 20)
                return -2;                     /* 只认 20 字节的 token */

            tries++;
            tr("收到 AUTH token，第几次", (unsigned)tries, (unsigned)len);
            if (tries == 1) {
                /* 先试签名：手机已经记住我们这把钥匙时走这条，不会弹提示 */
                unsigned char sig[256];
                if (adb_rsa_sign_sha1(buf, 20, sig) != 0)
                    return -2;
                if (send_msg(a, ADB_AUTH, ADB_AUTH_SIGNATURE, 0, sig, 256) < 0) {
                    tr("签名写设备失败", 0, 0);
                    return -5;
                }
            } else if (tries <= 4) {
                /* 手机不认识我们的钥匙：把公钥发过去。
                 * 手机会弹「允许 USB 调试吗」，用户点一次就好。 */
                tr("发公钥（手机该弹出「允许 USB 调试」）", 0, 0);
                if (send_rsa_public_key(a) < 0) {
                    tr("公钥写设备失败", 0, 0);
                    return -5;
                }
            } else {
                return -3;                     /* 用户拒绝了，或手机一直不认 */
            }
            continue;
        }

        return -2;                             /* 认证阶段收到别的，协议不对 */
    }
}

static void close_ch_slot(ADB *a, int idx);

/* ══════════════════════════════════════════════════════════════════════════
 *  非阻塞版 open：只发 OPEN，立刻返回；OKAY 由调用方轮询收取
 *
 *  为什么需要（2026-11-07 / 2026-11-30）：
 *    adb_open() 发完 OPEN 后同步等 OKAY，最长 8 秒。
 *    转发器只有一条线程，它同时在转发视频：七条通道一条条接进来，
 *    任何一条等 OKAY 的这几秒里，手机的 H.264 数据没人去设备里取。
 *    驱动的接收缓冲是有限的，被手机写满之后手机就停发新帧 ——
 *    解码线程拿不到帧，看门狗判定"画面停住"→ 主动重连 → 七条通道全关
 *    → 屏幕被刷黑。现象正是「第一帧出来之后就不再更新」。
 *
 *  用法：
 *      int ls = adb_open_begin(a, service);   // 返回 local_id，<0 失败
 *      ... 主循环里每轮调一次 ...
 *      int st = adb_open_poll(a, ls);         // 1=还在等 0=成功 <0=被拒
 *  poll 用 0 超时读设备，绝不阻塞。
 * ══════════════════════════════════════════════════════════════════════════ */
int adb_open_begin(ADB *a, const char *service)
{
    int i, idx = -1, sl;
    char svc[512];

    if (!a || !service) return -2;
    adb_reap_closing(a);
    for (i = 0; i < ADB_MAX_CHAN; i++)
        if (!a->ch[i].used) { idx = i; break; }
    if (idx < 0) return -2;                 /* 通道表满 */

    sl = (int)strlen(service);
    if (sl > 500) return -2;
    memcpy(svc, service, (size_t)sl);
    svc[sl] = 0;

    {
        ADB_CHAN *c0 = &a->ch[idx];
        memset(c0, 0, sizeof(*c0));
        c0->used = 1;                       /* local_id 恒等于下标 +1 */
        c0->remote_id = -1;
        if (sl > 63) sl = 63;
        memcpy(c0->service, service, (size_t)sl);
        c0->service[sl] = 0;
    }

    if (send_msg(a, ADB_OPEN, (unsigned int)(idx + 1), 0,
                 (const unsigned char *)svc, sl + 1) < 0) {
        cl_log("ADB: OPEN %s 写设备失败", service);
        close_ch_slot(a, idx);
        return -1;
    }
    cl_log("ADB: OPEN %s 已排队（local_id=%d，不阻塞等待）", service, idx + 1);
    return idx + 1;
}

/* 返回：1 = 还在等 OKAY；0 = 通道已开；-1 = 还没消息（本轮没读到东西）；
 *       -2 = 写设备出错；-3 = 手机拒绝（CLSE） */
int adb_open_poll(ADB *a, int local_id)
{
    unsigned int cmd, a0, a1;
    unsigned char *buf;
    int len, r, idx;

    if (!a || local_id < 1 || local_id > ADB_MAX_CHAN) return -2;
    idx = local_id - 1;
    if (!a->ch[idx].used) return -2;
    if (a->ch[idx].remote_id >= 0) return 0;      /* 已经开好了 */

    buf = adb_wait_buf((int)a->maxdata + 64);
    if (!buf) return -2;

    r = recv_msg(a, &cmd, &a0, &a1, buf, (int)a->maxdata + 64, &len, 0);
    if (r == 0)  return 1;                        /* 本轮没数据，继续等 */
    if (r == 2)  return 1;                        /* 超大包已丢弃 */
    if (r == -1) return -2;
    if (r == -2) return -2;

    if (cmd == ADB_OKAY && a1 == (unsigned int)local_id) {
        a->ch[idx].remote_id = (int)a0;
        a->ch[idx].closed = 0;
        cl_log("ADB: OPEN 完成（local_id=%d remote=%d）", local_id, (int)a0);
        return 0;
    }
    if (cmd == ADB_CLSE && a1 == (unsigned int)local_id) {
        cl_log("ADB: OPEN 被手机拒绝（local_id=%d）", local_id);
        close_ch_slot(a, idx);
        return -3;
    }
    /* 别的包：正常分发（视频数据就在这些包里，绝不能扔） */
    if (cmd == ADB_WRTE || cmd == ADB_CLSE || cmd == ADB_OKAY) {
        if (handle_msg(a, cmd, a0, a1, buf, len) < 0) return -2;
    }
    return 1;                                     /* 继续等自己的 OKAY */
}

int adb_open(ADB *a, const char *service)
{
    unsigned int cmd, a0, a1;
    unsigned char *buf;         /* ★ 必须能装下一整帧视频，见 adb_wait_buf 的说明 */
    int local_id, len, r, i, idx = -1;

    buf = adb_wait_buf((int)a->maxdata + 64);
    if (!buf) return -5;

    for (i = 0; i < ADB_MAX_CHAN; i++) {
        if (!a->ch[i].used) { idx = i; break; }
    }
    if (idx < 0)
        return -2;

    /* ⚠ 本地 id 必须恒等于「槽位下标 + 1」——这是本文件的一条不变量。
     *   chan_by_local() 就是按下标定位通道的，而对端推来的数据、关闭通知
     *   全都靠它分发。
     *   以前这里用 a->next_id++ 单独发号、槽位另找空闲的，两者会脱节：
     *   只要有一条通道先失败被释放、随后再开新通道，号就跑到前面去了
     *   （next_id 已经是 2，可空出来的是槽位 0），对端推来的数据于是落在
     *   一个"没人占用"的槽位上，被当成未知通道【静默丢弃】。
     *   表象是"转发明明是通的，数据却少了/命令没有输出"，极难查。
     *   这个坑是主机端到端测试跑出来的：假手机把包名清单紧跟在 OKAY 后发，
     *   而转发器此前刚被拒过一次通道 —— 两个条件凑齐才显形。 */
    local_id = idx + 1;

    /* ⚠ 先占住通道，再发 OPEN。
     *   手机端服务起来很快，OKAY 和数据常常前后脚到 —— 如果等收到 OKAY
     *   才把通道标记成"已使用"，这中间到达的数据会被 chan_by_local 当成
     *   未知通道【直接丢掉】，而 OKAY 又照常回给对端，对端完全察觉不到。
     *   结果就是"转发明明是通的，数据却少了/命令没输出"，极难查。
     *   这个坑是主机端到端测试跑出来的（假手机把包名清单紧跟在 OKAY 后面发）。 */
    {
        ADB_CHAN *c0 = &a->ch[idx];
        int sl = (int)strlen(service);
        memset(c0, 0, sizeof(*c0));
        c0->used = 1;                  /* 本地 id 不用存：就是下标 +1 */
        c0->remote_id = -1;            /* 还没有，收到 OKAY 再补 */
        if (sl > 63) sl = 63;
        memcpy(c0->service, service, (size_t)sl);
        c0->service[sl] = 0;
    }

    {
        /* ⚠ 服务名缓冲区要够大。原来这里是 char svc[64]、超过 62 字符就
         *   直接返回失败，而真实的 shell 命令很容易超：
         *     shell:monkey -p com.baidu.carlife -c android.intent.category.LAUNCHER 1
         *   就已经 67 个字符了 —— 于是"启动手机端"这一步悄悄失败，调用方
         *   还以为是成功了（adb_open 返回负值被忽略，只当命令没输出）。
         *   真机上 am start 之类的命令只会更长。这个坑是主机端到端测试里
         *   "假手机只收到一条 shell 命令"暴露出来的。
         *   顺带把返回值也检查掉，别再静默失败。 */
        char svc[512];
        int sl = (int)strlen(service);
        if (sl > 500) return -2;
        memcpy(svc, service, (size_t)sl);
        svc[sl] = 0;
        /* OPEN 的服务名按惯例带结尾 0 */
        /* ★ 前后各打一行。
         *   现场日志一直停在「正在为 tcp:7240 打开 ADB 通道 ...」，而
         *   adb_open 里既可能卡在「写 OPEN」也可能卡在「等 OKAY」。
         *   这两行能立刻分开：有"CL 已发 OPEN"没有后面的"等 OKAY 返回"，
         *   就是卡在写；两行都有但没结果，就是手机不回 OKAY。 */
        cl_log("ADB: 准备发 OPEN %s（local_id=%d）", service, local_id);
        if (send_msg(a, ADB_OPEN, (unsigned int)local_id, 0,
                     (const unsigned char *)svc, sl + 1) < 0) {
            cl_log("ADB: OPEN %s 写设备失败", service);
            close_ch_slot(a, idx);
            return -1;
        }
        cl_log("ADB: OPEN %s 已发出，等 OKAY", service);
    }

    for (;;) {
        r = recv_msg(a, &cmd, &a0, &a1, buf, (int)a->maxdata + 64, &len, 8000);
        if (r == 2) continue;          /* 超大包已丢弃，继续等 OKAY */
        {
            static int nwait;
            if (nwait < 12) {
                nwait++;
                cl_log("ADB: 等 OKAY 返回 r=%d cmd=0x%x a0=0x%x a1=0x%x", r, cmd, a0, a1);
            }
        }
        if (r <= 0) {
            /* ⚠ 失败也必须把槽位还回去。
             *   通道表一共只有 ADB_MAX_CHAN(=8) 个槽位，而这里是先占位再发 OPEN 的。
             *   原来这两条 return 直接就走了，占的槽位永远不释放 ——
             *   失败八次之后，后面每一次 adb_open 都会返回「没有空槽」，
             *   表象是「手机明明连上了，却再也发不出去任何命令」。
             *   现场日志里那种「第一条成功、后面全秒失败」的形态，最容易落到这里。 */
            close_ch_slot(a, idx);
            return r == -2 ? -2 : -1;
        }

        if (cmd == ADB_OKAY && a1 == (unsigned int)local_id) {
            /* 通道在发 OPEN 时就占好了，这里只补上对端的通道号 ——
             * 期间可能已经有数据存进该通道的接收缓冲了，绝不能 memset 清掉。
             *
             * ★ 2026-11-07 22:28 实证：这一步确实保住了数据（rx_head/rx_len 在
             *   a->ch[idx] 里，memset 会连它们一起归零，数据就"从未收到"）。
             *   但还有一处会丢：下面 r<=0 的失败分支里 memset 了槽位 ——
             *   那时已经收进来的 WRTE 数据同样会消失。
             *   修法见下面 close_ch_slot()。 */
            a->ch[idx].remote_id = (int)a0;
            a->ch[idx].closed = 0;
            return local_id;
        }
        if (cmd == ADB_CLSE && a1 == (unsigned int)local_id) {
            /* ⚠⚠ 这里有个真实的竞态，会和别的通道混淆。
             *
             * 一条 CLSE 的 a1 是「本端通道号」。但我们刚发出 OPEN、还没收到
             * OKAY 时，对端给的 local_id 可能与【上一条刚关闭的通道】相同
             * （通道号是复用的）。那种情况下，这条 CLSE 其实是在确认旧通道
             * 关闭，不是在拒绝我们这条新 OPEN —— 直接 return -3 就会把
             * 一条本来能成功的通道判死。
             *
             * 判据：如果我们已经收到了这条的 OKAY（remote_id >= 0），
             * CLSE 就是真的针对它；还没收到 OKAY 就先当它是别人的，
             * 继续等自己的 OKAY。真正被拒的话，对方会再发一次 CLSE，
             * 或者干脆不发 OKAY 让我们超时 —— 两种情况都还能正确收场。 */
            /* ★★ 这里原来「还没收到 OKAY 的 CLSE 一律忽略」，结果卡死。
             *
             *   现场（2026-11-07 01:59，平板）：
             *       72.802 ADB: 准备发 OPEN tcp:7240（local_id=1）
             *       73.264 ADB: OPEN tcp:7240 已发出，等 OKAY
             *       73.264 ADB: 等 OKAY 返回 r=1 cmd=0x45534c43 a0=0x0 a1=0x1
             *       73.264 ADB: 忽略一条与 tcp:7240 无关的 CLSE
             *   0x45534c43 就是 "CLSE"，a1=1 正是我们刚发出去的 local_id。
             *   也就是说：**手机端明确拒绝了这条 OPEN**（adbd 连不到 7240），
             *   而我们把这当成"别人的 CLSE"忽略了，于是永远等不到 OKAY。
             *
             *   adbd 在连不上目标端口时发的就是 CLSE(local_id)。它就是我们这条
             *   通道的拒绝通知，必须立刻认下来，让上层报"手机端没在监听"，
             *   别再空等。 */
            SYNC_LOG("ADB: OPEN %s 被手机拒绝（CLSE local_id=%u）", service, local_id);
            close_ch_slot(a, idx);
            return -3;
        }
        if (cmd == ADB_WRTE || cmd == ADB_CLSE || cmd == ADB_OKAY) {
            if (handle_msg(a, cmd, a0, a1, buf, len) < 0) {
                close_ch_slot(a, idx);
                return -1;
            }
            continue;
        }
        /* 其它包忽略 */
    }
}

/* 放掉一个通道槽位，但【不丢已收到的数据】。
 *
 * 为什么需要它（2026-11-07 22:28 现场）：
 *   adb_open 在等 OKAY 的几秒里，手机已经在往这条通道推数据（WRTE 走 handle_msg
 *   → chan_append → 存在 g_rx[idx]，长度记在 a->ch[idx].rx_len）。
 *   如果这时 OPEN 被判失败（CLSE / 超时 / 任何 r<=0），原来的代码直接
 *   memset(&a->ch[idx], 0, ...) —— rx_len 和 rx_head 一起归零，
 *   已经收到的字节就变成"从未到达"。上层看到的就是：
 *       CMD 收到 8 字节：00 02 00 00 00 01 00 02   ← 头确实到了
 *       读负载失败：通道0 需要 2 字节（type=0x10002） ← 负载却没了
 *   9 毫秒就失败、远不是 2 秒超时 —— 正说明数据是被这里清掉的，不是没等到。
 *
 * 现在：只把 used/closed 处理好，g_rx 里的数据原样留着（由 free_chans 统一回收）。
 * 上层下次 adb_recv 还能把它取出来。 */
static void close_ch_slot(ADB *a, int idx)
{
    ADB_CHAN *c;
    if (idx < 0 || idx >= ADB_MAX_CHAN) return;
    c = &a->ch[idx];
    c->used = 0;
    c->closed = 1;
    c->remote_id = -1;
    c->service[0] = 0;
    /* 保留 rx_head / rx_len / g_rx[idx] —— 已收到的数据不能凭空消失 */
}

int adb_send(ADB *a, int chan, const unsigned char *data, int len)
{
    ADB_CHAN *c;
    int off = 0;

    if (chan < 1 || chan > ADB_MAX_CHAN)
        return -2;
    c = &a->ch[chan - 1];
    if (!c->used || c->closed)
        return -2;

    while (off < len) {
        int chunk = len - off;
        if ((unsigned int)chunk > a->maxdata)
            chunk = (int)a->maxdata;

        if (send_msg(a, ADB_WRTE, (unsigned int)chan,
                     (unsigned int)c->remote_id, data + off, chunk) < 0)
            return -1;

        /* ADB 是应答式的：发完必须等 OKAY，否则对端不会继续收。
         * 用逐包应答而不是流水线，实现简单且不会出错 —— 少量吞吐损失
         * 在 USB 上无关紧要。 */
        if (wait_okay(a, (unsigned int)chan, 8000) < 0)
            return -1;

        off += chunk;
    }
    return 0;
}

/* 诊断用：所有通道接收缓冲的容量总和（字节）。用来观察是否持续增长。 */
int adb_rx_cap_total(void)
{
    int i, t = 0;
    for (i = 0; i < ADB_MAX_CHAN; i++) t += g_rxcap[i];
    return t;
}

int adb_pump(ADB *a, int timeout_ms)
{
    unsigned int cmd, a0, a1;
    unsigned char *buf;
    int len, r, n = 0;

    /* ★★ 这个缓冲【只分配一次】，绝不能每次都 malloc/free。
     *
     *   adb_pump 在转发循环里每秒被调用上百次，而它原来每次都
     *   malloc(maxdata+64) —— 在这台车机上就是 256KB × 100 次/秒 ≈ 25MB/s
     *   的分配/释放抖动。WinCE 的堆没有好的碎片整理，跑上一两分钟
     *   就会把堆掏空，接着就是随机崩溃。
     *   现场（2026-11-07 13:55）：画面正常跑了约 45 秒、解出 43 帧之后
     *   程序直接消失，没有任何错误日志 —— 典型的堆被耗尽/写坏。
     *
     *   这里改成文件级、只增不减的缓冲，与 a->maxdata 对齐。 */
    if (g_pumpcap < (int)a->maxdata + 64) {
        unsigned char *nb = (unsigned char *)realloc(g_pumpbuf,
                                                     (size_t)a->maxdata + 64);
        if (!nb) return -2;
        g_pumpbuf = nb;
        g_pumpcap = (int)a->maxdata + 64;
    }
    buf = g_pumpbuf;

    for (;;) {
        /* 收到一包之后不再阻塞等下一包（传 0 = 不等待，见 recv_msg 的约定）。
         * 这里不要传极小正数：那会让设备读反复超时，
         * 而每次超时都会在驱动里留下一个收不回的挂起读。 */
        r = recv_msg(a, &cmd, &a0, &a1, buf, (int)a->maxdata + 64, &len,
                     n == 0 ? timeout_ms : 0);
        if (r == 0)
            break;                     /* 本轮没数据：正常情况，不是错误 */
        if (r == 2) { timeout_ms = 0; continue; }   /* 超大包已丢弃 */
        if (r == -1) return n > 0 ? n : -1;
        if (r == -2) return -2;

        if (cmd == ADB_WRTE || cmd == ADB_CLSE) {
            if (handle_msg(a, cmd, a0, a1, buf, len) < 0)
                return -1;
            n++;
        }
        timeout_ms = 0;                /* 收到一个后不再阻塞等下一个 */
    }
    return n;
}

/* ── shell 服务 ── */
int adb_run_shell(ADB *a, const char *cmd, char *out, int cap, int timeout_ms)
{
    char service[300];
    int  id, used = 0, waited = 0;
    unsigned char buf[4096];
    int  sl, n;

    if (!a || !cmd || !out || cap <= 0)
        return -2;
    out[0] = 0;

    sl = (int)strlen(cmd);
    if (6 + sl >= (int)sizeof(service))
        return -2;
    memcpy(service, "shell:", 6);
    memcpy(service + 6, cmd, (size_t)sl);
    service[6 + sl] = 0;

    id = adb_open(a, service);
    if (id < 0)
        return id;              /* 负值如实往外传，调用方必须检查 */

    /* 命令的输出会以 WRTE 陆续到达，命令结束时对端发 CLSE。
     * 这里一边收一边等，直到通道关闭或超时。 */
    while (waited < timeout_ms) {
        int r = adb_pump(a, 100);
        if (r < 0)
            break;
        for (;;) {
            n = adb_recv(a, id, buf, (int)sizeof(buf));
            if (n <= 0)
                break;
            if (used + n < cap - 1) {
                memcpy(out + used, buf, (size_t)n);
                used += n;
                out[used] = 0;
            }
        }
        if (adb_chan_closed(a, id))
            break;
        waited += 100;
    }

    adb_close_chan(a, id);
    return 0;
}

/* 大小写不敏感的子串查找。
 * ⚠ 这里必须是真的子串匹配，不能写成"每个字符都能在包名里找到" ——
 *   后者是子序列匹配，会把 com.example.facility 这种包名误判成 CarLife
 *   （c/a/r/l/i/f/e 全都在里面）。这个错我写完就自查出来了，
 *   并把那个误判案例固定进了测试。 */
static int ci_contains(const char *hay, const char *needle)
{
    int i, j;
    for (i = 0; hay[i]; i++) {
        for (j = 0; needle[j]; j++) {
            char a = hay[i + j], b = needle[j];
            if (a >= 'A' && a <= 'Z') a += 32;
            if (b >= 'A' && b <= 'Z') b += 32;
            if (a != b) break;
        }
        if (!needle[j]) return 1;
    }
    return 0;
}

int adb_find_carlife_pkg(const char *pm_output, char *out, int cap)
{
    /* 按优先级找：先找 CarLife 本身，再找 vivo 的 Jovi InCar。
     * pm 的输出形如 "package:com.baidu.carlife"。 */
    static const char *keys[] = {
        /* ① 百度 CarLife 本体 —— 优先找它。
         * vivo Jovi InCar / OPPO 车联 / 小米 CarWith 这三家虽然各有自己的壳，
         * 但它们都靠【百度 CarLife 组件】跟车机对话，那个组件的包名就是它。
         * 百度自己的车机程序也只认这一个（am start -n com.baidu.carlife/...）。*/
        "com.baidu.carlife",
        "carlife",
        /* ② 各家自己的壳。顺序放在百度之后：有组件就用组件，没有才用壳。 */
        "joviincar", "jovi.incar",            /* vivo   */
        "carlink",                            /* OPPO 车联 / 小米 CarWith 常用词 */
        "carwith",                            /* 小米   */
        "oppo.car", "coloros.car",            /* OPPO   */
        "miui.car",                           /* 小米   */
        "incar", "carbit", "hicar"            /* 兜底，含华为 */
    };
    const char *p;
    int k;

    if (!pm_output || !out || cap <= 0)
        return -1;
    out[0] = 0;

    for (k = 0; k < (int)(sizeof(keys) / sizeof(keys[0])); k++) {
        p = pm_output;
        while ((p = strstr(p, "package:")) != 0) {
            const char *e;
            int len;
            p += 8;
            e = p;
            while (*e && *e != '\r' && *e != '\n') e++;
            len = (int)(e - p);

            /* 在包名里做大小写不敏感的子串匹配 */
            if (len > 0 && len < 200) {
                char name[208];
                if (len >= (int)sizeof(name)) { p = e; continue; }
                memcpy(name, p, (size_t)len);
                name[len] = 0;

                if (ci_contains(name, keys[k])) {
                    if (len >= cap) len = cap - 1;
                    memcpy(out, name, (size_t)len);
                    out[len] = 0;
                    return 0;
                }
            }
            p = e;
        }
    }
    return -1;
}

/* 主动关掉一条通道（本地 socket 断开时用） */
int adb_close_chan(ADB *a, int chan)
{
    ADB_CHAN *c;

    if (chan < 1 || chan > ADB_MAX_CHAN)
        return -2;
    c = &a->ch[chan - 1];
    if (!c->used)
        return 0;

    if (!c->closed && c->remote_id >= 0)
        send_msg(a, ADB_CLSE, (unsigned int)chan,
                 (unsigned int)c->remote_id, 0, 0);

    if (g_rx[chan - 1]) { free(g_rx[chan - 1]); g_rx[chan - 1] = 0; }
    g_rxcap[chan - 1] = 0;
    c->rx_len = 0;
    c->rx_head = 0;

    /* 不立刻 memset：CLSE 响应还在路上，槽位立刻复用会导致旧消息串到新通道 */
    c->closing  = 1;
    c->used     = 1;
    c->reuse_ms = GetTickCount() + 600;
    return 0;
}

void adb_reap_closing(ADB *a)
{
    int i;
    if (!a) return;
    for (i = 0; i < ADB_MAX_CHAN; i++) {
        ADB_CHAN *c = &a->ch[i];
        if (c->used && c->closing && GetTickCount() >= c->reuse_ms) {
            memset(c, 0, sizeof(*c));
        }
    }
}

int adb_recv(ADB *a, int chan, unsigned char *out, int cap)
{
    ADB_CHAN *c;
    int avail, n;

    if (chan < 1 || chan > ADB_MAX_CHAN)
        return -2;
    c = &a->ch[chan - 1];
    if (!c->used || c->closing)
        return -2;
    if (c->closed && c->rx_head >= c->rx_len)
        return -1;                              /* 已关且没剩数据 */

    avail = c->rx_len - c->rx_head;
    if (avail <= 0)
        return 0;

    n = avail < cap ? avail : cap;
    memcpy(out, g_rx[chan - 1] + c->rx_head, (size_t)n);
    c->rx_head += n;
    return n;
}

int adb_chan_closed(ADB *a, int chan)
{
    if (chan < 1 || chan > ADB_MAX_CHAN)
        return 1;
    return a->ch[chan - 1].closed;
}

unsigned int adb_maxdata(const ADB *a)
{
    return a->maxdata;
}

/* ══════════════════════════════════════════════════════════════════════════
 * SYNC 服务：把文件推到手机（ADB 的文件传输协议）
 *
 * ══ 为什么需要这个 ══
 *
 *   这台车机上真正能用的那个实现（cgal/BDCarlife/CECarLife.exe）里，
 *   字符串明确写着它做这些事：
 *
 *       sync:                                  ← 就是这个服务
 *       SEND    /data/local/tmp/bdsc,33206DATA  ← 推手机端守护进程
 *       shell:chmod 777 /data/local/tmp/bdsc
 *       shell:/data/local/tmp/bdsc              ← 然后在手机上执行它
 *
 *   也就是说：光用 am start 拉起 App 可能不够 —— 手机端的 CarLife
 *   可能要靠这个 bdsc 才开始监听 7240。而我们之前只有 shell: 和 tcp:，
 *   没有 sync:，所以这一步做不了。
 *
 * ══ SYNC 协议（全部小端，与 ADB 一致）══
 *
 *   SEND: "SEND" + pathlen(LE32) + "path\0"     → 应答 "OKAY" 或 "FAIL"+len+msg
 *   DATA: "DATA" + len(LE32) + payload          → 应答 "OKAY"
 *   DONE: "DONE" + mtime(LE32)                  → 应答 "OKAY"，再一个 "OKAY" 结束
 *
 *   所有包都是 8 字节头（4 字节 ID + 4 字节长度）。
 * ══════════════════════════════════════════════════════════════════════════ */

static void put_le32_adb(unsigned char *p, unsigned int v)
{
    p[0] = (unsigned char)(v);
    p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16);
    p[3] = (unsigned char)(v >> 24);
}

/* 等一条 8 字节以内的应答（OKAY/FAIL），返回 0 = OKAY，-1 = FAIL/超时 */
static int sync_wait_okay(ADB *a, int id, int timeout_ms)
{
    /* 直接复用 wait_okay：它专门等「指定本地通道的 OKAY」，
     * 期间收到别的包会顺手处理，不会把我们要等的应答吃掉。
     * ⚠ 之前这里自己用 adb_pump + adb_recv 拼了一个，结果 OKAY 被
     *   handle_msg 的 default 分支直接丢弃，永远等不到 —— 主机端到端
     *   测试抓到的就是这个（SEND 明明送到了，却一直超时）。 */
    (void)timeout_ms;
    return wait_okay(a, (unsigned int)id, 5000);
}

int adb_sync_push(ADB *a, const char *remote, const unsigned char *data, int len,
                  int mode, int timeout_ms)
{
    unsigned char hdr[8];
    int id, plen, off = 0;

    if (!a || !remote || !data || len < 0) return -2;
    if (!remote[0]) return -2;

    id = adb_open(a, "sync:");
    if (id < 0) {
        SYNC_LOG("SYNC: 打开 sync: 服务失败 id=%d", id);
        return id;
    }
    SYNC_LOG("SYNC: sync: 通道已开 id=%d，准备发 SEND 路径=%s 长度=%d", id, remote, len);

    /* ① SEND：8 字节头 + 路径（含结尾 \0），**必须放在同一个 WRTE 里发**。
     *
     * ⚠⚠ 这条踩过：原来分成两次 adb_send（先 8 字节头，再路径），
     *   结果主机端到端测试里 adbd 桩根本不应答 —— 因为 SYNC 协议是
     *   「一个请求一个 WRTE」，拆开之后对端看到半截 SEND 不知道要等多久，
     *   而我们的 wait_okay 又已经在等应答，两边就互相等死（超时）。
     *   真实 adbd 大概率也是同样行为。 */
    plen = (int)strlen(remote) + 1;
    {
        unsigned char pkt[8 + 512];
        if (plen > 500) return -2;
        memcpy(pkt, "SEND", 4);
        put_le32_adb(pkt + 4, (unsigned int)plen);
        memcpy(pkt + 8, remote, (size_t)plen);
        if (adb_send(a, id, pkt, 8 + plen) < 0) {
            SYNC_LOG("SYNC: 发送 SEND 失败");
            adb_close_chan(a, id); return -3;
        }
    }
    /* ★ 不需要在这里再等 OKAY —— adb_send 内部每个 WRTE 已经等过一个了。
     *   原来这里又等一次，结果第二个 OKAY 永远等不到（超时 → 判失败），
     *   而实际上 SEND 早就被对端接受了（假手机日志里路径已正确解析）。
     *   这个重复等待是主机端到端测试抓出来的。 */
    SYNC_LOG("SYNC: SEND 已被接受，开始发数据 %d 字节", len);

    /* ② DATA：分块发，每块等一个 OKAY。
     *    块大小取 4096：太小效率低，太大有些 adbd 会拒。 */
    while (off < len) {
        int n = len - off;
        if (n > 4096) n = 4096;
        /* 同样：头和负载合成一个 WRTE。
         * ★ 缓冲用堆而不是栈：8+4096 字节在车上这种小栈环境里很容易溢出
         *   （栈溢出在 WinCE 上表现为数据错乱或直接重启，极难定位）。
         *   分配失败时退回 512 字节小块。 */
        {
            unsigned char *pkt = (unsigned char *)malloc((size_t)(8 + n));
            int chunk = n;
            if (!pkt) {
                pkt = (unsigned char *)malloc(8 + 512);
                chunk = 512;
                if (!pkt) { adb_close_chan(a, id); return -5; }
            }
            if (chunk > n) chunk = n;
            memcpy(pkt, "DATA", 4);
            put_le32_adb(pkt + 4, (unsigned int)chunk);
            memcpy(pkt + 8, data + off, (size_t)chunk);
            n = chunk;
            if (adb_send(a, id, pkt, 8 + n) < 0) {
                free(pkt);
                SYNC_LOG("SYNC: DATA 块发送失败（第 %d 字节处，块长 %d）", off, n);
                adb_close_chan(a, id);
                return -5;
            }
            free(pkt);
        }
        off += n;
    }

    /* ③ DONE：带 mtime（这里用 0，adbd 会自己填），然后收两个 OKAY */
    memcpy(hdr, "DONE", 4);
    put_le32_adb(hdr + 4, 0);
    if (adb_send(a, id, hdr, 8) < 0) { adb_close_chan(a, id); return -6; }
    /* DONE 之后 adbd 会回两个 OKAY（一个给 DONE，一个给 sync 会话结束）；
     * 第一个已经被 adb_send 收掉了，这里等第二个。 */
    sync_wait_okay(a, id, 3000);

    adb_close_chan(a, id);
    (void)mode;                         /* 权限靠后续 chmod 777，见 CECarLife 的做法 */
    (void)timeout_ms;
    return 0;
}
