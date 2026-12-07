/* adbproxy.c — 见 adbproxy.h。
 *
 * 架构上只有一个线程碰 ADB 设备。为什么必须这样：
 * 设备是一个独占的字节流，而 ADB 是严格应答式的（发完 WRTE 必须等 OKAY，
 * 等 OKAY 的过程中又会读到别的通道推来的数据）。如果多个线程各读各的，
 * 就会互相把对方的包吃掉 —— 这种竞态极难查。所以干脆让一个线程全权负责
 * 设备读写，其余部分都用非阻塞 socket，同一个循环里驱动两边。
 */
#include "adbproxy.h"

/* 日志：只在真正上车机编的时候启用。
 * 主机测试（-DADBP_HOST_TEST）里没有 cllog.c，所以那边宏展开成空。 */
/* 屏幕回调（由 viewer 装上来）。没装就是空指针，什么也不做。
 * ⚠ 刻意放在 #ifndef ADBP_HOST_TEST 外面：主机测试也用同一份头文件，
 *   只在车机分支里定义会让主机那边的链接对不上。 */
static void (*g_trace_cb)(const char *what, unsigned int a, unsigned int b);

void adbp_set_trace_cb(void (*cb)(const char *what, unsigned int a, unsigned int b))
{
    g_trace_cb = cb;
}

#ifndef ADBP_HOST_TEST
#include "cllog.h"
#define ADBP_LOG(...) cl_log(__VA_ARGS__)

/* 把 ADB 握手的每一步接到日志上 —— 并且【同时接到屏幕上】。
 * 车机上只有一次机会，而「发到哪一步、手机回没回」是唯一能定位的手段；
 * 只写日志的话，用户在当时是看不见的（这一条是现场反馈回来的真问题）。 */
/* 手写子串查找。不用 strstr 的原因：WinCE 的 string.h 没暴露它的原型，
 * 编译器会按「返回 int」处理，赋给指针时类型是错的 —— GCC14 直接报错。 */
static int has_sub(const char *s, const char *sub)
{
    int i, k;
    if (!s || !sub) return 0;
    for (i = 0; s[i]; i++) {
        for (k = 0; sub[k] && s[i + k] == sub[k]; k++) ;
        if (!sub[k]) return 1;
    }
    return 0;
}

static void adb_trace_diag(void);

static void adb_trace_log(const char *what, unsigned int a, unsigned int b)
{
    cl_log("   [握手] %s  (0x%x, 0x%x)", what, a, b);
    if (g_trace_cb)
        g_trace_cb(what, a, b);

    /* ★ 超时/写失败时，把读线程的实时状态一起打出来。
     *   （具体实现在文件后面，那里才 include 了 adbio_ce.h）*/
    if (what && (has_sub(what, "超时") || has_sub(what, "失败")))
        adb_trace_diag();
}
#else
#define ADBP_LOG(...) ((void)0)
#endif
#include "adb.h"
#include "bdsc_blob.h"   /* 手机端守护进程 bdsc 的二进制（tools/mk_bdsc.py 生成）*/

/* ── 平台层 ──
 * 车机上用 Windows CE 的线程与设备 API；电脑上换成等价垫片。
 * 业务逻辑（下面那个 select 循环）两边完全一样，不做条件编译，
 * 这样主机上跑通就等于车机上跑通。 */
#ifdef ADBP_HOST_TEST
#include "clhost.h"
#include "hostplat.h"
#define ADBP_SLEEP(ms)   usleep((unsigned)(ms) * 1000)
#define ADBP_THREAD_RET  void *
#define ADBP_THREAD_ARG  void *
#define ADBP_API
#else
#include <winsock2.h>      /* SOCKET / select / accept —— 转发器的本地端口全靠它 */
#include <windows.h>
#include "adbio_ce.h"

/* 握手失败时的诊断输出（放在 include 之后，这样才有 adbio_ce_diag 的原型）。
 *
 * 现场日志里只有「等手机应答超时」，但这句话背后可能是三种完全不同的原因：
 *   (a) 读线程根本没启动 / 已经死了
 *   (b) 读线程活着但一个字节都没读到（驱动不吐数据）
 *   (c) 读到了但被 ring 丢掉
 * 之前分不清，只能瞎猜。加上这一行就能一眼看出来。 */
static void adb_trace_diag(void)
{
    char d[220];
    adbio_ce_diag(d, (int)sizeof(d));
    cl_log("      %s", d);
}
#define ADBP_SLEEP(ms)   Sleep(ms)
#define ADBP_THREAD_RET  DWORD
#define ADBP_THREAD_ARG  LPVOID
#define ADBP_API         WINAPI
#endif

#include <string.h>

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>

#define ADBP_MAX_SVC   8
#define ADBP_MAX_CONN  12
#define ADBP_BUF       16384

typedef struct {
    int            used;
    char           service[64];
    SOCKET         lsn;
    unsigned short lport;
} ADBP_SVC;

typedef struct {
    int    used;
    SOCKET sock;
    int    chan;            /* ADB 通道号 */
    int    svc;
    /* ★ 发给本地客户端的待发数据（下发方向）。
     *
     *   本地 socket 是非阻塞的，send() 可能只发出去一部分，或者干脆
     *   返回 WSAEWOULDBLOCK（对方暂时没读）。以前这里把"没发完"直接
     *   当成错误、close_conn 关掉整条连接 ——
     *   现场（2026-11-07 03:56）：
     *       547.501 关闭本地连接：tcp:8240（ADB 通道 2）原因：往本地 socket 送数据失败
     *       547.537 读负载失败
     *   一帧 150KB 的首帧过来时，客户端还没开始读，发送缓冲瞬间就满了，
     *   于是我们自己把视频通道关了 —— 表现就是"连上没多久就断开"。
     *   现在：发不完就留着，下一轮接着发。 */
    unsigned char *out;
    int            out_len;
    int            out_cap;

    /* ── 通道打开的异步状态（见 accept 处那段说明）──
     * opening=1 表示「已经 accept，但 ADB 通道还没开成」。
     * 主循环每轮推进一步：发 OPEN → 收应答 → 成功则开始转发。
     * 这样开通道期间视频数据照收，不会把解码饿死。 */
    int            opening;      /* 1 = 正在开通道 */
    int            open_remote;  /* 手机给的 remote_id（收到 OKAY 后填） */
    unsigned long  open_ms;      /* 本轮 OPEN 发出的时刻 */
    int            open_try;     /* 已重试次数 */
    int            open_sent;    /* 1 = OPEN 已写进设备，等 OKAY */
} ADBP_CONN;

static ADBP_SVC  g_svc[ADBP_MAX_SVC];
static int       g_nsvc;
static ADBP_CONN g_conn[ADBP_MAX_CONN];
static ADB       g_adb;
#ifdef ADBP_HOST_TEST
static HANDLE    g_thread;
#else
static HANDLE    g_thread;
static DWORD     g_tid;
#endif
static int       g_own_device;        /* 设备是不是本模块打开的（决定要不要关） */

/* 关设备：主机测试下没有设备可关，包一层以免引用到 WinCE 的符号。
 * （原本写成宏，结果后来一次全局替换把宏体里那行也一并换掉了，
 *   宏于是变成自己调自己，链接时报 undefined reference。
 *   改成普通函数就不会被这种替换误伤。） */
#ifdef ADBP_HOST_TEST
static void adbp_close_device(void)
{
    g_own_device = 0;
}
#else
static void adbp_close_device(void)
{
    if (g_own_device) {
        adbio_ce_close();
        g_own_device = 0;
    }
}
#endif
static volatile int g_stop;
static volatile int g_running;
static char      g_status[256];
static unsigned long g_tx_bytes, g_rx_bytes;
/* 逐环诊断计数：定位「手机在推、车机收不到」到底断在哪一环。
 *   pumpN   = adb_pump 被调用的次数
 *   pumpOk  = 其中返回正数（有新数据）的次数
 *   recvN   = adb_recv 从通道取到数据的次数
 *   recvB   = adb_recv 累计取到的字节
 *   pushB   = 推进本地待发缓冲的字节
 *   flushB  = 真正写到本地 socket 的字节 */
static unsigned long g_diagPumpN, g_diagPumpOk, g_diagRecvN, g_diagRecvB,
                     g_diagPushB, g_diagFlushB;
/* 最近一次把本地数据写进设备的时刻（毫秒）——见下方「批处理宽限期」 */
static unsigned long g_last_tx_ms;
/* 上行之后多少毫秒内不做阻塞读（见「批处理宽限期」那段说明）。
 * 0 = 关闭该机制（退回"写一次读一次"）。 */
/* ⚠ 宽限期的单位是「毫秒」，不是秒。
 *
 *   原来是 5000 = 5 秒，而且条件是「还没收到任何下行字节」就一直生效。
 *   MJPEG 场景下这会死锁：
 *     客户端每 1.2 秒重连一次 → 每次都发 HTTP 请求（上行）
 *     → g_last_tx_ms 被刷新 → 距上次发送永远 < 5 秒
 *     → 转发器永远不读设备 → 永远收不到下行 → 再重连……
 *   实机现象：手机端「观众 0」，车机卡在第三步。
 *
 *   宽限期本来的用途是「CarLife 握手命令连着发的那一小段先别插队读」，
 *   那个窗口实测就是几十毫秒。150ms 足够覆盖，又不会盖住正常的重连间隔。 */
#define ADBP_TX_GRACE_MS 150u

static unsigned long adbp_now_ms(void)
{
#ifdef ADBP_HOST_TEST
    {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        return (unsigned long)(tv.tv_sec * 1000u + tv.tv_usec / 1000u);
    }
#else
    return (unsigned long)GetTickCount();
#endif
}
static char      g_pkgs[2048];        /* 手机包名清单（截断保留） */
static char      g_note[256];         /* 最近一次拉起的说明（现场排查用） */
static int       g_tried_launch;      /* 只尝试拉起一次，避免反复折腾 */
/* ★ 是否允许"通道被拒 → 去手机里拉起 App"这条兜底。
 *
 *   有线模式下必须关掉：拉起要连着发好几条 adb shell（getprop / pm list packages），
 *   而这几条【整段持着 ADB 锁、要走同一条 USB 管道】—— 实测一次就把
 *   CarLife 会话饿死了：
 *       47.243 转发器 | 手机端没在跑，正在尝试拉起 ...
 *       47.254 向手机发 shell: pm list packages
 *       54.019 5 秒没收到手机消息，判定掉线        ← 会话已经死了
 *       55.286 转发器 | 列包名失败（adb_run_shell 返回 -1）
 *   而手机上的 CarLife 本来就是用户手动拉起来的，根本不需要我们去拉。 */
static int       g_auto_launch = 1;

void adbp_set_auto_launch(int on)
{
    g_auto_launch = on ? 1 : 0;
}

static int       g_fail_streak;       /* 连续握手失败次数（决定什么时候才真的重开设备） */

/* ── 手机端截屏程序 bdsc ──────────────────────────────────────────────
 *
 * ⚠⚠ 先纠正一个我自己的误判（详见 docs/已验证-未验证清单.md 附录 C）：
 *
 *   一开始从 CECarLife.exe 的字符串里看到「推 bdsc 上去再执行」，
 *   我推断 bdsc 是 CarLife 的守护进程、推上去 7240 就会监听。
 *   **这个推断是错的。**
 *
 *   把 bdsc19/bdsc23 的动态符号表完整读出来之后可以确定：
 *     android::ScreenshotClient::update / getPixels    ← 抓屏
 *     SkBitmap / SkCanvas / SkMatrix                   ← 缩放旋转
 *     socket / bind / listen + "/data/local/tmp/sc.sock" ← 送画面
 *     字符串 "screencap"
 *   => bdsc = BD Screen Capture，是【截屏推流程序】，
 *      跟 CarLife 协议、跟 7240 端口【毫无关系】。
 *
 *   所以它属于另一条独立的「截屏投屏」路径：
 *     只要 ADB 通，就能截屏出画面，不需要 CarLife 协议、也不需要 AOA。
 *   对我们这台 ADB 已打通、AOA 未验证的车机，这可能是最快出画面的路。
 *
 *   代价：截屏是单向的，触摸回传要靠 bdim（CECarLife 也是这么配套用的）。
 *
 * 结论：本函数【不接进】CarLife 协议的拉起流程。用不用由上层决定。 */
static const unsigned char *g_bdsc_data = 0;
static int                g_bdsc_len  = 0;

void adbp_set_bdsc(const unsigned char *data, int len)
{
    g_bdsc_data = data;
    g_bdsc_len  = (data && len > 0) ? len : 0;
}

/* 按手机的 Android API 级别挑一个 bdsc 版本。
 * CECarLife.exe 的做法也是先 shell:getprop ro.build.version.sdk 再选。
 * 选「不高于手机 API 的最大那版」—— 高版本二进制在低系统上跑不起来。 */
static int pick_bdsc_by_api(int phone_api, const unsigned char **out_data, int *out_len)
{
    int i, best = -1, best_api = -1;
    *out_data = 0; *out_len = 0;
    for (i = 0; i < g_bdsc_count; i++) {
        if (g_bdsc_table[i].api <= phone_api && g_bdsc_table[i].api > best_api) {
            best_api = g_bdsc_table[i].api;
            best = i;
        }
    }
    if (best < 0 && g_bdsc_count > 0) {
        /* 手机 API 比所有版本都低：用最小的那版碰运气 */
        best = 0; best_api = g_bdsc_table[0].api;
        for (i = 1; i < g_bdsc_count; i++)
            if (g_bdsc_table[i].api < best_api) { best = i; best_api = g_bdsc_table[i].api; }
    }
    if (best < 0) return -1;
    *out_data = g_bdsc_table[best].data;
    *out_len  = g_bdsc_table[best].len;
    return best_api;
}

/* 把 bdsc 推上去并执行。返回 0 = 已执行（不代表确认在跑）。 */
static int deploy_bdsc(void)
{
    static const char *remote = "/data/local/tmp/bdsc";
    char out[256];
    int r;

    /* ★ 没显式注入时，自动用编译进来的 blob 表。
     *
     * 为什么要有这条回退：adbp_set_bdsc() 是给"想从外部提供二进制"的调用方
     * 用的，但 bdsc_blob.c 已经把 bdsc19/bdsc23 编进程序了 —— 如果还要调用方
     * 手动注入一次才算数，就很容易出现「代码写了、主程序没调、于是永远失败」
     * 的情况（这个坑刚踩过：adbp_set_bdsc 引用次数是 0，
     *  g_bdsc_data 一直是 NULL，deploy_bdsc 第一行就 return -1）。
     *
     * 所以默认就用表里的数据，注入只是覆盖手段。 */
    if (!g_bdsc_data || g_bdsc_len <= 0) {
        if (g_bdsc_count > 0 && g_bdsc_table[0].data && g_bdsc_table[0].len > 0) {
            g_bdsc_data = g_bdsc_table[0].data;
            g_bdsc_len  = g_bdsc_table[0].len;
            ADBP_LOG("   使用内置 bdsc（%d 字节，共 %d 个版本）",
                     g_bdsc_len, g_bdsc_count);
        } else {
            ADBP_LOG("   没有可用的 bdsc 二进制，跳过");
            return -1;
        }
    }

    {
        /* 先问手机的 Android 版本，挑对应那版 bdsc（CECarLife 也是这么做的）*/
        const unsigned char *pick = g_bdsc_data;
        int pick_len = g_bdsc_len;
        out[0] = 0;
        if (adb_run_shell(&g_adb, "getprop ro.build.version.sdk", out,
                          (int)sizeof(out) - 1, 5000) == 0 && out[0]) {
            int api = 0, k = 0;
            while (out[k] >= '0' && out[k] <= '9') { api = api * 10 + (out[k] - '0'); k++; }
            ADBP_LOG("   手机 Android API = %d", api);
            {
                int used = pick_bdsc_by_api(api, &pick, &pick_len);
                if (used > 0) ADBP_LOG("   选用 bdsc(API %d)，%d 字节", used, pick_len);
            }
        } else {
            ADBP_LOG("   查不到 API 版本，用默认那版 bdsc");
        }
        ADBP_LOG("   推送 bdsc（%d 字节）→ %s", pick_len, remote);
        r = adb_sync_push(&g_adb, remote, pick, pick_len, 0777, 15000);
    }
    if (r != 0) {
        ADBP_LOG("   推送失败，返回 %d", r);
        return -1;
    }
    ADBP_LOG("   推送成功，chmod 777 并执行");

    out[0] = 0;
    adb_run_shell(&g_adb, "chmod 777 /data/local/tmp/bdsc", out, (int)sizeof(out) - 1, 5000);
    ADBP_LOG("   chmod 回: %s", out[0] ? out : "(空)");

    out[0] = 0;
    adb_run_shell(&g_adb, "/data/local/tmp/bdsc", out, (int)sizeof(out) - 1, 5000);
    ADBP_LOG("   bdsc 启动回: %s", out[0] ? out : "(空)");
    return 0;
}

/* ══ ADB 访问锁 ══════════════════════════════════════════════════════════════
 * 为什么必须有：ADB 对象 g_adb 是【共享】的，而它会同时被两个线程碰 ——
 *   · 转发器线程（adbp_thread）：adb_pump / adb_recv 搬数据
 *   · 会话线程（viewer.c 拉起手机端）：adb_run_shell → adb_open / adb_pump
 * 两个线程同时改 a->ch[] 通道表，会把通道分配搞坏（本地 id 是按槽位下标算的），
 * 表现是「命令发出去了但回显错乱」「通道莫名关掉」，甚至读到半个消息 ——
 * 在车机上就是「手机端启动了，但怎么都连不上」，而且极难查。
 *
 * 锁范围刻意收窄：【只圈 ADB 调用】，不圈 select / accept / 本地 send。
 * 否则拉起手机端那几十秒会把整个转发卡死。幸好 CRITICAL_SECTION 可重入，
 * open_with_retry → adbp_launch_phone_app 这种同线程嵌套不会死锁。 */
#ifdef ADBP_HOST_TEST
#define ADBP_LOCK()   ((void)0)
#define ADBP_UNLOCK() ((void)0)
static void adbp_lock_init(void) { }
#else
#include <windows.h>          /* CRITICAL_SECTION / InitializeCriticalSection */
static CRITICAL_SECTION g_adb_lock;
static int              g_adb_lock_ready = 0;
static void adbp_lock_init(void)
{
    if (!g_adb_lock_ready) {
        InitializeCriticalSection(&g_adb_lock);
        g_adb_lock_ready = 1;
    }
}
#define ADBP_LOCK()   EnterCriticalSection(&g_adb_lock)
#define ADBP_UNLOCK() LeaveCriticalSection(&g_adb_lock)
#endif

/* 手写的最小格式化：只覆盖本项目用到的 %s %d %u %x %%。
 *
 * ⚠⚠ 为什么坚决不用 _vsnprintf：
 *
 *   在整份工程里，`_vsnprintf` 只被【这一个函数】引用 ——
 *   车机上跑 `arm-mingw32ce-nm` 数导入表就能看出来。
 *   而现场日志的表现是：每次都在【刚握完手】那一行断掉，后面一个字都没有。
 *
 *   紧接着握手成功之后要跑的代码里，第一个会被调用的、
 *   而且以前从来没在你这台车机上跑过的东西，就是这个 _vsnprintf。
 *   （握手之前的所有路径，走的都是 snprintf / sprintf / cl_log 的手写格式化，
 *    那些都已经在车上跑过成千上万次了。）
 *
 *   cllog.c 早就因为同一家族的函数在车上崩过 —— 当时把 _vsnprintf 换成
 *   手写格式化，日志立刻就正常了。既然有前科，这里没有任何理由再赌一次。
 *   手写 40 行，行为完全确定，还能顺手把线程安全问题一起解掉。 */
static void status_vfmt(char *out, int cap, const char *fmt, va_list ap)
{
    int o = 0;

    for (; *fmt && o < cap - 1; fmt++) {
        if (*fmt != '%') { out[o++] = *fmt; continue; }
        fmt++;

        if (*fmt == 's') {
            const char *v = va_arg(ap, const char *);
            if (!v) v = "(null)";
            while (*v && o < cap - 1) out[o++] = *v++;
        } else if (*fmt == 'd' || *fmt == 'u' || *fmt == 'x') {
            char t[16];
            int  n = 0, k;
            unsigned int u;
            const char  *D;
            unsigned int base;

            if (*fmt == 'd') {
                int sv = va_arg(ap, int);
                if (sv < 0) {
                    if (o < cap - 1) out[o++] = '-';
                    u = (unsigned int)(0u - (unsigned int)sv);
                } else {
                    u = (unsigned int)sv;
                }
                D = "0123456789";
                base = 10;
            } else if (*fmt == 'u') {
                u = va_arg(ap, unsigned int);
                D = "0123456789";
                base = 10;
            } else {
                u = va_arg(ap, unsigned int);
                D = "0123456789abcdef";
                base = 16;
            }
            do { t[n++] = D[u % base]; u /= base; } while (u && n < 15);
            for (k = n - 1; k >= 0 && o < cap - 1; k--) out[o++] = t[k];
        } else if (*fmt == '%') {
            if (o < cap - 1) out[o++] = '%';
        } else if (*fmt == 0) {
            break;
        } else {
            if (o < cap - 1) out[o++] = '?';
        }
    }
    out[o] = 0;
}

static void set_status(const char *fmt, ...)
{
    char    tmp[256];
    va_list ap;
    int     i;

    va_start(ap, fmt);
    status_vfmt(tmp, (int)sizeof(tmp), fmt, ap);
    va_end(ap);

    /* 会话线程和转发线程都会调它，所以拷贝到共享缓冲时上锁。
     * 先在【栈上】把整句拼好，锁里只做一次定长拷贝 —— 锁的持有时间极短。 */
    adbp_lock_init();
    ADBP_LOCK();
    for (i = 0; i < (int)sizeof(g_status) - 1 && tmp[i]; i++)
        g_status[i] = tmp[i];
    g_status[i] = 0;
    ADBP_UNLOCK();

    /* 转发器说的每句话都进日志。这一层最容易出问题（ADB 命令、通道、端口），
     * 现场看不出来，只有日志能带回来。主机测试里 ADBP_LOG 是空的。 */
    ADBP_LOG("转发器 | %s", tmp);
}

static void set_nonblock(SOCKET s)
{
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
}

static void close_conn_why(int i, const char *why);

static void close_conn(int i)
{
    close_conn_why(i, "未说明");
}

static void close_conn_why(int i, const char *why)
{
    if (!g_conn[i].used)
        return;

    /* ★ 现场需要知道「本地连接是谁关的」。
     *   2026-11-07 03:32 的日志里，首帧画面之后每隔 1 秒就
     *   「等版本匹配时链路断开」，但看不出是手机把 ADB 通道关了、
     *   还是我们这边主动关的。这里把服务名和通道号打出来。 */
    {
        const char *svc = (g_conn[i].svc >= 0 && g_conn[i].svc < g_nsvc)
                              ? g_svc[g_conn[i].svc].service : "(?)";
        ADBP_LOG("   [转发] 关闭本地连接：%s（ADB 通道 %d）原因：%s",
                 svc, g_conn[i].chan, why ? why : "?");
    }

    /* ⚠⚠ 这里原来有一颗地雷，必须记下来：
     *
     *     if (g_conn[i].chan > 0)
     *         ADBP_LOCK();                        ← 宏展开成 EnterCriticalSection(...)
     *         adb_close_chan(&g_adb, ...);
     *         ADBP_UNLOCK();                      ← 没有大括号！
     *
     *   ADBP_LOCK() 是宏，展开后是一句普通语句，所以 if 只管住了
     *   EnterCriticalSection 那一句。结果是：
     *     · chan <= 0 时根本没进锁，却照样 LeaveCriticalSection；
     *     · 对一把「自己没持有的」临界区调用 LeaveCriticalSection，
     *       在 WinCE 上会把它的锁计数/持有者搞乱 —— 之后两把线程可能同时
     *       进锁，g_adb 的通道表就被写坏，表象是「数据莫名少了/通道莫名关了」，
     *       和当年那次「加了锁反而更快崩」是同一类毛病，极难查。
     *   现在按注释里本来就想表达的意思改：整个函数体在锁里。 */
    ADBP_LOCK();
    if (g_conn[i].chan > 0)
        adb_close_chan(&g_adb, g_conn[i].chan);
    if (g_conn[i].sock != INVALID_SOCKET)
        closesocket(g_conn[i].sock);
    if (g_conn[i].out) { free(g_conn[i].out); g_conn[i].out = 0; }
    g_conn[i].out_len = 0;
    g_conn[i].out_cap = 0;
    g_conn[i].used = 0;
    g_conn[i].sock = INVALID_SOCKET;
    g_conn[i].chan = 0;
    /* 异步开通道的状态也必须清干净，否则槽位复用时这条连接会被当成
     * "正在开通道"而卡住（conn_drive_open 每轮空转，数据永远发不出去）。 */
    g_conn[i].opening     = 0;
    g_conn[i].open_sent   = 0;
    g_conn[i].open_remote = 0;
    g_conn[i].open_ms     = 0;
    g_conn[i].open_try    = 0;
    ADBP_UNLOCK();
}

/* 把待发数据尽量写进本地 socket。发不完就留着，绝不因为"没发完"关连接。 */
static void conn_flush_local(int i)
{
    if (!g_conn[i].used || g_conn[i].out_len <= 0) return;

    while (g_conn[i].out_len > 0) {
        int n = send(g_conn[i].sock, (const char *)g_conn[i].out,
                     g_conn[i].out_len, 0);
        if (n > 0) {
            if (n < g_conn[i].out_len)
                memmove(g_conn[i].out, g_conn[i].out + n,
                        (size_t)(g_conn[i].out_len - n));
            g_diagFlushB += (unsigned long)n;
            g_conn[i].out_len -= n;
            g_rx_bytes += (unsigned long)n;
        } else if (n < 0 && WSAGetLastError() == WSAEWOULDBLOCK) {
            break;                       /* 客户端暂时没读，留着下轮再发 */
        } else {
            close_conn_why(i, "往本地 socket 送数据出错");
            return;
        }
    }
}

/* 下发：先攒到待发缓冲，再尽量发。缓冲上限 1MB，超了说明客户端真的不读了。 */
static void conn_push_to_local(int i, const unsigned char *d, int n)
{
    if (!g_conn[i].used || n <= 0) return;

    if (g_conn[i].out_len + n > g_conn[i].out_cap) {
        int ncap = g_conn[i].out_cap ? g_conn[i].out_cap : 65536;
        unsigned char *nb;
        while (ncap < g_conn[i].out_len + n) ncap *= 2;
        if (ncap > (1024 * 1024)) ncap = 1024 * 1024;
        if (ncap < g_conn[i].out_len + n) {          /* 真的塞不下了 */
            close_conn_why(i, "本地客户端长时间不读，待发缓冲已满");
            return;
        }
        nb = (unsigned char *)realloc(g_conn[i].out, (size_t)ncap);
        if (!nb) { close_conn_why(i, "内存不足，收不下了"); return; }
        g_conn[i].out = nb;
        g_conn[i].out_cap = ncap;
    }
    memcpy(g_conn[i].out + g_conn[i].out_len, d, (size_t)n);
    g_conn[i].out_len += n;
    g_diagPushB += (unsigned long)n;

    /* ★ 把 CMD 通道收到的头几个字节原样打出来。
     *   现象：七条通道全开、0x18001 也发出去了，紧接着 cl 就报「读负载失败」，
     *   但日志里看不出手机到底回了什么。CMD 头是 8 字节（长度 BE16 + 2 保留 + 类型 BE32），
     *   把前 24 字节按十六进制打出来，一眼能看出是正常应答还是垃圾/错位。 */
    {
        static int nhex;
        if (nhex < 3 && g_conn[i].svc >= 0 && g_conn[i].svc < g_nsvc &&
            strcmp(g_svc[g_conn[i].svc].service, "tcp:7240") == 0) {
            char hx[160];
            int k, o = 0, lim = n < 24 ? n : 24;
            const char *hexd = "0123456789abcdef";
            nhex++;
            for (k = 0; k < lim && o < (int)sizeof(hx) - 4; k++) {
                hx[o++] = hexd[(d[k] >> 4) & 0xF];
                hx[o++] = hexd[d[k] & 0xF];
                hx[o++] = ' ';
            }
            hx[o] = 0;
            ADBP_LOG("   [转发] CMD 收到 %d 字节：%s", n, hx);
        }
    }
    conn_flush_local(i);
}

/* ── 推进一条"正在开通道"的连接（每轮只走一小步，绝不阻塞）──
 *
 * 状态机：
 *   opening && !open_sent  → 发 OPEN（一次，然后置 open_sent）
 *   opening &&  open_sent  → 用 0 超时收应答
 *        0   ：成功 → opening=0，开始正常转发
 *       -3   ：被手机拒绝 → 关掉这条本地连接
 *        1/-1：还没消息 → 下一轮继续
 *       -2   ：设备错 → 关掉并汇报
 *
 * 超时策略：发出 OPEN 后 8 秒还没 OKAY 就重发一次（手机侧 adbd 若忙，
 * 早发的 OPEN 可能被它丢掉）；重发 2 次仍无应答就放弃这条连接。
 */
static void conn_drive_open(int i)
{
    if (!g_conn[i].used || !g_conn[i].opening) return;

    if (!g_conn[i].open_sent) {
        int ls;
        ADBP_LOCK();
        ls = adb_open_begin(&g_adb, g_svc[g_conn[i].svc].service);
        ADBP_UNLOCK();
        if (ls < 0) {
            ADBP_LOG("   [转发] 开通道失败（%s，%d）",
                     g_svc[g_conn[i].svc].service, ls);
            close_conn_why(i, "开 ADB 通道失败（通道表满或写设备出错）");
            return;
        }
        g_conn[i].chan      = ls;
        g_conn[i].open_sent = 1;
        g_conn[i].open_ms   = adbp_now_ms();
        return;
    }

    {
        int st;
        ADBP_LOCK();
        st = adb_open_poll(&g_adb, g_conn[i].chan);
        ADBP_UNLOCK();

        if (st == 0) {
            g_conn[i].opening = 0;
            set_status("已转发 %s → 本机 127.0.0.1:%u",
                       g_svc[g_conn[i].svc].service, g_svc[g_conn[i].svc].lport);
            ADBP_LOG("   [转发] 已转发 %s → 本机 127.0.0.1:%u",
                     g_svc[g_conn[i].svc].service, g_svc[g_conn[i].svc].lport);
            return;
        }
        if (st == -3) {
            close_conn_why(i, "手机端没在监听这个端口（OPEN 被拒）");
            return;
        }
        if (st == -2) {
            close_conn_why(i, "开通道时设备读写出错");
            return;
        }

        /* 还没消息：看看等太久了没有 */
        if ((adbp_now_ms() - g_conn[i].open_ms) > 8000) {
            if (g_conn[i].open_try >= 2) {
                close_conn_why(i, "等手机 OKAY 超时（重发两次仍无应答）");
                return;
            }
            g_conn[i].open_try++;
            /* ★ 重发之前必须先把【这一代】的通道关掉。
             *
             *   adb_open_begin 每次都会占一个新的槽位（ADB_MAX_CHAN 只有 8 个），
             *   而旧的那条既没关、手机侧也还在等 —— 每重发一次就漏一格。
             *   实测重发两三次之后，所有新连接都报
             *     「开 ADB 通道失败（通道表满或写设备出错）」
             *   然后整条转发永久失效，只有重启进程才恢复。
             *   通道的 reuse 冷却期是 600ms，而这里重发的间隔是 8 秒，
             *   所以关掉之后下一轮一定能把槽位拿回来。 */
            ADBP_LOCK();
            if (g_conn[i].chan > 0)
                adb_close_chan(&g_adb, g_conn[i].chan);
            ADBP_UNLOCK();
            g_conn[i].chan = -1;
            g_conn[i].open_sent = 0;      /* 下一轮重发 OPEN */
            ADBP_LOG("   [转发] 等 OKAY 超时，重发 OPEN（第 %d 次）",
                     g_conn[i].open_try + 1);
        }
    }
}

static void conn_push_to_phone(int i, const unsigned char *d, int n)
{
    int bad = 0;

    /* ⚠ 绝不能在这里提前 return —— 忘了 UNLOCK 就是永久死锁，
     *   转发线程会卡在下一轮 ADBP_LOCK 上，表现是「连上之后彻底不动」。
     *   所有出口都走下面的统一解锁。 */
    ADBP_LOCK();
    if (adb_send(&g_adb, g_conn[i].chan, d, n) < 0)
        bad = 1;
    else
        g_tx_bytes += (unsigned long)n;
    ADBP_UNLOCK();

    if (bad)
        close_conn(i);           /* 它自己会再加锁，可重入，不会死锁 */
}

/* 转发被拒时，尝试把手机端拉起来。
 * 为什么要做这件事：如果手机上的 CarLife/Jovi InCar 没在运行，手机本地
 * 7240 端口就没人监听，adbd 会直接拒绝我们的 OPEN。EasyConnected 是靠
 * 往手机推一个 carman 程序并执行来解决的；我们用 ADB 的 shell 服务更省事：
 * 先列包名找到 CarLife，再用 monkey 启动它。 */
/* 让 Android 自己告诉我们这个包的【启动 Activity】叫什么。
 *
 * 这比写死包名和 Activity 名靠谱得多：vivo / OPPO / 小米 的组件名各不相同，
 * 而且 com.baidu.carlife 在多数手机上是【无界面组件】，没有 LAUNCHER 图标，
 * 所以 `monkey -c android.intent.category.LAUNCHER` 会直接失败
 * （原来就只用这一条命令，等于赌手机端有启动图标）。
 *
 * cmd package resolve-activity 是 Android 7+ 自带的，各家 ROM 都有。 */
static int resolve_activity(const char *pkg, char *out, int cap)
{
    char cmd[320];
    char buf[1024];
    char *p, *q;

    if (!pkg || !out || cap <= 0) return -1;
    out[0] = 0;

    snprintf(cmd, sizeof(cmd) - 1, "cmd package resolve-activity --brief %s", pkg);
    buf[0] = 0;
    /* 自己加锁做纵深防御：现在只从 launch_body 调（那边已持锁，可重入无害），
     * 但万一日后别处调用，也不会漏锁。 */
    ADBP_LOCK();
    {
        int rr = adb_run_shell(&g_adb, cmd, buf, (int)sizeof(buf) - 1, 6000);
        ADBP_UNLOCK();
        if (rr != 0)
            return -1;
    }

    /* 输出形如：com.baidu.carlife/com.baidu.carlife.CarlifeActivity */
    p = strchr(buf, '/');
    if (!p) return -1;
    p++;
    q = p;
    while (*q && *q != '\r' && *q != '\n' && *q != ' ' && *q != '\t') q++;
    if (q == p || (int)(q - p) >= cap) return -1;
    memcpy(out, p, (size_t)(q - p));
    out[q - p] = 0;
    return 0;
}

/* 确认这个包【真的在跑】。
 * 这一步把「已尝试启动」变成「确认真起来了」——
 * 车机没法实测，所以任何"我发过命令了"都不算数，必须有事实。 */
static int pkg_running(const char *pkg)
{
    char cmd[320];
    char buf[512];
    const char *p;

    if (!pkg) return -1;
    snprintf(cmd, sizeof(cmd) - 1, "pidof %s", pkg);
    buf[0] = 0;
    ADBP_LOCK();
    {
        int rr = adb_run_shell(&g_adb, cmd, buf, (int)sizeof(buf) - 1, 3000);
        ADBP_UNLOCK();
        if (rr != 0)
            return -1;                   /* 问不出来 —— 不算"没在跑" */
    }
    p = buf;
    while (*p == ' ' || *p == '\r' || *p == '\n' || *p == '\t') p++;
    /* pidof 有数字输出 = 进程在 */
    return (*p >= '0' && *p <= '9') ? 1 : 0;
}

/* ⚠ 不变量：本函数【只能】由 adbp_launch_phone_app 调用 —— 那里整体持着
 *   ADB 锁。直接调它会让 ADB 访问逃出锁外（这就是当初那个双线程竞态）。 */
static int launch_body(char *detail, int cap)
{
    char  buf[8192];
    char  pkg[208];
    char  act[256];
    char  cmd[600];
    int   r;
    int   running;

    if (detail && cap > 0) detail[0] = 0;

    ADBP_LOG("向手机发 shell: pm list packages");
    r = adb_run_shell(&g_adb, "pm list packages", buf, (int)sizeof(buf), 6000);
    if (r != 0) {
        ADBP_LOG("   失败，返回 %d", r);
        snprintf(g_note, sizeof(g_note) - 1, "列包名失败（adb_run_shell 返回 %d）", r);
        if (detail) snprintf(detail, (size_t)cap, "%s", g_note);
        return -1;
    }

    /* 把清单留一份，现场可以直接看手机里智能车载到底叫什么 */
    snprintf(g_pkgs, sizeof(g_pkgs) - 1, "%s", buf);
    g_pkgs[sizeof(g_pkgs) - 1] = 0;

    if (adb_find_carlife_pkg(buf, pkg, (int)sizeof(pkg)) != 0) {
        snprintf(g_note, sizeof(g_note) - 1,
                 "手机里没找到智能车载的包（认得 %d 字节包名清单，首字节 0x%02X）",
                 (int)strlen(buf), (int)(unsigned char)buf[0]);
        if (detail) snprintf(detail, (size_t)cap, "%s", g_note);
        return -1;
    }

    /* ── ① 先问 Android 要启动 Activity，再 am start 指过去 ──
     * 这条路对"无界面组件"也有效，是最通用的一条。 */
    act[0] = 0;
    ADBP_LOG("向手机发 shell: cmd package resolve-activity --brief %s", pkg);
    if (resolve_activity(pkg, act, (int)sizeof(act)) == 0) {
        ADBP_LOG("   拿到启动项: %s", act);
        snprintf(cmd, sizeof(cmd) - 1, "am start -n %s/%s", pkg, act);
        ADBP_LOG("向手机发 shell: %s", cmd);
        buf[0] = 0;
        adb_run_shell(&g_adb, cmd, buf, (int)sizeof(buf) - 1, 8000);
        ADBP_LOG("   手机回: %s", buf[0] ? buf : "(空)");
    } else {
        /* ★ 回退：直接用【车机上已验证的答案】。
         *
         * 这台车机上真正能用的那个实现（CECarLife.exe）里，字符串明确写着：
         *     shell:am start -n com.baidu.carlife/com.baidu.carlife.CarlifeActivity
         * 这是它实际在车机上跑通的命令，比我们自己猜的可靠得多。
         *
         * resolve-activity 失败时（老 ROM / 权限受限 / 组件名特殊），
         * 直接照搬这条已知正确的。 */
        ADBP_LOG("   没问到启动项，改用已知正确的组件名");
        snprintf(cmd, sizeof(cmd) - 1,
                 "am start -n %s/%s.CarlifeActivity", pkg, pkg);
        ADBP_LOG("向手机发 shell: %s", cmd);
        buf[0] = 0;
        adb_run_shell(&g_adb, cmd, buf, (int)sizeof(buf) - 1, 8000);
        ADBP_LOG("   手机回: %s", buf[0] ? buf : "(空)");
    }

    /* ── ② 确认在不在跑；不在就用 monkey 兜一次 ── */
    running = pkg_running(pkg);
    if (running != 1) {
        snprintf(cmd, sizeof(cmd) - 1,
                 "monkey -p %s -c android.intent.category.LAUNCHER 1", pkg);
        ADBP_LOG("向手机发 shell: %s", cmd);
        buf[0] = 0;
        adb_run_shell(&g_adb, cmd, buf, (int)sizeof(buf) - 1, 8000);
        ADBP_LOG("   手机回: %s", buf[0] ? buf : "(空)");
    }

    /* ── ③ 再确认一次，把结果写进 detail 给人看 ──
     *
     * ⚠⚠ 返回值语义（踩过坑，务必看清）：
     *    0  = 「启动动作已经做过了，你可以去重试端口了」
     *    而【不是】「我确认它已经在跑了」。
     *
     *    踩的坑：一开始写成 pidof 确认在跑才算成功，于是……
     *      · 很多手机（以及主机测试里的假手机）根本不允许 shell 查询别的进程，
     *        pidof 返回空 → 判为没起来 → 返回 -1
     *      · 调用方 open_with_retry 看到 -1 就【直接放弃重试】
     *      · 而重试才是真正把连接做起来的动作
     *    结果：启动命令发了、手机端也真起来了，转发器却再也不去重试端口，
     *    车机上表现就是「一直连不上」。
     *
     *    这个坑是主机端到端测试抓出来的：
     *      ❌ ★ 启动后重试 tcp:7240 成功   tcp:7240 出现 1 次
     *
     *    所以：验证结果只写进 detail 给人看，绝不拿它决定要不要重试。 */
    running = pkg_running(pkg);
    if (running == 1)
        snprintf(g_note, sizeof(g_note) - 1, "已确认 %s 在手机端运行，重试端口", pkg);
    else if (running == 0)
        snprintf(g_note, sizeof(g_note) - 1,
                 "%s 已拉起（手机不允许查进程，无法进一步确认），重试端口", pkg);
    else
        snprintf(g_note, sizeof(g_note) - 1,
                 "%s 已拉起（无法查询进程状态），重试端口", pkg);

    if (detail) snprintf(detail, (size_t)cap, "%s", g_note);
    return 0;                       /* 启动动作已完成 → 调用方应当重试 */
}

/* 对外的入口：加锁版。函数体在 launch_body 里。
 * 这一整段会做 3~4 次 shell 往返（最坏几十秒），全程持锁 ——
 * 期间转发线程不碰 ADB。这是刻意的：这段时间手机端还没起来，
 * 本来也没有数据要转发。 */
int adbp_launch_phone_app(char *detail, int cap)
{
    int r;
    adbp_lock_init();
    ADBP_LOCK();
    r = launch_body(detail, cap);
    ADBP_UNLOCK();
    return r;
}


const char *adbp_phone_packages(void)
{
    return g_pkgs;
}

/* 借已建立的 ADB 通道在手机上跑一条 shell 命令。
 * ⚠ 一定要加锁：转发线程和会话线程共用同一个 g_adb，通道表是按槽位下标算的，
 *   两边同时动会把通道分配搞坏（见文件开头那段说明）。 */
int adbp_shell(const char *cmd, char *out, int cap, int timeout_ms)
{
    char tmp[1024];
    int  r, i, o = 0;

    if (!cmd || !out || cap <= 0) return -1;
    out[0] = 0;
    tmp[0] = 0;

    adbp_lock_init();
    ADBP_LOCK();
    r = adb_run_shell(&g_adb, cmd, tmp, (int)sizeof(tmp) - 1, timeout_ms);
    ADBP_UNLOCK();
    if (r != 0) return r;

    /* 去掉行尾的 \r \n 和多余空白 —— 输出要当普通一行日志用，
     * 夹带换行会把日志的时间戳列冲乱。 */
    for (i = 0; tmp[i] && o < cap - 1; i++) {
        char c = tmp[i];
        if (c == '\r' || c == '\n' || c == '\t') c = ' ';
        out[o++] = c;
    }
    out[o] = 0;

    /* 顺手把尾部空格修掉 */
    while (o > 0 && out[o - 1] == ' ') out[--o] = 0;
    return 0;
}

const char *adbp_last_note(void)
{
    return g_note;
}

/* 打开一条转发；被拒就先试着把手机端拉起来，然后重试一次。
 * 必须由持有设备的那个线程调用（内部会收发 ADB 数据）。 */
static int open_with_retry(const char *service)
{
    int id;
    adbp_lock_init();
    ADBP_LOG("   [转发] 正在为 %s 打开 ADB 通道 ...", service);
    ADBP_LOCK();
    id = adb_open(&g_adb, service);
    ADBP_UNLOCK();
    ADBP_LOG("   [转发] %s 的 ADB 通道结果 id=%d", service, id);

    if (id >= 0)
        return id;
    if (!g_auto_launch)
        return id;            /* 有线模式：不在 ADB 上做耗时操作（见 g_auto_launch 说明）*/
    if (g_tried_launch)
        return id;
    g_tried_launch = 1;

    set_status("手机端没在跑，正在尝试拉起 ...");
    {
        char detail[256];
        if (adbp_launch_phone_app(detail, (int)sizeof(detail)) == 0) {
            set_status("%s，等它起来 ...", detail);
            ADBP_SLEEP(2500);                /* 给它一点启动时间 */
            ADBP_LOCK();
            id = adb_open(&g_adb, service);
            ADBP_UNLOCK();
        } else {
            set_status("%s", detail);
        }
    }
    return id;
}

/* 一条转发线程正在跑的标记。
 * ★ 现场反复出现「两条转发线程」（日志里『缓冲已分配』出现两次、
 *   有时还能看到两个 CreateThread 返回值）：两条线程同时 select/recv
 *   同一批 socket，一条把数据取走、另一条 recv 得到 0 就把连接关掉，
 *   另一条还在用那条连接 —— 2026-11-07 03:18 那次崩溃就发生在
 *   『select 可读 r=1』之后的第一条上行上，正是这个竞态。
 *   这里做单实例保护：重复进入直接退出。 */
static volatile LONG g_thread_alive;

static ADBP_THREAD_RET ADBP_API adbp_thread(ADBP_THREAD_ARG arg)
{
    unsigned char *buf;
    (void)arg;

    if (InterlockedExchange(&g_thread_alive, 1) != 0) {
        ADBP_LOG("   [转发线程] 已有一条在跑，本次直接退出（避免两条抢同一批 socket）");
        return 0;
    }
    buf = (unsigned char *)malloc(ADBP_BUF);

    /* 线程一进来就先记一笔 —— 有了它，日志就能分清
     * 「卡在起线程之前」和「线程起来了但里面卡住」这两种完全不同的情况。 */
#ifndef ADBP_HOST_TEST
    ADBP_LOG("   [转发线程] 已启动，要转发 %d 条服务（线程 id=%d）",
             g_nsvc, (int)GetCurrentThreadId());
#else
    ADBP_LOG("   [转发线程] 已启动，要转发 %d 条服务", g_nsvc);
#endif

    /* ★ 握手已经完成（能走到这里说明 CNXN/认证都过了），
     *   现在才把读线程接上 —— 之后读走环形缓冲，不再和写抢通道。
     *   握手阶段用的是直接阻塞读，和探针一致。 */
#ifndef ADBP_HOST_TEST
    /* ★★ 单线程轮转模式：不启读线程。
     *
     *   这台机的驱动是「半双工 + 读不可取消」：
     *     · 有一层读挂在驱动里时，任何 WriteFile 都永远不返回（现场铁证：
     *       OPEN 的 24 字节写卡了 100 秒，日志停在『即将 WriteFile』）；
     *     · CancelIo 在这台机器的 coredll 上取不到，读收不回来；
     *     · 换第二个句柄也没用 —— 串行发生在管道层。
     *
     *   所以唯一可行的模型是【整个设备只让一个线程碰】：
     *     ① 先把本地待发的数据全部写完（此刻没有读在飞，写必成功）
     *     ② 再去阻塞读（最多等驱动自己返回）
     *   读的时候本地数据在 socket 缓冲里排队，读一返回就轮到写。
     *   只要手机有数据流（视频），读会很快返回，触摸最多晚一帧；
     *   手机彻底不说话时，最坏停顿 = 驱动自己的超时（约 30 秒）。
     */
    ADBP_LOG("   [转发线程] 单线程轮转模式：不启读线程（半双工驱动唯一可行的模型）");
#else
    ADBP_LOG("   [转发线程] 读线程已接管设备");
#endif

    if (!buf) {
        ADBP_LOG("   [转发线程] 内存不足（要 %d 字节）", (int)ADBP_BUF);
        set_status("内存不足，转发器无法启动");
        g_stop = 1;
        g_running = 0;
        InterlockedExchange(&g_thread_alive, 0);
        return 0;
    }
    ADBP_LOG("   [转发线程] 缓冲已分配 %d 字节", (int)ADBP_BUF);

    {
    int tick = 0;
    while (!g_stop) {
        /* ★ 每约 3 秒报一次累计收发字节。
         *   这是"到底通没通"的唯一硬证据：
         *     上行 0        → 我们连写都没写出去（协议层没发，或 socket 没通）
         *     上行>0 下行 0 → 数据到了手机，手机一个字节都不回
         *   两种情况的排查方向完全相反，没有这行只能靠猜。 */
        if (++tick >= 300) {
            int oi, pending = 0, ocap = 0;
            tick = 0;
            for (oi = 0; oi < ADBP_MAX_CONN; oi++) {
                pending += g_conn[oi].out_len;
                ocap    += g_conn[oi].out_cap;
            }
            /* 内存相关计数一起打：崩溃前如果它们在涨，就是泄漏 */
            ADBP_LOG("   [转发] 上行 %lu 字节 / 下行 %lu 字节 · 待发 %d/%d · 通道缓冲 %d",
                     g_tx_bytes, g_rx_bytes, pending, ocap, adb_rx_cap_total());
            /* 逐环：pump(调用/有数据) → recv(次数/字节) → push → flush
             * 哪一环是 0，断点就在它前面。 */
            ADBP_LOG("   [逐环] pump %lu/%lu · recv %lu 次 %lu 字节 · push %lu · flush %lu",
                     g_diagPumpN, g_diagPumpOk, g_diagRecvN, g_diagRecvB,
                     g_diagPushB, g_diagFlushB);
        }
        fd_set rf;
        struct timeval tv;
        int    i, r, maxfd = -1;
        int    did_io = 0;      /* 这一轮有没有处理过本地侧的事（accept / 上行）*/

        /* ⓪' 推进还挂在"开通道"状态的连接。
         *
         *   这一步必须放在收流之前，而且每轮只做一小步（发一次 OPEN，或
         *   用 0 超时看一眼应答），绝不在这里等 OKAY ——
         *   否则等待期间手机堆过来的视频就没人取了。
         *
         *   现场症状（2026-11-07）：第一帧出来之后画面不再更新。
         *   原因之一就是原来在 accept 里同步 open_with_retry()，
         *   最长 8 秒不碰设备，驱动缓冲被手机写满后停发。 */
        for (i = 0; i < ADBP_MAX_CONN; i++) {
            if (!g_conn[i].used || !g_conn[i].opening) continue;
            conn_drive_open(i);
            did_io = 1;
        }

        /* ⓪ 先把上一轮没发完的下发数据尽量发出去 */
        for (i = 0; i < ADBP_MAX_CONN; i++) {
            if (!g_conn[i].used || g_conn[i].out_len <= 0) continue;
            conn_flush_local(i);
            if (g_conn[i].used && g_conn[i].out_len > 0)
                did_io = 1;      /* 还有积压：本轮别去做阻塞读，先把它送出去 */
        }

        /* ① 先看本地有没有数据要发往手机 */
        FD_ZERO(&rf);
        for (i = 0; i < g_nsvc; i++) {
            if (g_svc[i].lsn == INVALID_SOCKET) continue;
            FD_SET(g_svc[i].lsn, &rf);
            if ((int)g_svc[i].lsn > maxfd) maxfd = (int)g_svc[i].lsn;
        }
        for (i = 0; i < ADBP_MAX_CONN; i++) {
            if (!g_conn[i].used) continue;
            /* 还在开 ADB 通道的连接先不监听它的可读：
             * 此时把上行数据取出来也送不出去（通道没有 remote_id），
             * 反而会因为"读了没发"而丢失。让数据留在内核缓冲里，
             * 通道开好后下一轮自然就把它们读出来发走。
             * 窗口只有几十毫秒，客户端那边的背压完全可以接受。 */
            if (g_conn[i].opening) continue;
            FD_SET(g_conn[i].sock, &rf);
            if ((int)g_conn[i].sock > maxfd) maxfd = (int)g_conn[i].sock;
        }
        if (maxfd < 0) {
            ADBP_SLEEP(10);
            continue;
        }

        /* ⚠ nfds 必须传「最大 fd + 1」，不能图省事写 0。
         *   WinSock 会忽略这个参数，但 POSIX 是靠它决定要检查哪些位的 ——
         *   传 0 等于「一个 fd 都不用看」，select 会立刻返回且什么都不报告，
         *   于是新连接永远 accept 不到（表象是客户端 connect 成功但没反应，
         *   因为内核完成了握手、应用层却没接手）。
         *   同样的坑在 carlife.c 里也踩过一次，两处都已修。 */
        tv.tv_sec = 0;
        tv.tv_usec = 10000;                    /* 10 毫秒一轮 */
        r = select(maxfd + 1, &rf, NULL, NULL, &tv);

        /* ★ 前 6 轮把 select 的结果打出来。
         *   转发线程"活着但没在干活"和"已经死了"在日志上长得一模一样：
         *   两种情况下客户端 connect 都能成功（TCP 层就完成了），
         *   只是没人 accept —— 本地看起来"通道已连接"，手机上却一个字节都没收到。
         *   有了这行就能分开：一直有输出 = 在转，一次都没有 = 卡在 select 里。 */
        {
            static int dbgsel;
            if (dbgsel < 6) {
                dbgsel++;
                ADBP_LOG("   [转发] 循环 #%d select=%d maxfd=%d", dbgsel, r, maxfd);
            }
        }

        if (r > 0) {
            {   /* select 说"有东西可读"——记下前几次，确认本地数据能不能被看到 */
                static int dbsel;
                if (dbsel < 8) { dbsel++; ADBP_LOG("   [转发] select 可读 r=%d", r); }
            }
            /* 新连接 */
            for (i = 0; i < g_nsvc; i++) {
                if (g_svc[i].lsn == INVALID_SOCKET) continue;
                if (!FD_ISSET(g_svc[i].lsn, &rf)) continue;
                for (;;) {
                    SOCKET c = accept(g_svc[i].lsn, NULL, NULL);
                    int    k, slot = -1;
                    if (c == INVALID_SOCKET) break;
                    for (k = 0; k < ADBP_MAX_CONN; k++)
                        if (!g_conn[k].used) { slot = k; break; }
                    if (slot < 0) { closesocket(c); break; }
                    set_nonblock(c);
                    /* ★★ 先看这条连接是不是「已经死掉的陈旧连接」。
                     *
                     *   现场（2026-11-07 02:23）：
                     *       373.418 select 可读 r=1 → 接受本地连接：tcp:7240
                     *       373.446 CMD 通道已连接 127.0.0.1:49159   ← 客户端在这之后才连
                     *   也就是说：转发器接受的是【上一轮重连留下的、客户端早已关闭】
                     *   的连接，当前这轮的连接还在 backlog 里排队。
                     *   陈旧连接上没有数据（select 永远不报可读），于是转发器
                     *   一头扎进设备阻塞读，把当前会话饿死 —— 这就是
                     *   「七条通道全开、却一个上行字节都没有」的真正原因。
                     *
                     *   对端已关闭时 recv 立刻返回 0，用 MSG_PEEK 探一下即可。 */
#ifndef MSG_PEEK
#define MSG_PEEK 0x2
#endif
                    {
                        char probe;
                        int pr = recv(c, &probe, 1, MSG_PEEK);
                        if (pr == 0) {
                            ADBP_LOG("   [转发] 丢弃一条陈旧连接（%s，对端早已关闭）",
                                     g_svc[i].service);
                            closesocket(c);
                            continue;
                        }
                    }
                    ADBP_LOG("   [转发] 接受本地连接：%s（第 %d 条通道已开）",
                             g_svc[i].service, slot + 1);
                    g_conn[slot].used = 1;
                    g_conn[slot].sock = c;
                    g_conn[slot].svc  = i;
                    /* ★★ 开通道【不在这里同步等 OKAY】。
                     *
                     *   原来这里是 open_with_retry()：发 OPEN 后同步等手机的 OKAY，
                     *   最长等 8 秒。而这条线程同时也负责收视频。
                     *   七条通道是一条条接进来的，中途某条等 OKAY 时，
                     *   转发循环整整停住 —— 手机还在按 10 fps 往驱动里堆数据，
                     *   没人去取；驱动缓冲满后手机停发，解码线程断顿，
                     *   看门狗判定"画面停住"→ 重连 → 关七条通道 → 黑屏。
                     *
                     *   这正是「第一帧出来之后就不再更新」的第二个成因。
                     *
                     *   现在：立刻返回，把"发 OPEN + 等 OKAY"折进主循环的
                     *   非阻塞状态机（见下面的 conn_service_opening），
                     *   收流与开通道交替进行，谁都不会把谁饿死。 */
                    g_conn[slot].chan      = 0;
                    g_conn[slot].opening   = 1;
                    g_conn[slot].open_sent = 0;
                    g_conn[slot].open_try  = 0;
                    g_conn[slot].open_ms   = adbp_now_ms();
                    ADBP_LOG("   [转发] 通道排队中：%s（稍后在本轮循环里发 OPEN）",
                             g_svc[i].service);
                }
            }

            /* 本地→手机 */
            for (i = 0; i < ADBP_MAX_CONN; i++) {
                if (!g_conn[i].used) continue;
                if (!FD_ISSET(g_conn[i].sock, &rf)) continue;
                r = recv(g_conn[i].sock, (char *)buf, ADBP_BUF, 0);
                if (r == 0) {
                    close_conn_why(i, "本地客户端关闭了连接");
                } else if (r > 0) {
                    did_io = 1;
                    {   /* 前一两次上行一定要打出来：这是"协议层真的发出去了"的证据 */
                        static int dbgtx;
                        if (dbgtx < 4) {
                            dbgtx++;
                            ADBP_LOG("   [转发] 上行 %d 字节 → %s（ADB 通道 %d）",
                                     r, g_svc[g_conn[i].svc].service, g_conn[i].chan);
                        }
                    }
                    conn_push_to_phone(i, buf, r);
                    g_last_tx_ms = adbp_now_ms();
                } else {
                    /* 非阻塞 socket 上 EWOULDBLOCK 是正常的，不算错 */
                    if (WSAGetLastError() != WSAEWOULDBLOCK)
                        close_conn_why(i, "本地收数据出错");
                }
            }
        }

        /* ② 收设备这一侧
         *
         *   ★★ 单线程轮转下这一步是【阻塞】的（没数据就一直等驱动返回）。
         *   所以必须给它加两个闸门，否则会把整个转发器饿死：
         *
         *     闸门 1：一条通道都没开时，绝不读设备。
         *       现场（2026-11-07 01:51）：循环 #1 之后转发线程直接卡在读里，
         *       客户端的 7 条连接全在 backlog 里排队，一条都没被 accept ——
         *       因为读调用不返回，循环回不到 ①。
         *     闸门 2：这一轮已经处理过本地侧的事（accept/上行）时，先不读。
         *       让"写"总是优先，读只在真的无事可做时发生。
         *
         *   两条合起来就是：本地侧有事就先干完，没事了才去阻塞等手机。 */
        {
            int any_conn = 0;
            for (i = 0; i < ADBP_MAX_CONN; i++)
                if (g_conn[i].used) { any_conn = 1; break; }
            if (any_conn && !did_io) {
                /* ★ 最后一道确认：进阻塞读之前再看一眼本地 socket。
                 *   上面那次 select 到这行之间有几十毫秒，客户端的命令
                 *   完全可能刚好在这段窗口里到达；一旦进了阻塞读，
                 *   这些字节就得等设备读返回（最坏 30 秒）才能发出去。
                 *   所以这里用 0 超时再 select 一次，有数据就跳过读。 */
                fd_set qf;
                struct timeval zt;
                int qi;
                FD_ZERO(&qf);
                for (qi = 0; qi < ADBP_MAX_CONN; qi++) {
                    if (!g_conn[qi].used) continue;
                    FD_SET(g_conn[qi].sock, &qf);
                }
                zt.tv_sec = 0;
                zt.tv_usec = 0;
                if (select(0, &qf, NULL, NULL, &zt) > 0)
                    continue;      /* 本地有活，回去先处理，别读 */
                /* ★★ 批处理宽限期：刚往设备写过东西的这几秒内，【先不读】。
                 *
                 *   原因：这个驱动的读一旦发出就收不回来（CancelIo 不可用），
                 *   而 CarLife 的几个握手步骤手机是【不回应的】（0x10002 就不回）。
                 *   现场（2026-11-07 02:31）：
                 *       239.947 上行 12 字节 → tcp:7240     ← 0x18001 送进去了
                 *       239.955 进入阻塞读（有连接=1）
                 *       ——之后 30 秒没有返回，后面 0x18027/0x18007/0x18009
                 *         全堵在本地 socket 里发不出去
                 *   也就是说：我们问了第一句就开始等回话，而对方根本不回这一句，
                 *   于是整条握手链被冻住。
                 *
                 *   对策：把「问」攒一会儿再「听」。客户端的握手是一串连发的
                 *   命令（0x18001 → 0x18027 → HU_INFO → 0x18007 → 0x18009），
                 *   它们会在几秒内全部到达；等命令都发完、且安静了 GRACE 毫秒，
                 *   才去做那次阻塞读。那时手机已经开始推视频，读立刻就能返回。
                 *
                 *   代价：手机的回话最多晚 GRACE 毫秒送到协议层。
                 *   协议层对握手阶段的超时本来就是容忍的（"部分实现不回声"），
                 *   所以这个延迟不影响正确性；而视频一旦开始，读会持续有数据，
                 *   宽限期立刻就不再起作用（一直在读写交替）。 */
                /* ★★ 宽限期只在「还一帧下行都没收到」时生效。
                 *
                 *   原来它无条件生效：每次往手机写过东西之后的 5 秒内都不许读。
                 *   而 CarLife 在投屏过程中客户端会持续上行（心跳、触摸、按键），
                 *   每一次上行都会把 g_last_tx_ms 刷新 —— 于是宽限期反复重开，
                 *   转发器几乎永远进不了读。
                 *
                 *   后果：手机按 10 fps 往驱动里堆视频，我们迟迟不去取，
                 *   驱动缓冲满了之后手机端就不再发新帧；
                 *   解码线程拿不到新帧，看门狗判定"画面停住"→ 主动重连
                 *   → 关掉全部七条通道 → 屏幕被刷黑。
                 *   现象就是「第一帧出来了，然后就黑屏」。
                 *
                 *   宽限期当初是为了解决"问了第一句就开始等回话、而对方不回这一句"
                 *   的握手死锁。那个场景只发生在【首帧之前】。
                 *   一旦下行有字节，说明已经在正常收流，宽限期就是纯障碍 —— 立刻取消。 */
                if (g_rx_bytes == 0 &&
                    (adbp_now_ms() - g_last_tx_ms) < ADBP_TX_GRACE_MS) {
                    ADBP_SLEEP(5);     /* 首帧之前：还在命令爆发期，先别读 */
                    continue;
                }
                {   /* 阻塞读的前后各记一次：卡在哪一头一目了然 */
                    static int dbblk;
                    if (dbblk < 6) { dbblk++; ADBP_LOG("   [转发] 进入阻塞读（有连接=%d）", any_conn); }
                }
                ADBP_LOCK();
                /* 传 0 (=阻塞到有数据或驱动返回)，和参考实现一致。
                 * 会不会卡死取决于上层什么时候允许走到这里 ——
                 * 由上面的宽限期控制，不是靠这里的超时值。 */
                /* 传 100ms 上界：不能无限期卡在这里，
                 * 否则主循环的 flush/accept 全部停摆（见 adbio_ce.c 的说明）。 */
                r = adb_pump(&g_adb, 100);
                ADBP_UNLOCK();
                g_diagPumpN++;
                if (r > 0) g_diagPumpOk++;
                {
                    static int dbret;
                    if (dbret < 6) { dbret++; ADBP_LOG("   [转发] 阻塞读返回 r=%d", r); }
                }
                if (r < 0) {
                    set_status("ADB 通道断了（错误 %d）", r);
                    g_stop = 1;
                    break;
                }
            }
        }

        /* ③ 设备→本地 */
        for (i = 0; i < ADBP_MAX_CONN; i++) {
            if (!g_conn[i].used) continue;
            if (g_conn[i].chan < 1) continue;   /* 还在开通道，没有可读的通道 */
              for (;;) {
                  int n;
                  /* 取数据要加锁；往本地 socket 送数据【不锁】——
                   * 送数据可能阻塞，把它圈进锁里会把「拉起手机端」那几十秒拖得更长。 */
                  ADBP_LOCK();
                  n = adb_recv(&g_adb, g_conn[i].chan, buf, ADBP_BUF);
                  ADBP_UNLOCK();
                  if (n <= 0) break;
                  g_diagRecvN++;
                  g_diagRecvB += (unsigned long)n;
                  conn_push_to_local(i, buf, n);
                  if (!g_conn[i].used) break;
              }
              /* 正在开通道的连接不查 closed：它的 chan 可能还是 0 或刚分配、
               * 尚未收到 OKAY，用一条还没建立的通道去问"关了没有"没有意义，
               * 而且会把刚排队好的连接误判成已关闭。由 conn_drive_open 统一裁决。 */
              if (g_conn[i].used && !g_conn[i].opening && g_conn[i].chan >= 1) {
                  int cls;
                  ADBP_LOCK();
                  cls = adb_chan_closed(&g_adb, g_conn[i].chan);
                  ADBP_UNLOCK();
                  if (cls)
                      close_conn_why(i, "手机端发 CLSE 关掉了这条 ADB 通道");
              }
        }
    }
    }

    free(buf);
    g_running = 0;
    InterlockedExchange(&g_thread_alive, 0);
    return 0;
}

/* 核心：用给定的设备 I/O 启动转发。
 * 单独拿出来是为了能在电脑上用 socket 假装成设备，端到端验证转发逻辑。 */
int adbp_start_with_io(ADB_IO io, const char * const *services, int n_services,
                       unsigned short *local_ports, char *reason, int reason_cap)
{
#ifndef ADBP_HOST_TEST
    WSADATA wsa;
#endif
    int     i;
    static volatile LONG starting;

    if (reason && reason_cap > 0) reason[0] = 0;

    /* ★★ 重入保护：两个线程同时跑这一套会把 ADB 层彻底搞坏。
     *
     *   现场日志（2026-11-07 01:02，WinCE 平板）里出现了【两次完整握手】：
     *       134.394 握手完成 maxdata 0x40000
     *       134.394 [转发] ADB 握手成功，开始建本地监听     ← 第一套
     *       ……建到第 7 条 listen 成功……
     *       134.502 [握手] 收到包 (0x4e584e43)              ← 又来一次 CNXN
     *       134.505 握手完成 maxdata 0x40000
     *       134.505 [转发] ADB 握手成功，开始建本地监听     ← 第二套
     *   第二次 adb_connect 会 memset 整个 ADB 结构（含通道表），
     *   把第一套正在用的状态清零 —— 之后 adb_open 永远等不到 OKAY，
     *   转发线程就卡死在 accept 之后，一条连接都转发不出去。
     *   （日志对得上：7 条连接只 accept 了 1 条，且永远没有"上行"。）
     *
     *   这一层挡住重复进入；真出现就明说，不再静默把状态搅乱。 */
    if (InterlockedExchange(&starting, 1) != 0) {
        ADBP_LOG("   [转发] 上一次启动还没结束，忽略这次重复调用");
        if (reason && reason_cap > 0) {
            const char *m = "转发器正在启动中";
            int k = 0;
            while (m[k] && k < reason_cap - 1) { reason[k] = m[k]; k++; }
            reason[k] = 0;
        }
        return -4;
    }

    adbp_lock_init();
    {
        static int nstart;
        nstart++;
        ADBP_LOG("   [转发] adbp_start 第 %d 次进入（g_running=%d pid=%d 线程=%d）",
                 nstart, g_running, (int)GetCurrentProcessId(), (int)GetCurrentThreadId());
    }

    g_stop = 0;
    g_running = 0;
    g_tx_bytes = g_rx_bytes = 0;
    g_nsvc = 0;
    /* ⚠ 每次启动都要清掉「本进程已经试过拉起手机端」这颗旗标。
     *   open_transport 会反复调 adbp_start（最多 60 次），旗标留着的话，
     *   后面几轮即使手机端真没起来也不会再拉。 */
    g_tried_launch = 0;

    for (i = 0; i < ADBP_MAX_CONN; i++) {
        /* ★ 待发缓冲必须一并清掉：只置 used=0 会把上一轮剩下的
         *   out/out_len 留着，下一轮同一个槽位复用时就会把【上一轮的旧字节】
         *   发给新连接（甚至把已释放的指针再 free 一次）—— 直接崩。 */
        /* 只有在"这条连接已经没人用了"时才释放，避免和还在跑的转发线程抢 */
        if (!g_conn[i].used && g_conn[i].out) {
            free(g_conn[i].out);
            g_conn[i].out = 0;
            g_conn[i].out_len = 0;
            g_conn[i].out_cap = 0;
        }
        g_conn[i].used = 0;
        g_conn[i].sock = INVALID_SOCKET;
        g_conn[i].chan = 0;
        g_conn[i].opening = 0;
        g_conn[i].open_sent = 0;
        g_conn[i].open_remote = 0;
        g_conn[i].open_ms = 0;
        g_conn[i].open_try = 0;
    }
    for (i = 0; i < ADBP_MAX_SVC; i++) {
        g_svc[i].used = 0;
        g_svc[i].lsn  = INVALID_SOCKET;
    }

#ifndef ADBP_HOST_TEST
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        if (reason) snprintf(reason, (size_t)reason_cap, "Winsock 初始化失败");
        InterlockedExchange(&starting, 0);
        return -1;
    }
#endif
    if (n_services <= 0 || n_services > ADBP_MAX_SVC) {
        if (reason) snprintf(reason, (size_t)reason_cap, "服务数量不对");
        InterlockedExchange(&starting, 0);
        return -2;
    }

    /* ① 连上并完成认证 */
    {
        int r;
#ifndef ADBP_HOST_TEST
        adb_set_trace(adb_trace_log);      /* 握手的每一步都进日志 */
#endif
        r = adb_connect(&g_adb, io);
        if (r != 0) {
            if (reason) {
                switch (r) {
                case -3:
                    snprintf(reason, (size_t)reason_cap,
                             "手机拒绝了 ADB 授权。"
                             "请在手机上点「允许 USB 调试」后重试");
                    break;
                case -4:
                    /* 包发出去了、手机一个字都没回。
                     * 这是「手机上没开 USB 调试」最典型的表现。 */
                    snprintf(reason, (size_t)reason_cap,
                             "手机没应答（USB 调试可能没打开，"
                             "或没点「允许 USB 调试」）");
                    break;
                case -5:
                    snprintf(reason, (size_t)reason_cap,
                             "ADB 设备读写失败（设备名认到了，但数据进不去）");
                    break;
                default:
                    snprintf(reason, (size_t)reason_cap,
                             "ADB 握手失败（错误 %d）", r);
                    break;
                }
                reason[reason_cap - 1] = 0;
            }
            /* ⚠ 这里【刻意不关设备】。
             *   现场日志显示：每 2 秒一轮「开→失败→关」之后，
             *   ADB1: 会接连十几次返回 110(ERROR_OPEN_FAILED)，
             *   也就是这个驱动的关闭是脏的，关一次要几十秒才缓过来。
             *   句柄留着，下一轮直接复用；只有设备确认消失（拔线）
             *   或者连续失败很多次时才真的重开一次，避免句柄僵死。 */
            g_fail_streak++;
#ifdef ADBP_HOST_TEST
            if (g_fail_streak >= 4) {
                adbp_close_device();
                g_fail_streak = 0;
            }
#else
            if (adbio_ce_fatal() || g_fail_streak >= 4) {
                ADBP_LOG("   设备句柄重开（连续失败 %d 次 / 设备消失 %d）",
                         g_fail_streak, adbio_ce_fatal());
                adbp_close_device();
                g_fail_streak = 0;
            }
#endif
            InterlockedExchange(&starting, 0);
            return -4;
        }
        g_fail_streak = 0;
        /* ⚠ 这一行是分界线：现场上一次的日志就断在这之前。
         *   从这里往后每一步都补了日志 —— 万一又断，断在哪一步一目了然。 */
        ADBP_LOG("   [转发] ADB 握手成功，开始建本地监听");

        /* 这里【不要】启用读线程。
         *
         *   试过：握手后调 adbio_ce_reader_enable() 切到「读线程 + 环形缓冲」，
         *   结果更糟 —— 手机端观众直接变 0，连 HTTP 请求都到不了。
         *   原因写在 adbio_ce.c 里：读线程会一直占住 USB 管道，
         *   写就必须等某次读返回才能真正发出去，握手/请求全被拖住。
         *
         *   参考实现(XianyCarPlus)同样没有启用它，
         *   说明同步阻塞读在真机上本来就是可用的 ——
         *   之前收不到数据是宽限期死锁造成的，与读路径无关。 */
    }

    /* ③ 每个服务：建立本地监听 + 打开一条转发通道 */
    ADBP_LOG("   [转发] 要建 %d 条本地监听", n_services);
    for (i = 0; i < n_services; i++) {
        SOCKET s;
        struct sockaddr_in sa;
        int sl = 0;

        s = socket(AF_INET, SOCK_STREAM, 0);
        if (s == INVALID_SOCKET) {
            ADBP_LOG("   [转发] 第 %d 条建 socket 失败（错误 %d）",
                     i + 1, (int)WSAGetLastError());
            if (reason) snprintf(reason, (size_t)reason_cap, "建 socket 失败");
            goto fail;
        }
        ADBP_LOG("   [转发] 第 %d 条 socket 已建好", i + 1);
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port   = 0;                      /* 让系统挑端口，避免撞车 */
        sa.sin_addr.s_addr = htonl(0x7F000001UL);   /* 只听本机 */
        if (bind(s, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
            ADBP_LOG("   [转发] 第 %d 条 bind 失败（错误 %d）",
                     i + 1, (int)WSAGetLastError());
            if (reason) snprintf(reason, (size_t)reason_cap, "bind 失败");
            closesocket(s);
            goto fail;
        }
        if (listen(s, 2) != 0) {
            ADBP_LOG("   [转发] 第 %d 条 listen 失败（错误 %d）",
                     i + 1, (int)WSAGetLastError());
            if (reason) snprintf(reason, (size_t)reason_cap, "listen 失败");
            closesocket(s);
            goto fail;
        }
        ADBP_LOG("   [转发] 第 %d 条 listen 成功", i + 1);
        set_nonblock(s);

        /* 取回系统分配的实际端口 */
        {
            struct sockaddr_in got;
            int gl = sizeof(got);
            if (getsockname(s, (struct sockaddr *)&got, &gl) == 0)
                g_svc[i].lport = ntohs(got.sin_port);
        }

        g_svc[i].used = 1;
        g_svc[i].lsn  = s;
        sl = (int)strlen(services[i]);
        if (sl > 63) sl = 63;
        memcpy(g_svc[i].service, services[i], (size_t)sl);
        g_svc[i].service[sl] = 0;
        if (local_ports)
            local_ports[i] = g_svc[i].lport;
        g_nsvc = i + 1;
        ADBP_LOG("   [转发] %s → 本机 127.0.0.1:%u 已在监听",
                 g_svc[i].service, (unsigned)g_svc[i].lport);
    }
    ADBP_LOG("   [转发] 本地监听全部就绪，准备起转发线程");

    /* ④ 起线程 */
#ifdef ADBP_HOST_TEST
    g_thread = hostplat_spawn(adbp_thread, NULL);
#else
    g_thread = CreateThread(NULL, 0, adbp_thread, NULL, 0, &g_tid);
#endif
    ADBP_LOG("   [转发] CreateThread 返回 %lu", (unsigned long)g_thread);
    if (!g_thread) {
        ADBP_LOG("   [转发] 建线程失败（错误 %lu）", (unsigned long)GetLastError());
        if (reason) snprintf(reason, (size_t)reason_cap, "建线程失败");
        goto fail;
    }
    g_running = 1;
    set_status("已连接手机，%d 条端口转发就绪", g_nsvc);
    ADBP_LOG("   [转发] 全部就绪，返回成功");
    InterlockedExchange(&starting, 0);
    return 0;

fail:
    for (i = 0; i < ADBP_MAX_SVC; i++) {
        if (g_svc[i].lsn != INVALID_SOCKET) {
            closesocket(g_svc[i].lsn);
            g_svc[i].lsn = INVALID_SOCKET;
        }
        g_svc[i].used = 0;
    }
    adbp_close_device();
    g_nsvc = 0;
    InterlockedExchange(&starting, 0);
    return -5;
}

/* 车机入口：打开 ADB 设备，然后交给核心。 */
#ifndef ADBP_HOST_TEST
int adbp_start(const char * const *services, int n_services,
               unsigned short *local_ports, char *reason, int reason_cap)
{
    WCHAR devname[64];
    char  devreason[256];

    if (reason && reason_cap > 0) reason[0] = 0;

    if (adbio_ce_open(devname, 64, devreason, (int)sizeof(devreason)) != 0) {
        if (reason) {
            snprintf(reason, (size_t)reason_cap, "%s", devreason);
            reason[reason_cap - 1] = 0;
        }
        return -3;
    }
    g_own_device = 1;

    /* ⚠ 如果这次是【新开的】设备句柄，说明旧连接已经不存在了 ——
     *   必须让 ADB 层把「已连接」状态忘掉，重新走一遍完整握手。
     *   反过来，句柄是复用的（车机上的常态：那个句柄关不掉，一直留着），
     *   就绝不能重发 CNXN，只能回收通道。 */
    if (adbio_ce_was_fresh())
        adb_forget(&g_adb);

    return adbp_start_with_io(adbio_ce_io(), services, n_services,
                              local_ports, reason, reason_cap);
}
#endif

/* 把内部的 ADB 连接暴露给同进程的调用方（主机测试、诊断用）。
 * ⚠ 只在转发器已连上时有效；调用方必须自己确认时序。 */
ADB *adbp_shared_adb(void)
{
    return &g_adb;
}

/* ══ 带锁的 SYNC 推送 ══
 *
 * ⚠⚠ 为什么必须走这里，而不能直接调 adb_sync_push(&g_adb, ...)：
 *
 *   g_adb 是【跨线程共享】的 —— 转发线程每 10ms 就在调 adb_pump() 收包。
 *   如果调用方线程直接拿 &g_adb 去 adb_open / adb_send，两个线程会同时
 *   从一个字节流里读包，应答被别人抢走：
 *     表象就是「通道开成功了，但发第一个包就失败」。
 *   这个现象我在主机端到端测试里抓到了（SYNC 推送返回 -3）。
 *
 *   所以外部一切 ADB 操作都必须经 ADBP_LOCK 串起来，
 *   与 adbp_launch_phone_app / adb_run_shell 的做法一致。 */
/* 部署手机端守护进程 bdsc（推上去 + chmod + 执行）。
 * ★ 为什么单独暴露而不是塞进 launch_body：
 *   launch_body 在「端口被拒」时被调用，那时可能还有别的通道在传数据；
 *   而 sync 推送要占用一个通道、连发多个 WRTE，混在一起会把时序搞乱
 *   （主机测试里就是这么暴露出来的：tcp 回显测试被打断）。
 *   所以让调用方在【连接稳定后】自己选时机调。 */
/* ══ 手机端截屏能力自检 ══
 *
 * 为什么需要：bdsc（截屏程序）能不能在手机上跑起来，取决于三件事，
 * 而这三件事都能用 shell 一条命令问出来 —— 比先逆向协议划算得多：
 *
 *   D11 selinux 是否允许执行 /data/local/tmp/bdsc
 *   D12 它依赖的 libgui/libui/libskia/libbinder 能不能加载
 *   D13 ScreenshotClient 是否还需要 READ_FRAME_BUFFER 权限
 *
 * 本函数把这几条一次性问完，结果写进 out（多行，\n 分隔）。
 * 返回问到的条数。 */
/* ══ 通用 ADB 服务通道：接 Unix socket / 抽象 socket / tcp ══
 *
 * 为什么需要：手机端的截屏程序 bdsc 用的是【文件系统 socket】
 *     /data/local/tmp/sc.sock
 * 而 ADB 里访问这类 socket 的服务名不是 "tcp:"，是
 *     localfilesystem:/data/local/tmp/sc.sock
 *     localabstract:<名字>       （抽象命名空间）
 *     localreserved:<名字>
 * 我们之前只实现了 tcp:/shell:/sync:，所以就算 bdsc 跑起来了也接不上。
 *
 * 本函数把「打开任意 ADB 服务 + 双向收发」暴露给上层，
 * 这样截屏路径和 CarLife 协议路径可以共用同一套 ADB 基础设施。 */

/* 打开一个 ADB 服务通道。返回通道号（>=1）或负错误码。 */
int adbp_open_service(const char *service)
{
    if (!service || !service[0]) return -2;
    return open_with_retry(service);
}

/* 往通道写数据（内部逐包等应答）。返回 0 成功。 */
int adbp_chan_write(int chan, const unsigned char *data, int len)
{
    int r;
    if (chan < 1) return -2;
    ADBP_LOCK();
    r = adb_send(&g_adb, chan, data, len);
    ADBP_UNLOCK();
    return r;
}

/* 从通道读数据：返回 >0 读到的字节数，0 暂无数据，<0 出错/已关闭。
 * 内部会先 pump 一轮把对端数据收进通道缓冲。 */
int adbp_chan_read(int chan, unsigned char *buf, int cap, int timeout_ms)
{
    int n = 0, waited = 0;

    if (chan < 1 || !buf || cap <= 0) return -2;

    for (;;) {
        ADBP_LOCK();
        if (n == 0) {
            int r = adb_pump(&g_adb, (waited == 0) ? 50 : 0);
            if (r < 0) { ADBP_UNLOCK(); return -1; }
        }
        n = adb_recv(&g_adb, chan, buf, cap);
        {
            int closed = adb_chan_closed(&g_adb, chan);
            ADBP_UNLOCK();
            if (n != 0) return n;
            if (closed) return -1;
        }
        if (timeout_ms >= 0 && waited >= timeout_ms) return 0;
        Sleep(10);
        waited += 10;
    }
}

void adbp_close_service(int chan)
{
    if (chan < 1) return;
    ADBP_LOCK();
    adb_close_chan(&g_adb, chan);
    ADBP_UNLOCK();
}

int adbp_probe_screencap(char *out, int cap, int timeout_ms)
{
    static const char *cmds[] = {
        "getprop ro.build.version.sdk",          /* API 级别 */
        "getenforce",                            /* selinux 状态 */
        "ls -lZ /data/local/tmp",                /* 目录上下文 */
        "getprop ro.build.version.release"       /* Android 版本 */
    };
    int i, n = 0, used = 0;
    char buf[512];

    if (!out || cap <= 0) return 0;
    out[0] = 0;

    adbp_lock_init();
    for (i = 0; i < (int)(sizeof(cmds) / sizeof(cmds[0])); i++) {
        int r;
        ADBP_LOCK();
        buf[0] = 0;
        r = adb_run_shell(&g_adb, cmds[i], buf, (int)sizeof(buf) - 1, timeout_ms);
        ADBP_UNLOCK();
        if (r != 0) continue;
        {
            int k = 0;
            /* 前面写上命令本身，方便看 */
            while (cmds[i][k] && used < cap - 2) out[used++] = cmds[i][k++];
            if (used < cap - 2) { out[used++] = '='; }
            k = 0;
            while (buf[k] && used < cap - 2) {
                char ch = buf[k++];
                out[used++] = (ch == '\r' || ch == '\n') ? ' ' : ch;
            }
            if (used < cap - 2) out[used++] = '\n';
            out[used] = 0;
            n++;
        }
    }
    return n;
}

int adbp_deploy_bdsc(void)
{
    int r;
    adbp_lock_init();
    ADBP_LOCK();
    r = deploy_bdsc();
    ADBP_UNLOCK();
    return r;
}

int adbp_sync_push(const char *remote, const unsigned char *data, int len, int timeout_ms)
{
    int r;
    ADBP_LOCK();
    r = adb_sync_push(&g_adb, remote, data, len, 0666, timeout_ms);
    ADBP_UNLOCK();
    return r;
}

void adbp_stop(void)
{
    int i;

    g_stop = 1;
    if (g_thread) {
        WaitForSingleObject(g_thread, 2000);
        CloseHandle(g_thread);
        g_thread = 0;
    }
    for (i = 0; i < ADBP_MAX_CONN; i++)
        close_conn(i);
    for (i = 0; i < ADBP_MAX_SVC; i++) {
        if (g_svc[i].lsn != INVALID_SOCKET) {
            closesocket(g_svc[i].lsn);
            g_svc[i].lsn = INVALID_SOCKET;
        }
        g_svc[i].used = 0;
    }
    adbp_close_device();
    g_nsvc = 0;
    g_running = 0;
}

/* 崩溃定位用：返回关键函数的运行时地址，宿主减去模块基址即得文件内偏移 */
unsigned long adbp_anchor(int which)
{
    switch (which) {
    case 0: return (unsigned long)(DWORD_PTR)&adbp_thread;
    case 1: return (unsigned long)(DWORD_PTR)&open_with_retry;
    case 2: return (unsigned long)(DWORD_PTR)&conn_push_to_local;
    case 3: return (unsigned long)(DWORD_PTR)&conn_flush_local;
    case 4: return (unsigned long)(DWORD_PTR)&conn_push_to_phone;
    case 5: return (unsigned long)(DWORD_PTR)&close_conn_why;
    default: return 0;
    }
}

int adbp_running(void)
{
    return g_running;
}

const char *adbp_status(void)
{
    return g_status;
}

void adbp_stats(unsigned long *to_phone, unsigned long *from_phone)
{
    if (to_phone)   *to_phone   = g_tx_bytes;
    if (from_phone) *from_phone = g_rx_bytes;
}
