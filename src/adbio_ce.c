/* adbio_ce.c — 见 adbio_ce.h。 */
#include "adbio_ce.h"
#include "cllog.h"

#include <string.h>

#include <stdio.h>

/* ⚠ 重叠 I/O 这三个 API 在 WinCE 6 的 coredll 里都有，但不同版本的
 *   mingw32ce 头文件声明不全（GCC14 下漏声明会直接报错，不是警告）。
 *   按原样补一份声明：与 SDK 里的原型逐字一致，重复声明在 C 里是合法的。 */
/* 本机 tcc 语法检查用的桩头（tools/hostinc）里没有 OVERLAPPED，
   那里整段重叠 I/O 代码都不参与编译；真机交叉编译才会走到。 */
/* ⚠ 除了 stub 头，host 测试（-DCL_HOST_TEST）也要跳过整段重叠 I/O：
 *   测试用的兼容层里没有 OVERLAPPED / CreateEventW / CancelIo 这些，
 *   而 host 测试本身也不模拟异步完成，跳过它对验证结果毫无影响。 */
#if !defined(CL_WINDEF_STUB_H) && !defined(CL_HOST_TEST)
#define CL_HAVE_OVERLAPPED 1
#ifndef FILE_FLAG_OVERLAPPED
#define FILE_FLAG_OVERLAPPED 0x40000000
#endif
/* ⚠ CancelIo / GetOverlappedResult 在 cegcc 的 WinCE 导入库里【没有】——
 *   静态引用会直接链接失败（实测：undefined reference to `CancelIo'）。
 *   所以：
 *     · CancelIo 改成运行时从 coredll 里取（取不到就退化成"不撤销"）
 *     · 传输字节数直接读 OVERLAPPED.InternalHigh，不调 GetOverlappedResult */
typedef BOOL (WINAPI *PFN_CANCELIO)(HANDLE);

static PFN_CANCELIO get_cancelio(void)
{
    static PFN_CANCELIO fn;
    static int tried;
    if (!tried) {
        HMODULE m;
        tried = 1;
        m = GetModuleHandleW(L"coredll.dll");
        if (m) fn = (PFN_CANCELIO)GetProcAddress(m, L"CancelIo");
    }
    return fn;
}
#endif

static HANDLE g_h  = INVALID_HANDLE_VALUE;   /* 读用（也是默认写用）*/
/* ★ 写专用句柄。
 *
 *   这台机的 adb 驱动是【半双工】的：一个线程阻塞在 ReadFile 里时，
 *   另一个线程的 WriteFile 拿不到通道。现场日志对得死死的：
 *       33.579 [转发] 正在为 tcp:7240 打开 ADB 通道 ...
 *       （之后 35 秒一个字都没有，连"结果 id=" 都没打出来）
 *   也就是那条 OPEN 的写调用一直卡在驱动里没返回。
 *
 *   如果驱动允许对同一个设备再开一个句柄，就让【读用一个、写用一个】，
 *   两个方向各走各的句柄，半双工的限制就绕开了。
 *   能不能开得成，打开时打日志说明（开不成就是单实例驱动）。 */
static HANDLE g_hw = INVALID_HANDLE_VALUE;

/* ★ 设备是不是以「重叠 I/O」方式打开的。
 *
 *   为什么非试这个不可：这台驱动是严格半双工的 —— 只要有一次 ReadFile
 *   在飞行中，第二个线程的 WriteFile 就永远拿不到通道（现场已两次证实：
 *   一次是 CNXN 写失败，一次是 OPEN 的 24 字节写卡死）。
 *   而普通的 ReadFile 是【无超时阻塞】的，读线程一进去就出不来，
 *   写永远等不到机会。
 *
 *   重叠 I/O 能解：ReadFile 只把请求挂上去立刻返回 ERROR_IO_PENDING，
 *   我们等一个事件，超时就 CancelIo 把读撤回来 —— 读就不再是"永久占坑"。
 *   驱动不支持的话 CreateFile 会失败，我们退回原来的同步方式。 */
static int g_ov;        /* 1 = 重叠打开成功 */
/* 1 = 有一层读正挂在驱动里（重叠挂起中）。
 * 写之前先把它撤回来 —— 现场铁证：读线程一起，24 字节的 OPEN 写就再也不返回。 */
static volatile LONG g_read_pending;
/* 1 = 有线程要写，读线程必须先让路（见 ce_write 里的说明）。 */
static volatile LONG g_write_wanted;
static HANDLE g_rdev;   /* 读用的重叠事件（懒创建）*/
static HANDLE g_wev;    /* 写用的重叠事件（懒创建）*/

/* 设备句柄能不能"当事件等"（有数据就置位）：-1 未知 / 1 可以 / 0 不行。
 *
 * ★ 为什么值得试：这颗驱动【不支持重叠读】（异步一读就返回错误 6），
 *   CancelIo 也取不到，所以超时参数在同步 ReadFile 上完全无效 ——
 *   没数据时一次读能卡 30~90 秒。而 adbproxy 的主循环是「先 flush 再读」
 *   的串行结构，这一卡整条转发就停住：本地 accept 不做、待发数据不 flush、
 *   统计也不更新。现场表现是「手机在推、车机没画面、拔线才吐出一帧」
 *   （拔线让读返回，积压那一帧才被写出去）。
 *
 *   WinCE 的流设备驱动【有可能】把句柄做成可等待对象（有数据就置位），
 *   那就能用 WaitForSingleObject 做有界读 —— 效果等同重叠 I/O，
 *   却不需要驱动支持异步。成不成完全看这颗驱动，所以这里做成
 *   「先探、成了就用、不成退回原样」，并把结论写进日志。
 *   退回去时行为与现在完全一致，不会比现在更差。 */
static volatile int g_waitable = -1;
static volatile int g_wait_probes;   /* 连续"等超时"次数（用来判定不可等待）*/
static volatile DWORD g_last_read_ms; /* 上一次阻塞读花了多少毫秒（判断"这颗驱动会不会卡"）*/

static WCHAR  g_name[64];

/* ── 诊断计数 ──
 * 现场只有一次机会，所以每个失败点都要留下数字证据：
 * 到底是「写不进去」、「读不出来」、还是「读得到但此刻没数据」。
 * 这三种以前全都塌成同一个 -1，现场根本分不清。 */
static unsigned long g_in_bytes;      /* 累计读到的字节 */
static unsigned long g_out_bytes;     /* 累计写出的字节 */
static unsigned long g_err_read;      /* ReadFile 真失败次数 */
static unsigned long g_err_write;     /* WriteFile 真失败次数 */
static unsigned long g_no_data;       /* ReadFile 成功但 0 字节（暂时没数据） */
static unsigned long g_last_err;      /* 最近一次失败的错误码 */
static unsigned long g_wr_zero;       /* WriteFile 成功但写了 0 字节的次数 */
static int           g_fatal;         /* 设备已确认消失，句柄该丢了 */

/* 这个错误码是不是「设备真的没了」。
 * 只有这几种才允许把句柄判死；其余的（尤其是「现在没数据」）都必须继续等。 */
static int err_is_fatal(DWORD e)
{
    return (e == ERROR_DEV_NOT_EXIST || e == ERROR_BAD_UNIT ||
            e == ERROR_INVALID_HANDLE || e == ERROR_ACCESS_DENIED);
}

/* ══════════════════════════════════════════════════════════════════════════
 *  读线程 + 环形缓冲  —— 本文件最要紧的一块
 *
 *  ⚠⚠ 为什么非这样不可（这是现场日志实证出来的，不是设计洁癖）：
 *
 *    现场日志（carlife-log.txt）里每一轮都是同一个形状：
 *        [123.4] 转发线程已启动
 *        [189.6] getprop sys.usb.config = [mtp,adb]      ← 第一条 shell 用了 66 秒
 *        [189.6] 后面 5 条 getprop + 3 条 pm list 全部【秒失败】
 *        [195.0] 转发器 | ADB 通道断了（错误 -2）
 *
 *    66 秒不是手机慢 —— 是【我们自己把它卡住了】：
 *      · 这台车机的 ADB 驱动 ReadFile 是【阻塞】的，而且它自己要等很久才返回；
 *      · 转发线程每 10 毫秒就调一次 adb_pump(&g_adb, 0)，
 *        而那句调用【是握着 ADB 锁的】（adbproxy.c 里 ADBP_LOCK/UNLOCK 夹着它）；
 *      · 传入的「超时 0」根本不管用 —— ReadFile 照样阻塞几十秒。
 *    于是转发线程一握锁就是几十秒，会话线程要发的 shell 命令全被挡在锁外。
 *    等那次阻塞读终于返回，USB 管道已经被拖进错误状态：
 *    之后每次写都「成功但写了 0 字节」（所以"写失败 0 次"却秒退 -1），
 *    最后整条流对不齐 → 错误 -2。
 *
 *  改成现在这样之后：
 *    · 读线程【独占设备做阻塞读】，读到就往环形缓冲放；
 *    · 应用层的 ce_read 只从环形缓冲取 —— 【永远是有界的】，不可能再阻塞几十秒；
 *    · 读线程【不碰 ADB 锁】，所以锁的持有时间不再受设备影响。
 * ══════════════════════════════════════════════════════════════════════════ */
#define RCAP (512 * 1024)

static unsigned char     g_rbuf[RCAP];
static volatile int      g_rlen;            /* 缓冲里还剩多少字节 */
static volatile int      g_rhead;
static volatile int      g_rstop;           /* 让读线程退出 */
static volatile int      g_rdead;           /* 读线程已经退出 */
static volatile int      g_rdrop;           /* 因为缓冲满丢过的次数 */
/* 外面已经放弃等读线程、句柄交给它自己关（见 adbio_ce_close 的说明） */
static volatile int      g_close_on_exit;
/* 上一次 open 是不是真的新开了句柄（读一次即清零） */
static volatile int      g_opened_fresh;
/* 读线程侧的诊断计数：只有它能回答「设备到底在吐什么」 */
static unsigned long     g_rbytes;         /* 读线程累计读到的字节 */
static unsigned long     g_rreads;
static int               g_rburst;      /* 连读次数（用于限速）*/         /* 读线程 ReadFile 成功返回的次数 */
static unsigned long     g_rmax;           /* 单次读到的最大字节数 */
static HANDLE            g_rthr;
static DWORD             g_rtid;
static HANDLE            g_rev;             /* 有数据时置位（自动复位） */
static CRITICAL_SECTION  g_rlock;
static int               g_rlock_ready;

static void ring_lock_init(void)
{
    if (!g_rlock_ready) {
        InitializeCriticalSection(&g_rlock);
        g_rlock_ready = 1;
    }
}

static void ring_reset(void)
{
    ring_lock_init();
    EnterCriticalSection(&g_rlock);
    g_rhead = 0;
    g_rlen  = 0;
    LeaveCriticalSection(&g_rlock);
    g_rdrop = 0;
}

static int ring_get(unsigned char *out, int cap)
{
    int n = 0;
    if (!g_rlock_ready) return 0;
    EnterCriticalSection(&g_rlock);
    if (g_rlen > 0) {
        int first;
        n = g_rlen;
        if (n > cap) n = cap;
        first = RCAP - g_rhead;
        if (first > n) first = n;
        memcpy(out, g_rbuf + g_rhead, (size_t)first);
        if (n > first)
            memcpy(out + first, g_rbuf, (size_t)(n - first));
        g_rhead = (g_rhead + n) % RCAP;
        g_rlen -= n;
    }
    LeaveCriticalSection(&g_rlock);
    return n;
}

static void ring_put(const unsigned char *d, int n)
{
    int chunk;

    /* ⚠⚠ 满了就【丢】，绝不在这里等 —— 这是上一版把整个程序卡死的地方。
     *
     *   上一版写的是「满了就 Sleep(2) 再试」，也就是一个 while 死循环。
     *   后果是连锁的，而且非常隐蔽：
     *     读线程一旦进到这个循环，就【再也回不到外层】→ 永远看不到 g_rstop
     *     → g_rdead 永远是 0 → 句柄永远收不了尾 → 下一轮永远开不了设备。
     *   现场日志（carlife-log.txt）把它记得清清楚楚：
     *     · 「环形缓冲还剩 524288 字节（容量 524288）」—— 一直满着
     *     · 「缓冲满丢过 38068 次」一路涨到 393417 次，约 300 次/秒
     *     · 从第 35 秒起，后面 1242 秒全是「上一个 ADB 句柄还在收尾」
     *
     *   丢数据是对的：这是一条我们跟不上的字节流，丢掉远好过卡死。
     *   丢的时候【挤掉最老的】，保留最新的 —— 反正已经对不齐了，
     *   留着新鲜的数据至少还能让协议层尽快重新同步。 */
    if (n > RCAP) {                       /* 比缓冲还大：只留最后 RCAP 字节 */
        d += (n - RCAP);
        n  = RCAP;
    }

    EnterCriticalSection(&g_rlock);

    if (n > RCAP - g_rlen) {
        int need = n - (RCAP - g_rlen);
        g_rhead = (g_rhead + need) % RCAP;
        g_rlen -= need;
        g_rdrop++;
    }
    chunk = n;

    if (chunk > 0) {
        int tail  = (g_rhead + g_rlen) % RCAP;
        int first = RCAP - tail;
        if (first > chunk) first = chunk;
        memcpy(g_rbuf + tail, d, (size_t)first);
        if (chunk > first)
            memcpy(g_rbuf, d + first, (size_t)(chunk - first));
        g_rlen += chunk;
    }

    LeaveCriticalSection(&g_rlock);

    if (g_rev)
        SetEvent(g_rev);
}

/* 读线程：唯一碰设备做读的地方。
 * 它【只】做「读 → 放进环形缓冲」，不碰 ADB 锁、不做任何协议解析。 */
/* 有界读：最多等 timeout_ms。
 * 返回 1 = 读到（*got 为字节数，可能为 0）；0 = 超时没数据；-1 = 出错。 */
static int dev_read_bounded(HANDLE h, unsigned char *buf, int len,
                            DWORD timeout_ms, DWORD *got_out)
{
    DWORD got = 0;

    *got_out = 0;
    if (h == INVALID_HANDLE_VALUE) return -1;

#ifndef CL_HAVE_OVERLAPPED
    (void)timeout_ms;
    if (!ReadFile(h, buf, (DWORD)len, &got, NULL)) return -1;
    *got_out = got;
    return 1;
#else
    if (!g_ov) {
        if (!ReadFile(h, buf, (DWORD)len, &got, NULL)) return -1;
        *got_out = got;
        return 1;
    }

    {
        OVERLAPPED ov;
        BOOL ok;
        DWORD wr, e;

        if (g_rdev == NULL) g_rdev = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (g_rdev == NULL) return -1;

        memset(&ov, 0, sizeof(ov));
        ov.hEvent = g_rdev;
        ResetEvent(g_rdev);

        /* 写优先：有写在等，就先别抢管道 */
        while (InterlockedCompareExchange(&g_write_wanted, 1, 1) && !g_rstop)
            Sleep(2);

        InterlockedExchange(&g_read_pending, 1);
        ok = ReadFile(h, buf, (DWORD)len, &got, &ov);
        if (!ok) {
            e = GetLastError();
            if (e != ERROR_IO_PENDING) {
                InterlockedExchange(&g_read_pending, 0);
                return -1;                             /* 驱动不认重叠，直接报错 */
            }
            wr = WaitForSingleObject(g_rdev, timeout_ms);
            if (wr == WAIT_TIMEOUT) {
                PFN_CANCELIO fn = get_cancelio();
                if (fn) fn(h);                          /* 把这次读撤回来，让写有机会 */
                InterlockedExchange(&g_read_pending, 0);
                return 0;
            }
            got = (DWORD)ov.InternalHigh;                /* 重叠完成：字节数在这里 */
        }
        InterlockedExchange(&g_read_pending, 0);
        if (got > (DWORD)len) got = (DWORD)len;
        *got_out = got;
        return 1;
    }
#endif
}

static DWORD WINAPI reader_thread(LPVOID p)
{
    unsigned char tmp[4096];
    /* ⚠ 句柄是【按值传进来】的，不是去读全局变量。
     *   这一点很关键：万一这个线程被丢下不管（它卡在 ReadFile 里出不来），
     *   外面会去开一个新句柄；如果线程退出时读的是全局变量，
     *   它就会把【新句柄】关掉。按值传参之后，它手里永远是它自己那一个。 */
    HANDLE        h = (HANDLE)p;

    while (!g_rstop && h != INVALID_HANDLE_VALUE) {
        DWORD got = 0;
        int rr = dev_read_bounded(h, tmp, (int)sizeof(tmp), 100, &got);

        if (rr > 0) {
            /* 防御一下：驱动万一回了个离谱的字节数，别把栈读穿 */
            if (got > (DWORD)sizeof(tmp))
                got = (DWORD)sizeof(tmp);
            if (got > 0) {
                g_rbytes += got;
                g_rreads++;
                if ((unsigned long)got > g_rmax)
                    g_rmax = (unsigned long)got;
                ring_put(tmp, (int)got);

                /* ★★ 必须限速，否则会把整台车机拖死。
                 *
                 *   现场日志（2026-11-06）：
                 *      读线程:读次数:239084 读到字节:979284144 丢弃:238955
                 *   11 秒内读了 979 MB —— 239084 次 × 4096 字节。
                 *   也就是说驱动进入了「无限吐垃圾」的状态，读线程满速空转，
                 *   把 CPU 和内存带宽全占掉。车机上表现为整个界面卡死，
                 *   而日志里只看到一串疯狂增长的计数。
                 *
                 *   正常 ADB 流量远到不了这个量级（视频 768x432 每秒也就
                 *   几十 KB）。所以每读一批就主动让出一点时间：
                 *   既不会拖慢正常传输，又能保证垃圾数据不会把机器打死。 */
                if (++g_rburst >= 32) {
                    g_rburst = 0;
                    Sleep(2);            /* 32 次读（~128KB）让出 2ms */
                }
            } else {
                Sleep(5);            /* 驱动是「非阻塞」的话走这里，别空转 */
            }
        } else if (rr == 0) {
            /* 超时没数据：说明刚才那次读已经撤回来了，写现在有机会插进来 */
        } else {
            DWORD e = GetLastError();
            g_last_err = e;
            if (err_is_fatal(e)) {
                g_fatal = 1;
                g_err_read++;
                break;
            }
            /* 非致命：这台驱动读不到东西时会阻塞很久，走到这里说明
             * 它是立刻返回的（另一种驱动风格）。歇一下再读，别把 CPU 打满。 */
            Sleep(20);
        }
    }

    /* 只有「外面已经放弃等我们了」这种情况，才由我们负责关句柄 */
    if (g_close_on_exit) {
        if (h != INVALID_HANDLE_VALUE)
            CloseHandle(h);
        g_close_on_exit = 0;
    }

    g_rdead = 1;
    if (g_rev)
        SetEvent(g_rev);             /* 叫醒还等在那儿的人 */
    /* ⚠ 这里【不要】动 g_rthr：线程句柄是内核对象，丢了就泄漏一个。
     *   由 adbio_ce_close 统一 WaitForSingleObject + CloseHandle。 */
    return 0;
}

static void reader_start(void)
{
    ring_reset();
    if (!g_rev)
        g_rev = CreateEventW(NULL, FALSE, FALSE, NULL);   /* 自动复位；失败也不致命 */
    g_rstop         = 0;
    g_rdead         = 0;
    g_close_on_exit = 0;
    g_rbytes = 0; g_rreads = 0; g_rmax = 0;
    g_rthr = CreateThread(NULL, 0, reader_thread, (LPVOID)g_h, 0, &g_rtid);
}

void adbio_ce_ring(int *used, int *cap, unsigned long *drops)
{
    if (used)  *used  = g_rlen;
    if (cap)   *cap   = RCAP;
    if (drops) *drops = g_rdrop;
}

void adbio_ce_reader_stats(unsigned long *bytes, unsigned long *reads,
                           unsigned long *maxone)
{
    if (bytes)  *bytes  = g_rbytes;
    if (reads)  *reads  = g_rreads;
    if (maxone) *maxone = g_rmax;
}

int adbio_ce_reader_alive(void)
{
    return (g_rthr != 0 && !g_rdead);
}

int adbio_ce_was_fresh(void)
{
    int f = g_opened_fresh;
    g_opened_fresh = 0;
    return f;
}

/* 手写的宽字符串拷贝。
 * ⚠ 刻意不用 lstrcpynW / lstrcpyW：手上的 COREDLL 导出表里没有它们
 *   （只有 lstrcmpW / lstrcmpiW）。虽然本次链接通过了，但一旦真机上缺这个
 *   导出，程序会「一点就闪退」—— 这种代价太大，不值得为省一个循环去赌。
 *   手写 8 行的循环，行为完全确定。 */
/* ══ 安全写入 reason 缓冲（不依赖 sprintf 的边界检查）══
 *
 * ★ 为什么必须改：原来这里是
 *       sprintf(reason, "已打开 ADB 设备 %ls", g_cands[i]);
 *   完全没有看 reason_cap。当前调用方给的是 256 字节、设备名也短，
 *   所以暂时不会出事；但只要将来有人传一个小缓冲（比如 32 字节），
 *   这里就直接把栈写穿 —— 在车机上表现为「一开程序就崩」或随机重启，
 *   而崩溃点和真正的错误位置毫不相干，极难查。
 *
 *   手写版本：只往 cap-1 处为止写，绝不越界。 */
static void put_reason_str(char *out, int cap, const char *pre, const WCHAR *w)
{
    int p = 0, k;
    if (!out || cap <= 0) return;
    if (pre) {
        for (k = 0; pre[k] && p < cap - 1; k++) out[p++] = pre[k];
    }
    if (w) {
        for (k = 0; w[k] && p < cap - 1; k++) out[p++] = (char)(w[k] & 0x7F);
    }
    out[p] = 0;
}

static void w_copy(WCHAR *dst, const WCHAR *src, int cap)
{
    int i;
    if (cap <= 0) return;
    for (i = 0; i < cap - 1 && src[i]; i++)
        dst[i] = src[i];
    dst[i] = 0;
}

/* 候选设备名。ADB1: 是这台车机实际在用的名字 —— 两条独立证据：
 *   ① 车机自带 CECarLife.exe 的字符串里就有 "ADB1:"；
 *   ② 车机自带 adb_driver.dll 的注册表值 Name = "ADB1:"。
 * 其余的是常见变体，多试几个不吃亏。 */
static const WCHAR *g_cands[] = {
    L"ADB1:", L"ADB0:", L"ADB2:", L"ADB3:", L"tADB1:", L"ADB:"
};

int adbio_ce_is_open(void)
{
    return g_h != INVALID_HANDLE_VALUE;
}

int adbio_ce_fatal(void)
{
    return g_fatal;
}

void adbio_ce_stats(unsigned long *in_bytes, unsigned long *out_bytes,
                    unsigned long *read_err, unsigned long *write_err,
                    unsigned long *no_data, unsigned long *last_err)
{
    if (in_bytes)  *in_bytes  = g_in_bytes;
    if (out_bytes) *out_bytes = g_out_bytes;
    if (read_err)  *read_err  = g_err_read;
    if (write_err) *write_err = g_err_write;
    if (no_data)   *no_data   = g_no_data;
    if (last_err)  *last_err  = g_last_err;
}

void adbio_ce_stats_reset(void)
{
    g_in_bytes = 0;
    g_out_bytes = 0;
    g_err_read = 0;
    g_err_write = 0;
    g_no_data = 0;
    g_last_err = 0;
    g_wr_zero = 0;
    g_rbytes = 0;
    g_rreads = 0;
    g_rmax = 0;
    g_rdrop = 0;
}

/* 读：只从环形缓冲取，【永远有界】。
 * 真正的阻塞读在 reader_thread 里，这里一秒都不会被设备卡住。 */
static int ce_read(void *ctx, unsigned char *buf, int len, int timeout_ms)
{
    DWORD t0;
    int   n;
    (void)ctx;

    if (g_h == INVALID_HANDLE_VALUE)
        return -1;
    if (len <= 0)
        return 0;

    /* ══ 关键：读线程没启动时，直接用阻塞 ReadFile ══
     *
     * ★★ 为什么必须这样（2026-11-06 实测）：
     *
     *   这台车机的 ADB 驱动【不能同时读写同一个句柄】。
     *   读线程一直阻塞在 ReadFile 里，WriteFile 就拿不到通道 ——
     *   现场日志：
     *       [#00010] ADB 设备已打开
     *       [#00011] CNXN 写设备失败        ← 39 秒后才失败
     *       [#00012] 读线程:读次数:152737 读到字节:625610752
     *   CNXN 根本没发出去，手机自然没收到认证请求，所以【永远不弹窗】。
     *   这和用户撤不撤销 USB 调试授权毫无关系。
     *
     *   探针（probe_v14.c）能通，就是因为它【不并发】：
     *   先阻塞写完 CNXN，再阻塞读应答，全程只有一个方向在动。
     *
     *   所以策略改成：
     *     · 握手阶段（读线程没起）→ 直接用阻塞 ReadFile，和探针一样
     *     · 连接建立后（调 adbio_ce_reader_enable）→ 才起读线程收视频流
     */
    if (!g_rthr) {
        /* ══ 完全按探针的 dev_read_full 来 ══
         *
         * 探针（能通）的写法：
         *     while (got < n) {
         *         if (!ReadFile(g_dev, b + got, n - got, &r, NULL)) return -1;
         *         if (r == 0) return -1;
         *         got += r;
         *     }
         * 就是纯阻塞读，没有任何超时/轮询/缓冲。
         *
         * 上层 read_full 会循环调用，所以这里一次尽量多读一点即可。 */
        DWORD got = 0;
        /* 传 0 时按 30 秒算 —— 这是参考实现在真机上验证过的值，别再改小。
         *
         *   曾经为了「不让读卡住」把它改成 2ms，结果更糟：
         *   这个驱动读超时返回后，内部那个挂起的读【还在】（CancelIo 不可用），
         *   下一次读就被它挡在门外。超时越短，挂起的读堆得越多，越读不到数据。
         *
         *   真正的解法在上层：adbproxy 用「宽限期 + 尽量一次读干净」控制节奏，
         *   保证不会无谓地进到阻塞读里。只要手机在推流，一次读会立刻返回。 */
        /* ⚠ 这里【不能】给 30 秒。
         *
         *   adbproxy 的主循环是「先 flush 待发数据 → 再读设备」的顺序结构。
         *   一旦这次读被驱动按住不放，整个循环就停在那儿：
         *   后面收到的数据既进不了本地 socket，也更新不了统计。
         *   实机现象就是「手机在推、车机没画面、拔线才吐出一帧」——
         *   拔线让读返回，循环转起来，积压的那一帧才被写出去。
         *
         *   200ms 足够让「有数据时一次读干净」，又保证没数据时循环
         *   能按时转回来做别的（flush / accept / 统计）。 */
        DWORD budget = (timeout_ms > 0) ? (DWORD)timeout_ms : 200u;
        DWORD rstart = GetTickCount();
        int rr;

        /* ★★ 先问一句：这个句柄会不会「有数据就置位」？
         *
         *   会 → WaitForSingleObject 就是一颗免费的超时器：没数据时
         *        200ms 就返回，主循环照常转（这正是要的效果）。
         *   不会 → 退回原来的阻塞读，行为与之前完全一致。
         *
         *   ⚠ 只在「上一轮读真的卡过」时才开始试探。
         *   驱动读得快（<=1 秒）时一次都不探，完全没有额外开销 ——
         *   这让这颗慢驱动之外的机器一点行为变化都没有。
         *
         *   判定故意保守：
         *     · 等到过一次 WAIT_OBJECT_0 → 永久认定可等待；
         *     · 连续 3 次超时且一次都没等到过 → 认定不可等待，以后不再试；
         *     · WaitForSingleObject 直接失败 → 立刻认定不可等待。
         *   把"可等待"误判成"不可等待"只是白探 3 次（无害）；
         *   反过来误判会让读永久挂住 —— 那正是现在这个毛病。 */
        if (g_waitable != 0 && g_last_read_ms > 1000u) {
            DWORD wr = WaitForSingleObject(g_h, budget);
            if (wr == WAIT_OBJECT_0) {
                if (g_waitable < 0) {
                    g_waitable = 1;
                    cl_log("ADB: 设备句柄可等待 —— 读超时生效（%u ms），不再一卡几十秒",
                           (unsigned)budget);
                }
                /* 有数据了：下面这次阻塞读会立刻返回 */
            } else if (wr == WAIT_TIMEOUT) {
                if (g_waitable > 0)
                    return 0;               /* 可等待且确实没数据：有界返回 */
                g_wait_probes++;
                if (g_wait_probes >= 3) {
                    g_waitable = 0;
                    cl_log("ADB: 设备句柄不可等待 —— 退回阻塞读（一次可能卡几十秒；"
                           "这是驱动能力，不是程序错）");
                }
                /* 还没判定出来：继续走下面的阻塞读 */
            } else {
                g_waitable = 0;
                cl_log("ADB: WaitForSingleObject 失败（%lu）—— 退回阻塞读",
                       (unsigned long)wr);
            }
        }

        rr = dev_read_bounded(g_h, buf, len, budget, &got);
        g_last_read_ms = GetTickCount() - rstart;
        if (rr < 0) {
            g_last_err = GetLastError();
            g_err_read++;
            if (err_is_fatal(g_last_err)) g_fatal = 1;
            return -1;
        }
        if (rr == 0) return 0;              /* 超时：没数据 */
        if (got == 0) return 0;             /* 没数据（阻塞驱动下基本不会） */
        if (got > (DWORD)len) got = (DWORD)len;
        g_in_bytes += got;
        g_rreads++;
        return (int)got;
    }

    t0 = GetTickCount();

    for (;;) {
        n = ring_get(buf, len);
        if (n > 0) {
            g_in_bytes += (unsigned long)n;
            return n;
        }

        /* 读线程挂了：如实告诉上层（它才知道「设备真的没了」） */
        if (g_rdead)
            return g_fatal ? -1 : 0;

        if (timeout_ms <= 0)
            return 0;                      /* 非阻塞语义：现在没数据就到这 */

        {
            int el = (int)(GetTickCount() - t0);
            int left;

            if (el >= timeout_ms)
                return 0;                  /* 超时 */

            /* 等「有数据」事件，但一次最多等 50 毫秒 ——
             * 这样读线程万一挂了也能很快被发现，不会傻等到超时。 */
            left = timeout_ms - el;
            if (left > 50) left = 50;
            if (g_rev)
                WaitForSingleObject(g_rev, (DWORD)left);
            else
                Sleep((DWORD)left);

            if (ring_get(buf, len) == 0)
                g_no_data++;               /* 记一笔「等了个空」 */
        }
    }
}

/* ══ 写：完全按探针的方式（probe_v14.c 的 dev_write_all）══
 *
 * ★★ 这是「探针能通、主程序不通」的核心差异之一。
 *
 *   探针的写法（能通）：
 *       int sent = 0;
 *       while (sent < n) {
 *           if (!WriteFile(g_dev, b + sent, n - sent, &w, NULL)) break;
 *           if (w == 0) break;
 *           sent += w;
 *       }
 *       return (sent == n) ? 0 : -1;
 *   特点：没有重试上限、没有 Sleep、纯轮询到写完为止。
 *
 *   我之前的写法：最多重试 20 次、每次失败 Sleep(5)、单次失败直接 return -1。
 *   在「读线程占着通道」的情况下，这个上限一到就彻底失败。
 *
 *   现在改成和探针一模一样：一直写，直到写完或者真的写不动。 */
static int ce_write(void *ctx, const unsigned char *buf, int len)
{
    int sent = 0;
    int idle = 0;
    DWORD t0;
    static int g_wr_slow;
    (void)ctx;

    if (g_h == INVALID_HANDLE_VALUE && g_hw == INVALID_HANDLE_VALUE)
        return -1;
    if (len <= 0)
        return 0;

    t0 = GetTickCount();
    /* ★★ 写之前先把「正在等的那次读」撤回来。
     *   实测：读线程一接管设备，24 字节的 OPEN 写就再也不返回（卡了 100 秒）。
     *   驱动是管道级串行的 —— 它不认"两个方向同时进行"，
     *   所以我们自己让路：把读取消掉，腾出通道写，写完再让读线程继续。 */
#ifdef CL_HAVE_OVERLAPPED
    InterlockedExchange(&g_write_wanted, 1);
    if (g_ov && InterlockedCompareExchange(&g_read_pending, 1, 1)) {
        PFN_CANCELIO fn = get_cancelio();
        static int logged;
        if (fn) {
            fn(g_h);
            if (!logged) { logged = 1; cl_log("ADB: 写前撤销读（CancelIo 可用）"); }
            Sleep(3);
        } else if (!logged) {
            logged = 1;
            cl_log("ADB: CancelIo 取不到 —— 写只能等读自然返回（这台驱动上会卡死）");
        }
    }
#endif

    while (sent < len) {
        DWORD w = 0;
        HANDLE wh = (g_hw != INVALID_HANDLE_VALUE) ? g_hw : g_h;
        if (wh == INVALID_HANDLE_VALUE) return -1;

        {   /* 关键诊断：写之前先打一行。
             * 如果日志停在这行、没有后面的"写返回"，就是 WriteFile 卡在驱动里 —— 
             * 这是半双工驱动最典型的样子，之前一直只能靠推断。 */
            static int nwlog;
            if (nwlog < 24) { nwlog++; cl_log("ADB: 即将 WriteFile %d 字节（句柄=%s）",
                                              len - sent, (wh == g_hw) ? "写专用" : "读句柄"); }
        }
        /* ★★ 写也必须用 OVERLAPPED。
         *
         *   设备是按 FILE_FLAG_OVERLAPPED 打开的，WriteFile 传 NULL 会
         *   ERROR_INVALID_PARAMETER —— 这正是上一版「一启用异步连握手都过不去」
         *   的原因。现在写也带事件，并且有 3 秒上限，不会一卡 1.3 秒没结果。
         *
         *   host 测试环境（-DCL_HOST_TEST）里没有 CancelIo / SetLastError，
         *   也不需要模拟异步，所以那半边走同步路径。 */
        DWORD wOk = 0;
        BOOL wRet;
#if defined(CL_HAVE_OVERLAPPED) && !defined(CL_HOST_TEST)
        {
            OVERLAPPED wov;
            if (g_wev == NULL) g_wev = CreateEventW(NULL, TRUE, FALSE, NULL);
            memset(&wov, 0, sizeof(wov));
            wov.hEvent = g_wev;
            ResetEvent(g_wev);
            wRet = WriteFile(wh, (LPVOID)(buf + sent), (DWORD)(len - sent), &wOk, &wov);
            if (!wRet && GetLastError() == ERROR_IO_PENDING) {
                if (WaitForSingleObject(g_wev, 3000) == WAIT_OBJECT_0) {
                    wOk  = (DWORD)wov.InternalHigh;   /* 没有 GetOverlappedResult */
                    wRet = TRUE;
                } else {
                    PFN_CANCELIO fn = get_cancelio();
                    if (fn) fn(wh);
                    SetLastError(0x05AAu);            /* ERROR_TIMEOUT */
                    wRet = FALSE;
                }
            }
        }
#else
        wRet = WriteFile(wh, (LPVOID)(buf + sent), (DWORD)(len - sent), &wOk, NULL);
#endif
        if (!wRet || wOk == 0) {
            DWORD e = wRet ? 29u : GetLastError();   /* 29 = ERROR_WRITE_FAULT */
            g_last_err = e;
            g_err_write++;
            if (err_is_fatal(e)) { g_fatal = 1; break; }
            if (++idle > 200) break;
            Sleep(5);
            continue;
        }
        w = wOk;                        /* 真正的写入字节数在 wOk 里 */
        if (w == 0) {
            g_wr_zero++;
            if (++idle > 200) break;
            Sleep(5);
            continue;
        }
        {   /* 写返回了：打出来做对照（只打几次，避免刷屏）*/
            static int nwret;
            if (nwret < 24) { nwret++; cl_log("ADB: WriteFile 返回 w=%lu", (unsigned long)w); }
        }
        sent += (int)w;
        idle = 0;                           /* 有进展，重新计 */
        g_out_bytes += w;
    }
    /* ★ 写耗时诊断。
     *
     * 这台机的驱动是【半双工】的：一个线程阻塞在 ReadFile 里时，
     * 另一个线程的 WriteFile 可能一直拿不到通道（433671e 就是栽在这上面）。
     * 握手阶段我们已经用"先不发读线程"绕过了；但转发阶段读线程必须活着，
     * 于是"写卡住"又变成可能。以前它只是静静地卡着，日志里一个字都没有，
     * 和"程序死了"完全分不清 —— 这里把耗时打出来，一眼就能定位。 */
#ifdef CL_HAVE_OVERLAPPED
    InterlockedExchange(&g_write_wanted, 0);
#endif
    {
        DWORD el = GetTickCount() - t0;
        if ((el >= 2000 || sent != len) && g_wr_slow < 8) {
            g_wr_slow++;
            cl_log("ADB: 写设备 %d/%d 字节，耗时 %lu 毫秒%s",
                   sent, len, (unsigned long)el,
                   (sent != len) ? "（没写完，驱动收不下）"
                                 : "（偏慢，多半是读线程占着设备）");
        }
    }
    return (sent == len) ? sent : -1;
}

ADB_IO adbio_ce_io(void)
{
    ADB_IO io;
    io.read  = ce_read;
    io.write = ce_write;
    io.ctx   = 0;
    return io;
}

/* ── 注册表小工具（诊断用）── */
static int reg_has_key(const WCHAR *path)
{
    HKEY k;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, path, 0, KEY_READ, &k) != ERROR_SUCCESS)
        return 0;
    RegCloseKey(k);
    return 1;
}

static int reg_get_str(const WCHAR *path, const WCHAR *val, char *out, int cap)
{
    HKEY  k;
    DWORD cb, type = 0;
    WCHAR buf[256];
    int   i;

    if (!out || cap <= 0) return -1;
    out[0] = 0;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, path, 0, KEY_READ, &k) != ERROR_SUCCESS)
        return -1;
    buf[0] = 0;
    cb = (DWORD)(sizeof(buf) - sizeof(WCHAR));
    if (RegQueryValueExW(k, val, 0, &type, (BYTE *)buf, &cb) != ERROR_SUCCESS) {
        RegCloseKey(k);
        return -1;
    }
    RegCloseKey(k);
    for (i = 0; i < cap - 1 && buf[i] && i < 255; i++)
        out[i] = (char)(buf[i] & 0xFF);        /* 驱动名/前缀都是 ASCII */
    out[i] = 0;
    return i > 0 ? 0 : -1;
}

static void report_key(void (*emit)(const char *line), const char *label,
                       const WCHAR *path, int with_values)
{
    char line[300], v[220];
    int  has = reg_has_key(path);

    snprintf(line, sizeof(line), "   %s : %s", label, has ? "有" : "没有");
    emit(line);
    if (!has || !with_values) return;

    if (reg_get_str(path, L"Dll", v, (int)sizeof(v)) == 0) {
        snprintf(line, sizeof(line), "      Dll = %s", v);
        emit(line);
    }
    if (reg_get_str(path, L"Prefix", v, (int)sizeof(v)) == 0) {
        snprintf(line, sizeof(line), "      Prefix = %s", v);
        emit(line);
    }
    if (reg_get_str(path, L"Order", v, (int)sizeof(v)) == 0) {
        snprintf(line, sizeof(line), "      Order = %s", v);
        emit(line);
    }
}

/* 把 USB/ADB 的注册表现状逐行交出去。
 * 这一份是判断「ADB1: 为什么打不开」的根：驱动没注册 = 错误 55 的由来。 */
void adbio_ce_dump_usb_state(void (*emit)(const char *line))
{
    static char devs[1024];
    char line[1100];

    if (!emit) return;

    emit("   ── ADB 驱动注册表（HKLM\\Drivers\\USB）──");
    report_key(emit, "ClientDrivers", L"Drivers\\USB\\ClientDrivers", 0);
    report_key(emit, "ClientDrivers\\ADB_Class",
               L"Drivers\\USB\\ClientDrivers\\ADB_Class", 1);
    report_key(emit, "ClientDrivers\\ADB_Driver",
               L"Drivers\\USB\\ClientDrivers\\ADB_Driver", 1);
    report_key(emit, "LoadClients", L"Drivers\\USB\\LoadClients", 0);
    report_key(emit, "LoadClients\\Default\\Default",
               L"Drivers\\USB\\LoadClients\\Default\\Default", 0);
    report_key(emit, "LoadClients\\..\\255_66_1",
               L"Drivers\\USB\\LoadClients\\Default\\Default\\255_66_1", 0);
    report_key(emit, "LoadClients\\..\\255_66_1\\ADB_Class",
               L"Drivers\\USB\\LoadClients\\Default\\Default\\255_66_1\\ADB_Class", 1);

    emit("   ── 已加载的设备名（HKLM\\Drivers\\Active）──");
    devs[0] = 0;
    if (adbio_ce_list_devices(devs, (int)sizeof(devs)) > 0) {
        snprintf(line, sizeof(line), "   %s", devs);
        emit(line);
    } else {
        emit("   （一个都读不到）");
    }
}

/* 把注册表实况写进运行日志（adb 打不开任何设备时用）。 */
static void emit_to_log(const char *line)
{
    cl_log("%s", line);
}

int adbio_ce_open(WCHAR *out_name, int name_cap, char *reason, int reason_cap)
{
    int i, o = 0;
    int saw110 = 0;      /* 有候选设备报 110 = 驱动被占住（多半是上一次运行没退干净）*/
    char t[256];
    DWORD last = 0;

    if (reason && reason_cap > 0) reason[0] = 0;

    /* ⚠ 句柄黏住，不先关再开。
     *   现场日志里出现了非常清楚的一段：
     *     19.581 打开成功 → 握手失败 → 关闭
     *     21.6 ~ 56.5  ADB1: 连续 18 次返回 110(ERROR_OPEN_FAILED)
     *     58.576 又能打开了
     *   也就是这个驱动的「关」是脏的，关一次要几十秒才缓过来；
     *   而我们每 2 秒就给它来一轮开关，等于一直把它按在坏状态里。
     *   能复用就复用。真需要重开时走 adbio_ce_reopen()。 */
    if (g_h != INVALID_HANDLE_VALUE) {
        if (out_name && name_cap > 0)
            w_copy(out_name, g_name, name_cap);
        if (reason && reason_cap > 0)
            put_reason_str(reason, reason_cap, "复用已打开的 ADB 设备 ", g_name);
        return 0;
    }

    g_fatal = 0;
    saw110 = 0;

    for (i = 0; i < (int)(sizeof(g_cands) / sizeof(g_cands[0])); i++) {
        HANDLE h;
        int    ov = 0;

#ifdef CL_HAVE_OVERLAPPED
        /* ★ 重叠打开现在【关闭】。
         *
         *   实测（2026-11-07 01:43）：设备确实接受 FILE_FLAG_OVERLAPPED，
         *   但 CancelIo 在这台机器的 coredll 上取不到 —— 读一旦挂进驱动就
         *   收不回来，超时返回只是把「挂起」留在驱动里，下一次写照样被它挡住。
         *   与其留一堆挂起的读，不如老老实实用同步阻塞读：
         *   整个设备只让一个线程碰（单线程轮转），读写永不重叠。
         *   要重新启用，把 ov 置 1 即可。
         *
         * ══ 2026-12-04 重新启用（原因：实机日志实锤同步模式玩不转）════
         *
         *   同步阻塞模式下 timeout_ms 被完全忽略（见 dev_read_bounded 的
         *   #ifndef CL_HAVE_OVERLAPPED 分支），而驱动「没数据时阻塞约 30 秒
         *   再返回全 0」—— 于是 MJPEG 流一次读就卡 30 秒：
         *       [20.885] 进入阻塞读 → [112.334] 才返回（91 秒）
         *   期间手机推来的 1.2MB 全积压，待发缓冲撞上 1MB 上限后
         *   连接被我们自己关掉，用户看到的就是「拔线才出一帧」。
         *
         *   当初禁用 OVERLAPPED 的顾虑是「CancelIo 取不到，挂起的读收不回，
         *   会把后续【写】挡住」。但现在日志显示读写已经分离到两个句柄：
         *       「已另开一个写专用句柄（读写分离，绕开半双工）」
         *   读挂起不再影响写。而重叠模式下超时是真正生效的：
         *   没数据 200ms 就返回，主循环能继续干活，不会再卡死。
         *
         *   如果实机出现「读设备失败 / 挂起堆积」，把这里改回 0 即可。 */
        /* ⚠ 必须用同步（ov = 0）。
         *
         *   试过启用异步：设备确实接受 FILE_FLAG_OVERLAPPED 打开，
         *   但第一次读就返回错误 6（ERROR_INVALID_HANDLE）——
         *   实机日志：
         *     ADB: 设备打开方式 = 重叠 I/O
         *     [握手] 读设备失败 ... 最后错误:6
         *   连 CNXN 的应答都读不到，手机自然不弹授权框。
         *   这颗 coredll 的异步支持是残缺的，这条路封死。 */
        ov = 0;
#endif
        if (ov == 0)
            h = CreateFileW(g_cands[i], GENERIC_READ | GENERIC_WRITE,
                            0, NULL, OPEN_EXISTING, 0, NULL);
        /* ⚠ 错误码必须【紧接着】CreateFileW 取出来。
         *   原来是在下面 cl_log(...) 之后才 GetLastError()，
         *   而 cl_log 自己会做 WriteFile/FlushFileBuffers ——
         *   它把这些错误码全冲掉了。现场日志里那一行
         *   「试过：ADB1:(错误258) ADB0:(错误258) …」六个全一样，
         *   正是这么来的：258 是刷盘的错，不是 CreateFile 的错。 */
        DWORD  cerr = (h != INVALID_HANDLE_VALUE) ? 0 : GetLastError();
        {
            /* 把「试了哪个 ADB 设备名、成没成」记进日志 ——
             * 这是车机上最容易卡住的一步，而光看屏幕只知道"打不开"。 */
            char nm[32];
            int q;
            for (q = 0; q < 31 && g_cands[i][q]; q++)
                nm[q] = (char)g_cands[i][q];
            nm[q] = 0;
            if (h != INVALID_HANDLE_VALUE)
                cl_log("ADB 设备已打开: %s（pid=%d）", nm, (int)GetCurrentProcessId());
            else
                cl_log("ADB 设备 %s 打不开（错误 %lu）", nm,
                       (unsigned long)cerr);
        }
        if (h != INVALID_HANDLE_VALUE) {
            g_h = h;
            w_copy(g_name, g_cands[i], 64);
            /* 读线程从这里开始接管设备。注意 Sleep 要放在它后面：
             * 让线程先把「第一次阻塞读」发出去，我们再往下走。 */
            /* ★ 这里【不启动】读线程 —— 见 ce_read 里那段说明：
             *   这台机的驱动不能同时读写同一句柄，读线程会挡住写。
             *   握手阶段用直接阻塞读（和探针一致），
             *   连接建立后再由外部调 adbio_ce_reader_enable() 接管。 */
            g_opened_fresh = 1;      /* 告诉上层：这是新句柄，旧连接不算数了 */
            g_ov = ov;
            cl_log("ADB: 设备打开方式 = %s",
                   ov ? "重叠 I/O（读可以加超时，写不会被读长期堵住）"
                      : "同步阻塞（读线程会占住通道，写必须等读返回）");

            /* ── 试着再开一个「只写」句柄 ──
             * 成功 = 读写各走各的句柄，半双工问题彻底绕开；
             * 失败 = 单实例驱动，只能退回单句柄（日志会写明原因）。 */
            if (g_hw == INVALID_HANDLE_VALUE) {
                /* 用和读句柄一样的访问权限再开一个。
                 * 只传 GENERIC_WRITE 时驱动可能根本不该被这样打开
                 * （它的上下文是按读写都给的），所以这里给一样的。 */
                HANDLE hw = CreateFileW(g_cands[i], GENERIC_READ | GENERIC_WRITE,
                                        0, NULL, OPEN_EXISTING, 0, NULL);
                if (hw != INVALID_HANDLE_VALUE) {
                    g_hw = hw;
                    cl_log("ADB: 已另开一个写专用句柄（读写分离，绕开半双工）");
                } else {
                    cl_log("ADB: 开不出第二个句柄（错误 %lu）——单实例驱动，读写必须串行",
                           (unsigned long)GetLastError());
                }
            }
            /* 刚打开时给驱动一点时间把 USB 管道挂好。
             * 被 USB 枚举/管道建立挡掉第一包是这类驱动常见的小毛病，
             * 代价只有 150 毫秒，而且只在新开的那一次付。 */
            Sleep(150);
            if (out_name && name_cap > 0)
                w_copy(out_name, g_cands[i], name_cap);
            if (reason && reason_cap > 0)
                put_reason_str(reason, reason_cap, "已打开 ADB 设备 ", g_cands[i]);
            return 0;
        }
        last = cerr;
        if (cerr == 110) saw110 = 1;
        {
            int left = (int)sizeof(t) - o;
            if (left <= 0) break;
            o += snprintf(t + o, (size_t)left, "%ls(错误%lu) ",
                          g_cands[i], (unsigned long)last);
        }
    }

    if (reason && reason_cap > 0) {
        int n = snprintf(reason, (size_t)reason_cap - 1,
                         "打不开任何 ADB 设备，试过：%s", o > 0 ? t : "(无)");
        /* 110 是这台车机上最容易被误读的一个码：它不代表"手机没插"，
         * 而是驱动侧的上一次打开还没释放（进程没退干净就再启动）。
         * 只有重启车机能清，所以直接把处理办法写在界面上。 */
        if (saw110 && n > 0 && n < reason_cap - 80) {
            snprintf(reason + n, (size_t)(reason_cap - n) - 1,
                     "。错误110=驱动被上一次运行占住，重启车机可清");
        }
        reason[reason_cap - 1] = 0;
    }

    /* ★ 一个设备名都打不开 —— 这是"换一台车机就完全不通"最典型的样子。
     *
     *   判定只有两种，而它们的结论完全相反：
     *     A. 注册表里【没有】ADB_Class / 255_66_1 → 这台机器根本没有 ADB 的
     *        USB 客户端驱动（多数 WinCE 车机、平板都没有）。没有驱动就没有
     *        任何办法在用户态发出 ADB 包，手机那边自然永远不弹「允许 USB 调试」。
     *     B. 注册表里【有】，但设备打不开 → 驱动在，是句柄/枚举/占用的问题。
     *   把注册表原样打出来，就不用靠猜。只打一次，避免刷屏。 */
    {
        static int dumped;
        if (!dumped) {
            dumped = 1;
            cl_log("ADB: 打不开任何 ADB 设备 —— 下面打 USB 注册表实况（判断是驱动没有，还是驱动在但打不开）");
            adbio_ce_dump_usb_state(emit_to_log);
        }
    }
    return -1;
}

void adbio_ce_close(void)
{
    /* ⚠⚠ 决定「关不关」之前，先把上一版的教训写在这儿（就是它把程序卡死的）：
     *
     *   读线程是【阻塞】在 ReadFile 里的，我们没法把它叫停。
     *   上一版遇到这种情况的处理是：「等它 2 秒，等不到就把句柄留给它，
     *   并设一个『待收尾』标志，下一轮先跳过」。
     *   结果是 —— 只要它一直卡着，这个标志就永远清不掉，
     *   程序从那一刻起【再也打不开设备】，一直空转到用户退出。
     *   现场日志：第 35 秒设上，之后 1242 秒里 308 次「本轮先跳过」。
     *
     *   现在的规则很短，而且不可能卡住：
     *     · 读线程【还活着】 → 说明这个句柄是好的（它一直在读它），
     *       那就【不关】：只把缓冲里的旧数据倒掉，句柄和线程都留着，
     *       下一轮直接接着用。既没有卡死的可能，也省掉了开关设备的折腾。
     *     · 读线程【已经退出】（设备拔了 / 出错了）→ 它手里没有等待中的读，
     *       这时候 CloseHandle 是安全的，就真的关掉、清干净。
     */
    if (g_rthr && !g_rdead) {
        ring_reset();
        return;                 /* 句柄留着，g_name 也留着 */
    }

    g_rstop = 1;
    if (g_rthr) {
        WaitForSingleObject(g_rthr, 1000);   /* 已经退出了，这里基本立刻返回 */
        CloseHandle(g_rthr);
        g_rthr = 0;
    }
    if (g_hw != INVALID_HANDLE_VALUE) {
        CloseHandle(g_hw);
        g_hw = INVALID_HANDLE_VALUE;
    }
    if (g_h != INVALID_HANDLE_VALUE) {
        CloseHandle(g_h);
        g_h = INVALID_HANDLE_VALUE;
    }
    g_name[0] = 0;
    g_fatal = 0;
    g_rdead = 0;
}

/* ══ 强制关闭：进程退出前必须调用 ══
 *
 * ★ 为什么必须有这个函数（这是实测出来的真问题）：
 *
 *   adbio_ce_close() 在「读线程还活着」时会故意不关句柄 —— 那个设计在
 *   【进程内反复重连】的场景下是对的（避免关一个正在被读的句柄）。
 *
 *   但它有个致命副作用：**进程退出的那一刻，句柄还开着**。
 *   WinCE 的流驱动按引用计数管理，进程被结束（用户关窗口、系统回收、
 *   或者程序崩溃）时，驱动侧的 OpenCount 不一定归零。
 *   只要它没归零，下一次任何程序再想 CreateFile("ADB1:") 就会拿到
 *   err=110（ERROR_OPEN_FAILED，设备存在但 Open 失败）。
 *
 *   现场表现就是：**跑过几次探针之后，ADB1: 再也打不开了**，
 *   而且重插 USB 线也没用 —— 只有重启车机才恢复。
 *   （用户这次遇到的就是这个：日志里 ADB1: err=110，其余全是 55/2。）
 *
 *   所以：进程退出前一定要走这里，宁可让读线程的 ReadFile 返回失败，
 *   也要把句柄真正关掉。 */
void adbio_ce_force_close(void)
{
    /* 先让读线程退出循环（它会从 ReadFile 返回，然后看到 g_rstop 退出）*/
    g_rstop = 1;

    if (g_rthr) {
        /* 给 1.5 秒让阻塞中的 ReadFile 自己返回。关一个正在被读的句柄
         * 在 WinCE 上是未定义行为，所以先等它。等不到也必须关 ——
         * 否则句柄就永远泄漏在驱动侧了。 */
        WaitForSingleObject(g_rthr, 1500);
        CloseHandle(g_rthr);
        g_rthr = 0;
        g_rdead = 1;
    }
    if (g_hw != INVALID_HANDLE_VALUE) {
        CloseHandle(g_hw);
        g_hw = INVALID_HANDLE_VALUE;
    }
    if (g_h != INVALID_HANDLE_VALUE) {
        CloseHandle(g_h);
        g_h = INVALID_HANDLE_VALUE;
    }
    g_name[0] = 0;
    g_fatal = 0;
    g_rdead = 0;
}

void adbio_ce_reopen(void)
{
    /* 重开 = 先强制关（句柄可能被读线程占着），再让下次 open 重新 CreateFile */
    adbio_ce_force_close();
}

/* 把 HKLM\Drivers\Active 里所有已加载的设备名列出来。
 * 这些名字就是 CreateFile 能用的流接口名 —— 万一 ADB 的设备名很特别，
 * 靠这份清单就能看出来它到底叫什么。 */
int adbio_ce_list_devices(char *out, int cap)
{
    int n = 0, used = 0;
    char t[128];

    if (!out || cap <= 0) return -1;
    out[0] = 0;

    for (;;) {
        WCHAR path[96], sub[16], nm[128];
        HKEY  k;
        DWORD cb = sizeof(nm) - sizeof(WCHAR), type = 0;

        wsprintfW(sub, L"%d", n);
        wsprintfW(path, L"Drivers\\Active\\%s", sub);
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, path, 0, KEY_READ, &k) != ERROR_SUCCESS)
            break;

        nm[0] = 0;
        if (RegQueryValueExW(k, L"Name", 0, &type, (BYTE *)nm, &cb) == ERROR_SUCCESS) {
            char a[128];
            int i;
            for (i = 0; i < 127 && nm[i]; i++)
                a[i] = (char)(nm[i] & 0xFF);      /* 设备名都是 ASCII */
            a[i] = 0;
            if (i > 0) {
                int w = snprintf(t, sizeof(t), "%s ", a);
                if (w > 0 && used + w < cap - 1) {
                    memcpy(out + used, t, (size_t)w);
                    used += w;
                    out[used] = 0;
                }
            }
        }
        RegCloseKey(k);
        n++;
        if (n > 200) break;
    }
    return used;
}

/* 诊断：读线程状态一行说清楚 */
void adbio_ce_diag(char *out, int cap)
{
    int p = 0;
    if (!out || cap <= 0) return;
#define D_AP(t) do { const char *q = (t); while (*q && p < cap - 1) out[p++] = *q++; } while (0)
#define D_NUM(v) do { char tb[16]; int n = 0, k; unsigned uv = (unsigned)(v); \
        if (uv == 0) tb[n++] = '0'; \
        while (uv) { tb[n++] = (char)('0' + uv % 10); uv /= 10; } \
        for (k = n - 1; k >= 0 && p < cap - 1; k--) out[p++] = tb[k]; } while (0)

    D_AP("读线程:");
    D_AP(g_rthr ? "已建" : "未建");
    D_AP(" 活着:");
    D_AP((g_rthr && !g_rdead) ? "是" : "否");
    D_AP(" 读次数:");
    D_NUM(g_rreads);
    D_AP(" 读到字节:");
    D_NUM(g_rbytes);
    D_AP(" 缓冲中:");
    D_NUM(g_rlen);
    D_AP(" 丢弃:");
    D_NUM(g_rdrop);
    D_AP(" 最后错误:");
    D_NUM(g_last_err);
    out[p] = 0;
#undef D_AP
#undef D_NUM
}

/* 连接建立后，把读线程接上来（之后读走环形缓冲，不再阻塞写）。
 * 为什么分开：见 ce_read 开头的说明 —— 握手阶段必须让读写不同时进行。 */
void adbio_ce_reader_enable(void)
{
    if (g_h == INVALID_HANDLE_VALUE) return;
    if (g_rthr) return;                 /* 已经在跑了 */
    /* ★ 只有一个句柄时【绝不】启动读线程。
     *   实测过：读线程一进去就长期占住 USB 管道，之后 24 字节的 OPEN
     *   写都发不出去（手机端观众直接变 0，连 HTTP 请求都到不了）。
     *   没有写专用句柄（g_hw）就不存在"读写并行"这回事。
     *   真机上这条路径现在不启用（见 adbproxy.c 里那段说明），
     *   这里的判断是最后一道保险，防止以后有人顺手把它打开。 */
    if (g_hw == INVALID_HANDLE_VALUE) {
        cl_log("ADB: 只有单个设备句柄，拒绝启动读线程（否则写会被读饿死）");
        return;
    }
    reader_start();
    cl_log("ADB: 读线程已启动（读走主句柄，写走写专用句柄）");
}
