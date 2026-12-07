/* viewer_mjpeg.c — WinCE 车机端主程序（MJPEG 版）
 *
 * 与 viewer.c 的区别：数据来源从「CarLife 协议请求 JPEG」换成
 * 「HTTP 拉手机的 MJPEG 流」。ADB 只用来做端口转发，不参与画面协议。
 *
 * 链路：
 *   USB 插入 → ADB 握手（手机弹窗允许）→ adb forward tcp:8848
 *   → POST /hello 上报车机信息（手机据此点亮「开始投屏」）
 *   → GET /stream 拉 MJPEG → nanojpeg 解码 → GDI 全屏显示
 *   → 触摸按比例换算后 POST /touch 回传
 *
 * 设计取舍：
 *   · 画面优先：连上并收到第一帧后，界面元素全部让位给画面
 *   · 未连上时显示仪表盘：大圆环表示连接状态，下方是步骤指示
 *   · 所有绘制只用 GDI 基础图元（车机对部分 API 支持不全）
 */
#include <windows.h>
#include <winsock2.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "mjpeg.h"
/* ⚠ 桌面版（CARMODE_DESKTOP）不链接 ADB 栈 —— ADB1: 这颗流驱动是 WinCE 车机
 * 独有的，桌面 Windows 上不存在。桌面测试改用真 adb.exe 做转发：
 *     adb forward tcp:8848 tcp:8848
 * 之后手机上的 8848 就是本机的 127.0.0.1:8848，程序直接连它。 */
#ifndef CARMODE_DESKTOP
#include "adbproxy.h"
#include "adbio_ce.h"
#endif
#include "cllog.h"
#include "report.h"
#include "display.h"
#include "third_party/nanojpeg.h"

/* ---------------------------------------------------------------- 常量 */

#define WM_APP_FRAME    (WM_APP + 1)   /* 工作线程通知有新帧 */
#define WM_APP_STATUS   (WM_APP + 2)   /* 状态文字变了 */
#define WM_APP_INFO     (WM_APP + 3)   /* 车机信息采集好了 */

#define TIMER_POLL      1

/* 配色：深色仪表盘 */
#define C_BG        RGB( 12,  16,  22)
#define C_PANEL     RGB( 22,  28,  38)
#define C_ACCENT    RGB(  0, 176, 255)
#define C_ACCENT2   RGB(  0, 230, 160)
#define C_WARN      RGB(255, 176,  32)
#define C_ERR       RGB(255,  72,  72)
#define C_TEXT      RGB(226, 236, 246)
#define C_DIM       RGB(120, 140, 160)
#define C_LINE      RGB( 44,  56,  72)

/* ---------------------------------------------------------------- 状态 */

static HWND      g_hwnd = 0;
static DISP      g_disp;
static MJPG     *g_mjpeg = 0;
static HANDLE    g_thread = 0;
static volatile int g_quit = 0;

static WCHAR     g_status[128] = L"Starting ...";
static SYSINFO   g_sys;
static int       g_connected = 0;
static int       g_have_frame = 0;
static int       g_reported = 0;      /* 车机信息是否已上报过（只报一次） */
static WCHAR     g_reason[192] = L"";
#define BTN_EXIT_W 76
#define BTN_EXIT_H 30
static int       g_hitExit = 0;      /* ADB 失败原因，直接显示在屏幕上 */

static int       g_fps = 0, g_fpsCount = 0;
static int       g_forwardPort = 0;   /* ADB 把手机 8848 搬到车机本地的哪个端口。
                                       * 0 = 还没建好（此时不冒充成功）。
                                       * ⚠ 以前 touch_post 里硬编码 8848 —— 那是
                                       *   手机上的端口号，车机上没有任何东西在
                                       *   监听它，于是每次点屏幕都静默失败：
                                       *   界面有反应、手机毫无动静，日志里
                                       *   连一行错误都没有。 */
static DWORD     g_fpsTick = 0;
static int       g_frames = 0;
static int       g_bpp = 16;
static int       g_sw = 800, g_sh = 480;

/* 步骤轨道 */
#define STEP_N 4
static int g_stepState[STEP_N];
static const WCHAR *g_stepName[STEP_N] = {
    L"USB device", L"ADB authorize", L"Video service", L"Receiving"
};

/* ---------------------------------------------------------------- 工具 */

static void set_status(const WCHAR *s)
{
    if (!s) return;
    wcsncpy(g_status, s, 127);
    g_status[127] = 0;
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_STATUS, 0, 0);
}

static void set_step(int i, int st)
{
    if (i < 0 || i >= STEP_N) return;
    g_stepState[i] = st;
    if (g_hwnd) InvalidateRect(g_hwnd, 0, FALSE);
}

/* ---------------------------------------------------------------- 绘制
 *
 * 只用 ui.c 里标注为「已在车机验证过」的 API：
 *   FillRect / GetStockObject / SelectObject / SetBkMode / SetTextColor / DrawTextW
 * 不用 CreatePen / Ellipse —— ui.c 注释明确写了这几个在车机上没验证过。
 * 实测反馈画面有锯齿色块，正是细线画笔在低色深屏上的典型表现。
 *
 * 文字一律 ASCII：车机的 SYSTEM_FONT 不一定含中文，会显示成方块。
 */

/* 字体：coredll 没有 CreateFontW，只有 CreateFontIndirectW（ui.c 里链接期实锤）。
 * 做大一点，车机屏小，默认 SYSTEM_FONT 印出来又小又糊。 */
static HFONT mkfont(int px, int weight)
{
    LOGFONTW lf;
    HFONT f;
    memset(&lf, 0, sizeof(lf));
    lf.lfHeight = -px;
    lf.lfWeight = weight;
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfOutPrecision = OUT_DEFAULT_PRECIS;
    lf.lfClipPrecision = CLIP_DEFAULT_PRECIS;
    lf.lfQuality = DEFAULT_QUALITY;
    lf.lfPitchAndFamily = DEFAULT_PITCH | FF_DONTCARE;
    f = CreateFontIndirectW(&lf);
    if (!f) f = (HFONT)GetStockObject(SYSTEM_FONT);
    return f;
}

static void fill_rect(HDC dc, int x, int y, int w, int h, COLORREF col)
{
    RECT r;
    HBRUSH b;
    if (w <= 0 || h <= 0) return;
    r.left = x; r.top = y; r.right = x + w; r.bottom = y + h;
    b = CreateSolidBrush(col);
    FillRect(dc, &r, b);
    DeleteObject(b);
}

static void draw_text_xy(HDC dc, int x, int y, const WCHAR *t, COLORREF col)
{
    RECT r;
    SetTextColor(dc, col);
    SetBkMode(dc, TRANSPARENT);
    r.left = x; r.top = y; r.right = x + 1200; r.bottom = y + 60;
    DrawTextW(dc, t, -1, &r, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
}

static void draw_text_center(HDC dc, int cx, int y, const WCHAR *t, COLORREF col)
{
    RECT r;
    SIZE sz;
    int x = cx;
    SetBkMode(dc, TRANSPARENT);
    if (GetTextExtentPoint32W(dc, t, (int)wcslen(t), &sz) && sz.cx > 0)
        x = cx - sz.cx / 2;
    SetTextColor(dc, col);
    r.left = x; r.top = y; r.right = x + 1200; r.bottom = y + 60;
    DrawTextW(dc, t, -1, &r, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
}

static void paint_connect(HDC dc, const RECT *rc)
{
    int w = rc->right - rc->left;
    int h = rc->bottom - rc->top;
    int i;
    WCHAR buf[128];

    HFONT fnt = mkfont(17, FW_NORMAL);
    HFONT old = (HFONT)SelectObject(dc, fnt);

    fill_rect(dc, 0, 0, w, h, C_BG);

    fill_rect(dc, 0, 0, w, 3, g_connected ? C_ACCENT2 : C_ACCENT);

    /* 退出按钮：触摸屏上要够大，30px 高、76px 宽 */
    fill_rect(dc, w - BTN_EXIT_W - 8, 8, BTN_EXIT_W, BTN_EXIT_H, C_PANEL);
    fill_rect(dc, w - BTN_EXIT_W - 8, 8, BTN_EXIT_W, 2, C_ERR);
    draw_text_xy(dc, w - BTN_EXIT_W + 6, 14, L"EXIT", C_TEXT);
    draw_text_xy(dc, 16, 12, L"CarMode Lite", C_TEXT);
    if (g_sys.width > 0) {
        wsprintfW(buf, L"%d x %d  %d bpp", g_sys.width, g_sys.height, g_sys.bpp);
        draw_text_xy(dc, 16, 40, buf, C_DIM);
    }

    {
        int y0 = 90;
        static const WCHAR *name[STEP_N] = {
            L"USB device", L"ADB authorize", L"Video service", L"Receiving"
        };
        for (i = 0; i < STEP_N; i++) {
            COLORREF c = (g_stepState[i] == 2) ? C_ACCENT2
                       : (g_stepState[i] == 1) ? C_ACCENT
                       : (g_stepState[i] == 3) ? C_ERR : C_LINE;
            fill_rect(dc, 20, y0 + i * 34, 10, 22, c);
            draw_text_xy(dc, 40, y0 + i * 34, name[i],
                         (g_stepState[i] == 0) ? C_DIM : C_TEXT);
        }
    }

    draw_text_xy(dc, 20, h - 96, g_status, C_TEXT);

    /* ADB 失败原因：这一步最常出问题，必须让用户看得到（能拍照） */
    if (g_reason[0])
        draw_text_xy(dc, 20, h - 122, g_reason, C_ERR);

    {
        int done = 0;
        int barY = h - 54;
        for (i = 0; i < STEP_N; i++) if (g_stepState[i] == 2) done++;
        fill_rect(dc, 20, barY, w - 40, 18, C_LINE);
        if (done > 0)
            fill_rect(dc, 20, barY, ((w - 40) * done) / STEP_N, 18,
                      g_connected ? C_ACCENT2 : C_ACCENT);
    }

    draw_text_xy(dc, 20, h - 28, L"Plug USB cable between head unit and phone", C_DIM);

    SelectObject(dc, old);
    DeleteObject(fnt);
}

static void paint_video(HDC dc, const RECT *rc)
{
    WCHAR buf[96];

    HFONT fnt = mkfont(14, FW_NORMAL);
    HFONT old = (HFONT)SelectObject(dc, fnt);

    fill_rect(dc, 0, 0, rc->right, rc->bottom, RGB(0, 0, 0));
    disp_paint(&g_disp, dc, rc);

    fill_rect(dc, 0, 0, rc->right, 22, RGB(0, 0, 0));
    wsprintfW(buf, L"%d fps  %d frames  %dx%d",
              g_fps, g_frames, g_disp.sw, g_disp.sh);
    draw_text_xy(dc, 8, 3, buf, C_ACCENT);

    /* 画面页也要能退出：右上角浅一点，不挡内容 */
    fill_rect(dc, rc->right - BTN_EXIT_W - 8, 2, BTN_EXIT_W, 18, RGB(28, 34, 44));
    draw_text_xy(dc, rc->right - BTN_EXIT_W + 8, 3, L"EXIT", C_DIM);

    SelectObject(dc, old);
    DeleteObject(fnt);
}

/* ---------------------------------------------------------------- 快照轮询
 *
 * 为什么放弃 MJPEG 长连接：
 *   这台车机的 ADB 驱动在「没有数据」时会阻塞约 30 秒才返回，
 *   而同步阻塞模式下 timeout 参数被忽略（见 adbio_ce.c）。
 *   长连接要求持续读，一旦某次读卡住整条转发循环就停摆：
 *   实机日志 [20.885] 进阻塞读 -> [112.334] 才返回（91 秒），
 *   期间 1.2MB 积压，待发缓冲撞上 1MB 上限后连接被我们自己关掉。
 *
 * 改成「一次一帧」：每次建一条短连接，只要一个 JPEG（约 30KB），读完立刻关。
 * 数据量小，读会很快返回，不会触发那个 30 秒阻塞。
 */

static int snap_connect(int port, SOCKET *outS)
{
    struct sockaddr_in sa;
    SOCKET s;
    u_long nb = 1;
    fd_set wf;
    struct timeval tv;
    int rc;

    s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == INVALID_SOCKET) return -1;

    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port   = htons((unsigned short)port);
    sa.sin_addr.s_addr = inet_addr("127.0.0.1");

    /* ⚠ 这里【不用】非阻塞 connect + select 等可写。
     *
     *   这台车机的 WinCE WinSock 对 socket 状态的通知不可靠
     *   （项目里已经记录过「listen socket 不报可读」，
     *     adbproxy.c 为它专门写了主动 accept 探测）。
     *   连接可写通知同样不可靠 —— 一旦 select 永远返回 0，
     *   connect 就永远「没完成」，第三步自然一直不变绿。
     *
     *   目标是本机回环 127.0.0.1：TCP 握手在协议栈内部瞬时完成，
     *   阻塞式 connect 会立刻返回，不需要任何等待机制。
     *   连上之后再把 socket 切成非阻塞，让 recv 能按需轮询。 */
    nb = 0;
    ioctlsocket(s, FIONBIO, &nb);
    rc = connect(s, (struct sockaddr *)&sa, sizeof(sa));
    if (rc != 0) {
        closesocket(s);
        return -2;
    }

    nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    *outS = s;
    (void)wf; (void)tv;
    return 0;
}

static int snap_fetch(int port, unsigned char *buf, int cap, int *jpgLen)
{
    SOCKET s;
    char req[160];
    int  n, hdrEnd = -1, need = -1, got = 0;
    DWORD t0;

    *jpgLen = 0;
    if (snap_connect(port, &s) != 0) return -1;

    n = snprintf(req, sizeof(req),
        "GET /snapshot HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    {
        /* 非阻塞 socket 上一次 send 可能只写进去一部分，要写完 */
        int sent = 0, guard = 0;
        while (sent < n && guard++ < 400) {
            int w = send(s, req + sent, n - sent, 0);
            if (w > 0) { sent += w; continue; }
            if (w < 0 && WSAGetLastError() == WSAEWOULDBLOCK) { Sleep(2); continue; }
            break;
        }
        if (sent != n) { closesocket(s); return -2; }
    }

    t0 = GetTickCount();
    for (;;) {
        if (GetTickCount() - t0 > 4000) { closesocket(s); return -3; }

        if (got < cap) {
            int r = recv(s, (char *)buf + got, cap - got, 0);
            if (r > 0) {
                got += r;
            } else if (r == 0) {
                break;
            } else {
                if (WSAGetLastError() != WSAEWOULDBLOCK) break;
                Sleep(5);
            }
        } else {
            break;
        }

        if (hdrEnd < 0 && got >= 4) {
            int i;
            for (i = 0; i + 3 < got; i++) {
                if (buf[i]=='\r' && buf[i+1]=='\n' && buf[i+2]=='\r' && buf[i+3]=='\n') {
                    hdrEnd = i + 4;
                    break;
                }
            }
            if (hdrEnd > 0) {
                int i;
                for (i = 0; i + 15 < hdrEnd; i++) {
                    if (memcmp(buf + i, "Content-Length:", 15) == 0) {
                        int v = 0, k = i + 15;
                        while (k < hdrEnd && (buf[k] < '0' || buf[k] > '9')) k++;
                        while (k < hdrEnd && buf[k] >= '0' && buf[k] <= '9') {
                            v = v * 10 + (buf[k] - '0'); k++;
                        }
                        need = v;
                        break;
                    }
                }
            }
        }

        if (hdrEnd > 0 && need > 0 && got - hdrEnd >= need) break;
    }
    closesocket(s);

    if (hdrEnd <= 0) {
        /* ★ 没收到 HTTP 头，但可能整张 JPEG 已经到了。
         *
         *   实机日志：
         *     [57.947] 下行 14880 字节 · recv 1 次 14880
         *     [59.978] 快照失败 rc=-4
         *   14880 正好是一张 JPEG 的大小 —— 说明图片数据完整到达，
         *   丢的只是前面 100 多字节的响应头（ADB 转发第一包丢了）。
         *
         *   与其为了一个头继续折腾转发层，不如直接认 JPEG：
         *   以 FFD8 开头、以 FFD9 结尾就是一张完整图，拿来就能解码。 */
        if (got >= 4 && buf[0] == 0xFF && buf[1] == 0xD8
                && buf[got - 2] == 0xFF && buf[got - 1] == 0xD9) {
            static int dbg2;
            if (dbg2 < 5) { dbg2++; cl_log("快照: 无 HTTP 头，但拿到完整 JPEG %d 字节", got); }
            *jpgLen = got;
            return 0;
        }
        static int dbg;
        if (dbg < 8) {
            dbg++;
            cl_log("快照: 连接成功但只收到 %d 字节，没有 HTTP 头", got);
        }
        return -4;
    }
    if (need <= 0)   return -5;
    if (got - hdrEnd < need) return -6;

    memmove(buf, buf + hdrEnd, (size_t)need);
    *jpgLen = need;
    return 0;
}

/* ---------------------------------------------------------------- 触摸回传 */

/* 把触摸坐标 POST 给手机。手机端 /touch 接口接收归一化 0..1 坐标。
 * 用短连接：一次点击一两个包，开销可忽略，比维持长连接简单可靠。 */
static int touch_post(const char *action, double nx, double ny)
{
    SOCKET s;
    struct sockaddr_in sa;
    char body[128], header[256];
    int blen, port;

    /* ★ 必须发到【ADB 转发出来的本地端口】，不是手机的 8848。
     *   8848 是手机上的端口号，车机本机上没有它 —— 以前硬编码它，
     *   触摸包全部连不上，而 connect 失败又被静默吞掉，
     *   现场表现是「画面能动、点屏幕没反应、日志里没有任何错误」。 */
    port = (g_forwardPort > 0) ? g_forwardPort : 8848;

    if (nx < 0) nx = 0;
    if (nx > 1) nx = 1;
    if (ny < 0) ny = 0;
    if (ny > 1) ny = 1;

    blen = snprintf(body, sizeof(body),
        "{\"type\":\"touch\",\"action\":\"%s\",\"x\":%.4f,\"y\":%.4f}",
        action, nx, ny);
    if (blen <= 0) return -1;

    s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == INVALID_SOCKET) return -2;

    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port   = htons((unsigned short)port);
    sa.sin_addr.s_addr = inet_addr("127.0.0.1");
    if (connect(s, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        static int nfail;
        if (nfail < 5) { nfail++; cl_log("触摸: 连不上转发端口 %d（失败 %d 次）", port, nfail); }
        closesocket(s);
        return -3;
    }

    snprintf(header, sizeof(header),
        "POST /touch HTTP/1.0\r\n"
        "Host: 127.0.0.1:%d\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: %d\r\n"
        "Connection: close\r\n\r\n", port, blen);
    send(s, header, (int)strlen(header), 0);
    send(s, body, blen, 0);
    closesocket(s);
    return 0;
}

/* ================================================================
 * 桌面版：自己把 ADB 这一段做掉
 *
 * 需求是「一个 exe，插上手机就能看画面，全程不需要网络」。
 * 车机上这一段是我们自己写的 ADB host（ADB1: 流驱动）；桌面上没有那颗驱动，
 * 于是改成【由本程序驱动 adb.exe 完成同样的事】：
 *
 *     adb devices                     → 确认手机在、且已授权
 *     adb forward tcp:8848 tcp:8848   → 把手机的 127.0.0.1:8848 搬到本机
 *     （之后就是普通的 HTTP 取帧，和车机版同一份代码）
 *
 * adb.exe 的查找顺序：exe 同目录 → exe\platform-tools → PATH。
 * 所以绿色包里把 adb.exe 和本程序放一起就行，用户只需要双击。
 * ================================================================ */
#ifdef CARMODE_DESKTOP

/* 找 adb.exe。找到返回 1 并写宽字符路径；找不到返回 0。 */
static int desktop_find_adb(WCHAR *out, int cap)
{
    static const WCHAR *rel[] = {
        L"adb.exe",
        L"platform-tools\\adb.exe",
        L"platform-tools\\platform-tools\\adb.exe"
    };
    WCHAR self[MAX_PATH];
    WCHAR dir[MAX_PATH];
    int i, k = -1, j;

    if (GetModuleFileNameW(NULL, self, MAX_PATH) > 0) {
        for (j = 0; self[j]; j++)
            if (self[j] == L'\\') k = j;
        if (k > 0) {
            for (j = 0; j < k && j < MAX_PATH - 1; j++) dir[j] = self[j];
            dir[j] = 0;
            for (i = 0; i < (int)(sizeof(rel) / sizeof(rel[0])); i++) {
                WCHAR p[MAX_PATH];
                wsprintfW(p, L"%s\\%s", dir, rel[i]);
                if (GetFileAttributesW(p) != 0xFFFFFFFFu) {
                    lstrcpynW(out, p, cap);
                    return 1;
                }
            }
        }
    }
    return 0;          /* 交给 PATH 里的 adb */
}

/* 跑一条 adb 命令，把它的输出抓回来。
 *
 * ⚠ 不用 cmd.exe /c 包一层：实测那样拿回来的永远是空文件
 *   （cmd 对「命令首字符是引号」有自己的去引号规则，加上 GUI 进程没有控制台，
 *    重定向能不能建出来全看运气，而且错了没有任何提示）。
 *   这里直接 CreateProcessW 起 adb.exe，标准输出直接给一个文件句柄，
 *   输出就一定能拿到。 */
static int desktop_run(const WCHAR *exe, const WCHAR *args, char *out, int cap)
{
    WCHAR tmp[MAX_PATH], file[MAX_PATH + 16], cmd[2048];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    SECURITY_ATTRIBUTES sa;
    HANDLE hf, hnul;
    DWORD got = 0;
    int tries;

    if (out && cap > 0) out[0] = 0;
    if (GetTempPathW(MAX_PATH, tmp) == 0) return -1;
    wcscpy(file, tmp);
    wcscat(file, L"carmode_adb.txt");

    sa.nLength = sizeof sa;
    sa.lpSecurityDescriptor = NULL;
    sa.bInheritHandle = TRUE;
    hf = CreateFileW(file, GENERIC_WRITE, FILE_SHARE_READ, &sa,
                     CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) return -1;
    hnul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                       &sa, OPEN_EXISTING, 0, NULL);

    ZeroMemory(&si, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = hf;
    si.hStdError  = hf;
    si.hStdInput  = (hnul != INVALID_HANDLE_VALUE) ? hnul : hf;

    wsprintfW(cmd, L"\"%s\" %s", exe, args);

    ZeroMemory(&pi, sizeof pi);
    if (!CreateProcessW(exe, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW,
                        NULL, NULL, &si, &pi)) {
        CloseHandle(hf);
        if (hnul != INVALID_HANDLE_VALUE) CloseHandle(hnul);
        return -1;
    }
    CloseHandle(hf);
    if (hnul != INVALID_HANDLE_VALUE) CloseHandle(hnul);

    WaitForSingleObject(pi.hProcess, 25000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    hf = CreateFileW(file, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                     OPEN_EXISTING, 0, NULL);
    if (hf == INVALID_HANDLE_VALUE) return 0;
    if (out && cap > 1) {
        if (!ReadFile(hf, out, (DWORD)cap - 1, &got, NULL)) got = 0;
        out[got] = 0;
    }
    CloseHandle(hf);
    for (tries = 0; tries < 3; tries++) {
        if (DeleteFileW(file)) break;
        Sleep(50);
    }
    return (int)got;
}

/* 本机这个端口上能把一整帧取回来吗？（用来判断"转发已经通了"） */
static int desktop_probe_frame(int port);

/* 建立「手机 8848 → 本机」的转发。成功返回 0，失败把原因写进 why。 */
static int desktop_adb_setup(int *port_out, char *why, int cap)
{
    WCHAR adb[MAX_PATH];
    WCHAR cmd[1400];
    char  out[4096];
    int   have = desktop_find_adb(adb, MAX_PATH);
    const WCHAR *A = have ? adb : L"adb";
    int   i;

    *port_out = 8848;
    if (why && cap > 0) why[0] = 0;

    /* ① 已经有人在转发（用户自己开过 adb forward，或者上一次没退干净）→ 直接用 */
    if (desktop_probe_frame(8848)) {
        cl_log("桌面版：本机 8848 已能取到帧，跳过 adb 设置");
        return 0;
    }

    /* ② 确认 adb 本身在不在 */
    {
        int n = desktop_run(A, L"version", out, (int)sizeof out);
        cl_log("adb version → 返回 %d", n);
        if (n <= 0) {
            if (why) snprintf(why, (size_t)cap,
                              "找不到 adb.exe（把它放到本程序同目录即可）");
            return -1;
        }
    }
    if (!strstr(out, "Android Debug Bridge")) {
        if (why) snprintf(why, (size_t)cap, "adb.exe 跑不起来：%s", out);
        return -1;
    }

    /* ③ 等手机：插上、开 USB 调试、点「允许」 */
    for (i = 0; i < 12 && !g_quit; i++) {
        desktop_run(A, L"devices", out, (int)sizeof out);
        if (strstr(out, "\tdevice")) break;
        if (strstr(out, "unauthorized")) {
            if (why) snprintf(why, (size_t)cap, "手机未授权：在手机上点「允许 USB 调试」");
        } else {
            if (why) snprintf(why, (size_t)cap, "没找到手机：USB 调试没开 / 线不是数据线");
        }
        Sleep(900);
    }
    if (i >= 12 || g_quit) return -1;

    /* ④ 建转发（先清掉可能存在的旧转发，失败也无所谓） */
    desktop_run(A, L"forward --remove tcp:8848", out, (int)sizeof out);
    desktop_run(A, L"forward tcp:8848 tcp:8848", out, (int)sizeof out);
    if (strstr(out, "error")) {
        if (why) snprintf(why, (size_t)cap, "adb forward 失败：%s", out);
        return -1;
    }

    /* ⑤ 验证真的能取到一帧 —— 手机端 App 没投屏时，这里就会失败 */
    for (i = 0; i < 5 && !g_quit; i++) {
        if (desktop_probe_frame(8848)) {
            cl_log("桌面版：ADB 转发就绪（127.0.0.1:8848 → 手机 8848）");
            return 0;
        }
        Sleep(400);
    }
    if (why) snprintf(why, (size_t)cap,
                      "转发已建立，等手机出画面（App 里点「连接并投屏」即可）");
    return 0;      /* 转发是好的，只是手机还没出画面 —— 让主循环自己重试 */
}

/* 退出时把转发收掉，免得下次插手机时端口被占 */
static void desktop_adb_cleanup(void)
{
    WCHAR adb[MAX_PATH];
    char  out[256];
    const WCHAR *A = desktop_find_adb(adb, MAX_PATH) ? adb : L"adb";
    desktop_run(A, L"forward --remove tcp:8848", out, (int)sizeof out);
}
#endif /* CARMODE_DESKTOP */

/* 本机这个端口上能把一整帧取回来吗？
 * 放在这里是因为桌面版的 adb 设置要用它；车机版不用。 */
static int desktop_probe_frame(int port)
{
    SOCKET s;
    struct sockaddr_in sa;
    char req[128], buf[256];
    int n, hdr = -1, got = 0, ok = 0;
    DWORD t0;

    s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == INVALID_SOCKET) return 0;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((unsigned short)port);
    sa.sin_addr.s_addr = inet_addr("127.0.0.1");
    if (connect(s, (struct sockaddr *)&sa, sizeof(sa)) != 0) { closesocket(s); return 0; }

    n = snprintf(req, sizeof(req),
                 "GET /snapshot HTTP/1.0\r\nHost: 127.0.0.1\r\n"
                 "Connection: close\r\n\r\n");
    if (send(s, req, n, 0) != n) { closesocket(s); return 0; }

    t0 = GetTickCount();
    while (GetTickCount() - t0 < 3000) {
        int r = recv(s, buf + got, (int)sizeof(buf) - 1 - got, 0);
        if (r <= 0) break;
        got += r;
        if (got >= (int)sizeof(buf) - 1) break;
        buf[got] = 0;
        if (hdr < 0) {
            char *p = strstr(buf, "\r\n\r\n");
            if (p) hdr = (int)(p - buf) + 4;
        }
        if (hdr > 0 && got - hdr > 500) { ok = 1; break; }
    }
    closesocket(s);
    return ok;
}


/* 屏幕坐标 → 画面归一化坐标。
 * 画面按 keep-aspect 居中，letterbox 黑边上的触摸要丢掉。 */
static void handle_touch(int hwndW, int hwndH, int sx, int sy, const char *action)
{
    int cw, ch, dw, dh, ox, oy;
    double nx, ny;

    if (!g_have_frame) return;
    cw = g_disp.sw;
    ch = g_disp.sh;
    if (cw <= 0 || ch <= 0) return;

    /* 按 keep-aspect(contain) 算实际显示区域 */
    {
        double sa = (double)cw / ch;
        double da = (hwndH > 0) ? (double)hwndW / hwndH : 1.0;
        if (sa > da) {
            dw = hwndW;
            dh = (int)(hwndW / sa);
        } else {
            dh = hwndH;
            dw = (int)(hwndH * sa);
        }
        ox = (hwndW - dw) / 2;
        oy = (hwndH - dh) / 2;
    }

    /* 落在黑边上就忽略 */
    if (sx < ox || sx >= ox + dw || sy < oy || sy >= oy + dh) return;
    if (dw <= 0 || dh <= 0) return;

    nx = (double)(sx - ox) / dw;
    ny = (double)(sy - oy) / dh;

    touch_post(action, nx, ny);
}

/* ---------------------------------------------------------------- 工作线程 */

static void on_frame(void *user, const unsigned char *jpg, int len)
{
    nj_result_t r;
    DWORD t0 = GetTickCount();
    (void)user;

    r = njDecode(jpg, len);
    if (r != NJ_OK) return;          /* 解码失败就丢这帧，别让 UI 花屏 */

    {
        int w = njGetWidth();
        int h = njGetHeight();

        if (w <= 0 || h <= 0) { njDone(); return; }

        /* 分辨率变了要重新分配缓冲（手机端改分辨率时会走到） */
        if (w != g_disp.sw || h != g_disp.sh) {
            if (disp_init(&g_disp, w, h) != 0) { njDone(); return; }
        }

        if (njIsColor())
            disp_set_rgb24(&g_disp, njGetImage(), w, h);
        else
            disp_set_gray8(&g_disp, njGetImage(), w, h);
    }

    njDone();                        /* 必须调，否则 nanojpeg 内部状态不复位 */

    g_frames++;
    g_fpsCount++;
    g_have_frame = 1;

    /* 打印解码耗时：这个回调跑在读取循环里，
     * 它一慢数据就取不出来（表现为 push 212992 / flush 65536）。 */
    {
        static DWORD sumMs; static int cnt;
        sumMs += GetTickCount() - t0; cnt++;
        if (cnt >= 5) {
            cl_log("解码 %d 帧，平均 %d ms/帧（%d 字节）", cnt, (int)(sumMs / cnt), len);
            sumMs = 0; cnt = 0;
        }
    }

    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_FRAME, 0, 0);
}

static void on_state(void *user, const char *text)
{
    WCHAR w[128];
    (void)user;
    if (!text) return;
    /* ⚠ 这里必须按 UTF-8 转，不能用 CP_ACP。
     *   源码里的中文字面量是 UTF-8 字节（Linux/CI 上编的），而 CP_ACP 是系统
     *   代码页（中文 Windows/车机 = 936）。按 936 去解 UTF-8 字节，
     *   出来就是一串方块 —— 桌面版上那条「已连接，等待画面 …」一直显示成
     *   ▓▓▓▓▓ 就是这个原因。真机上车机字体本来也没有中文字形，
     *   所以那边看到的也是方块，一直没人发现是转换写错了。 */
    MultiByteToWideChar(CP_UTF8, 0, text, -1, w, 127);
    w[127] = 0;
    set_status(w);
}

static DWORD WINAPI worker(LPVOID param)
{
    int  attempt = 0;
    int  localPort = 0;
    char reason[256];
    (void)param;

    /* ⚠ 日志必须在工作线程里打开：往 U 盘写会把 WriteFile 卡住，
     *   若跑在主线程，窗口一次都画不出来（viewer.c 里踩过）。 */
    if (cl_log_open() != 0)
        set_status(L"Log file unavailable, continue");
    else
        cl_log("   日志文件: %s", cl_log_path());

    report_collect(&g_sys);
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_INFO, 0, 0);

    cl_log("=== 启动 ===");
    cl_log("屏幕 %dx%d 色深 %d", g_sys.width, g_sys.height, g_sys.bpp);
    cl_log("系统 WinCE %d.%d build %d", g_sys.osMajor, g_sys.osMinor, g_sys.osBuild);
    cl_log("CPU %s  内存 %dMB", g_sys.cpu, g_sys.memMB);

    set_step(0, 1);

#ifdef CARMODE_DESKTOP
    /* ---- 桌面版：不走 ADB，直接连一个已经转发好的本地端口 ----
     *
     * 车机上我们用自己实现的 ADB host（ADB1: 流驱动）把手机 8848 搬到本机；
     * 桌面 Windows 没有那颗驱动，改由 **真 adb.exe** 做同样的事：
     *
     *     adb forward tcp:8848 tcp:8848
     *
     * 于是手机上的 8848 就等于本机的 127.0.0.1:8848 —— 程序下面这段代码
     * 一行都不用改，因为它本来就只是"连本机端口、取 /snapshot"。
     * 端口可以用环境变量 CARMODE_PORT 覆盖（默认 8848）。
     *
     * 这一步的意义：**先把解码/显示/触摸这条链在电脑上验通**，
     * 再去掉车里那颗驱动的不确定性。 */
    {
        int p = 8848;
        while (!g_quit) {
            set_status(L"Connecting phone (ADB) ...");
            set_step(1, 1);
            reason[0] = 0;
            cl_log("桌面版：设置 ADB（adb devices → adb forward tcp:8848）");
            if (desktop_adb_setup(&p, reason, (int)sizeof(reason)) == 0) {
                localPort = p;
                g_forwardPort = p;
                set_step(0, 2);
                set_step(1, 2);
                g_reason[0] = 0;
                cl_log("桌面版：可用，端口 = %d %s", p, reason);
                if (reason[0])
                    cl_log("桌面版：提示 —— %s", reason);
                break;
            }
            cl_log("桌面版：ADB 未就绪 —— %s", reason);
            {
                WCHAR w[160];
                MultiByteToWideChar(CP_UTF8, 0, reason, -1, w, 159);
                w[159] = 0;
                set_status(w);
                wcscpy(g_reason, L"ADB not ready - check USB debugging");
                set_step(1, 3);
            }
            if (g_hwnd) InvalidateRect(g_hwnd, 0, FALSE);
            Sleep(2000);
        }
    }
#else
    /* ---- 第一步：ADB 握手 + 端口转发 ----
     * 这一步才会让手机弹出「允许 USB 调试」。
     * r  port 8848 映射到车机本地的某个端口。 */
    while (!g_quit) {
        static const char *svc[1] = { "tcp:8848" };
        unsigned short ports[1];
        int rc;

        set_status(L"Opening USB channel ...");
        set_step(1, 1);
        reason[0] = 0;

        cl_log("请求 ADB 端口转发 tcp:8848 ...");
        rc = adbp_start(svc, 1, ports, reason, (int)sizeof(reason));

        if (rc == 0) {
            localPort = ports[0];
            g_forwardPort = localPort;   /* 触摸回传要用它，别再用手机的 8848 */
            set_step(0, 2);
            set_step(1, 2);
            g_reason[0] = 0;
            cl_log("ADB 已就绪，本地转发端口 = %d", localPort);
            break;
        }

        cl_log("ADB 未就绪（%d）：%s", rc, reason);
        {
            static int dumped = 0;
            if (!dumped) {
                char devs[2048];
                devs[0] = 0;
                cl_log("---- 车机可见的 USB 设备 ----");
                if (adbio_ce_list_devices(devs, (int)sizeof(devs)) > 0)
                    cl_log("%s", devs);
                else
                    cl_log("(一个都没有：线没插好 / 不是数据线 / 车机 USB 不是 host 模式)");
                cl_log("---- 设备列表结束 ----");
                dumped = 1;
            }
        }
        set_step(1, 3);
        {
            /* ⚠ 屏幕只放英文：adbproxy.c / adbio_ce.c 里的 reason 是中文，
             *   而车机的 SYSTEM_FONT 没有中文字形，直接显示就是一屏乱码。
             *   原文仍然完整写进日志（日志是文本文件，不受字体影响）。 */
            switch (rc) {
            case -3: wcscpy(g_reason, L"ADB device not found - check USB cable"); break;
            case -4: wcscpy(g_reason, L"ADB authorize failed - check phone prompt"); break;
            default: wsprintfW(g_reason, L"ADB not ready (code %d)", rc); break;
            }
            if (g_hwnd) InvalidateRect(g_hwnd, 0, FALSE);
        }
        Sleep(1500);
        attempt++;
        if (attempt > 600) { cl_log("等待超时"); break; }
    }
#endif /* CARMODE_DESKTOP */

    /* ---- 第二步：低频快照轮询 ----
     *
     * 为什么是快照、而且是低频：
     *
     *   这台车机的 ADB 驱动【不能同时读写同一个句柄】（adbio_ce.c 实测结论）。
     *   而 ADB 协议要求每收一个 WRTE 就回一个 OKAY ——
     *   长连接要「持续读 + 持续确认」，这两件事必然互相卡死：
     *     [53.295] 写设备 0/24 字节，耗时 1360 毫秒（驱动收不下）
     *
     *   快照模式每次只做一轮「写请求 → 读响应 → 回 OKAY」，
     *   读写是交替的、不是并发的，正好绕开这个限制。
     *
     *   之前快照失败是因为间隔只有几十毫秒，ADB 通道来不及回收：
     *     ADB: 忽略 CLSE（a1=1 a0=3）—— 与通道 remote_id=2 不符
     *   通道号错乱，数据串到别的通道上，只解得出第一帧。
     *
     *   现在把间隔拉到 1000ms（1fps）：通道有充足时间走完
     *   「开 → 传 → CLSE → 回收」整个周期。 */
    attempt = 0;
    {
        static unsigned char jbuf[256 * 1024];
        int frames = 0;
        DWORD tStat = GetTickCount();

        while (!g_quit && localPort > 0) {
            int jlen = 0;
            int rc;
            DWORD t0 = GetTickCount();

            set_status(L"Receiving frames ...");
            set_step(2, 1);

            if (!g_reported) {
                SYSINFO si;
                report_collect(&si);
                if (report_send("127.0.0.1", localPort, &si) == 0) {
                    g_reported = 1;
                    cl_log("车机信息已上报");
                }
            }

            rc = snap_fetch(localPort, jbuf, (int)sizeof(jbuf), &jlen);
            if (rc == 0 && jlen > 0) {
                set_step(2, 2);
                on_frame(0, jbuf, jlen);
                frames++;
                g_connected = 1;
                g_reason[0] = 0;
                if ((GetTickCount() - tStat) > 3000) {
                    tStat = GetTickCount();
                    cl_log("快照累计 %d 帧，最近 %d 字节", frames, jlen);
                }
                if (g_hwnd) InvalidateRect(g_hwnd, 0, FALSE);
            } else {
                set_step(2, 3);
                if (rc == -5) {
                    wcscpy(g_reason, L"Phone has no frame yet (CarLife not streaming?)");
                } else if (rc == -1 || rc == -2 || rc == -3) {
                    wcscpy(g_reason, L"Snapshot connect failed - is phone app open?");
                } else if (rc == -4) {
                    wcscpy(g_reason, L"No HTTP response - phone closed the connection");
                } else {
                    wsprintfW(g_reason, L"Snapshot failed (code %d)", rc);
                }
                {
                    static int flog;
                    if (flog < 6) { flog++; cl_log("快照失败 rc=%d（已收 %d 帧）", rc, frames); }
                }
                if (g_hwnd) InvalidateRect(g_hwnd, 0, FALSE);
            }

            /* 低频：1000ms 一轮。
             * 实机日志里 CLSE 的处理有延迟（出现过「忽略 CLSE，与通道对不上」），
             * 说明通道回收不是瞬时的。先用 1fps 保证每轮都干净，
             * 跑稳之后再考虑提到 2fps。 */
            {
                DWORD cost = GetTickCount() - t0;
                if (cost < 1000) Sleep(1000 - cost);
            }
            attempt++;
        }
    }

    cl_log("=== 工作线程结束 ===");
    cl_log_sync();
    /* 日志不在这里关：主线程退出时还要记「释放 ADB」那几行，
     * 提前关掉会把最后一段诊断信息丢掉。 */
    return 0;
}

/* ---------------------------------------------------------------- 窗口 */

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
    switch (m) {
    case WM_CREATE:
        SetTimer(h, TIMER_POLL, 1000, 0);
        return 0;

    case WM_TIMER:
        if (wp == TIMER_POLL) {
            int old = g_fps;
            g_fps = g_fpsCount;
            g_fpsCount = 0;
            if (g_have_frame && old != g_fps)
                InvalidateRect(h, 0, FALSE);
        }
        return 0;

    case WM_APP_FRAME:
        if (g_have_frame) {
            /* 首帧到了切到画面视图 */
            InvalidateRect(h, 0, FALSE);
        }
        return 0;

    case WM_APP_STATUS:
    case WM_APP_INFO:
        InvalidateRect(h, 0, FALSE);
        return 0;

    case WM_PAINT:
        {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(h, &ps);
            RECT rc;
            GetClientRect(h, &rc);

            /* 双缓冲，避免闪烁 */
            {
                HDC mem = CreateCompatibleDC(dc);
                HBITMAP bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
                HBITMAP old = (HBITMAP)SelectObject(mem, bmp);

                if (g_have_frame) paint_video(mem, &rc);
                else              paint_connect(mem, &rc);

                BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
                SelectObject(mem, old);
                DeleteObject(bmp);
                DeleteDC(mem);
            }
            EndPaint(h, &ps);
        }
        return 0;

    case WM_LBUTTONDOWN:
        {
            RECT rc;
            int mx = LOWORD(lp), my = HIWORD(lp);
            GetClientRect(h, &rc);

            /* 先判退出按钮，再往下传触摸。
             * 顺序不能反：否则点按钮会被当成画面触摸发给手机。 */
            if (mx >= rc.right - BTN_EXIT_W - 8 && mx <= rc.right - 8 &&
                my >= 2 && my <= (g_have_frame ? 24 : 44)) {
                g_quit = 1;
                DestroyWindow(h);
                return 0;
            }

            handle_touch(rc.right, rc.bottom, mx, my, "down");
        }
        return 0;

    case WM_LBUTTONUP:
        {
            RECT rc;
            GetClientRect(h, &rc);
            handle_touch(rc.right, rc.bottom, LOWORD(lp), HIWORD(lp), "up");
        }
        return 0;

    case WM_MOUSEMOVE:
        /* 只在按住时上报移动（车机触摸屏没有 hover 概念） */
        if (g_have_frame) {
            static int holding = 0;
            (void)holding;
        }
        return 0;

    case WM_CLOSE:
        g_quit = 1;
        DestroyWindow(h);
        return 0;

#ifdef CARMODE_DESKTOP
    /* 桌面测试专用：按 Esc 退出。
     * 车机上不需要（会退出投屏），而且那颗驱动上没有键盘。
     * 桌面版是去标题栏的全屏窗口，没有 Esc 就只能去任务管理器里杀。 */
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE) {
            g_quit = 1;
            DestroyWindow(h);
            return 0;
        }
        return 0;
#endif

    case WM_DESTROY:
        g_quit = 1;
        KillTimer(h, TIMER_POLL);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

#ifdef CARMODE_DESKTOP
int WINAPI WinMain(HINSTANCE hInst, HINSTANCE hPrev, LPSTR cmd, int show)
#else
int WINAPI WinMain(HINSTANCE hInst, HINSTANCE hPrev, LPWSTR cmd, int show)
#endif
{
    WNDCLASSW wc;
    MSG msg;
    WSADATA wsa;
    int sw, sh;
    (void)hPrev; (void)cmd; (void)show;

    WSAStartup(MAKEWORD(2, 2), &wsa);



    sw = GetSystemMetrics(SM_CXSCREEN);
    sh = GetSystemMetrics(SM_CYSCREEN);
    if (sw <= 0) sw = 800;
    if (sh <= 0) sh = 480;
    g_sw = sw; g_sh = sh;

    disp_init(&g_disp, sw, sh);

    memset(&wc, 0, sizeof(wc));
    wc.style         = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = wndproc;
    wc.hInstance     = hInst;
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = L"CarModeMJPEG";
    if (!RegisterClassW(&wc)) return 1;

    g_hwnd = CreateWindowW(L"CarModeMJPEG", L"CarMode Lite",
                           WS_POPUP | WS_VISIBLE,
                           0, 0, sw, sh, 0, 0, hInst, 0);
    if (!g_hwnd) return 1;

    ShowWindow(g_hwnd, SW_SHOW);
    UpdateWindow(g_hwnd);

    g_thread = CreateThread(0, 0, worker, 0, 0, 0);

    while (GetMessageW(&msg, 0, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g_quit = 1;
    if (g_thread) { WaitForSingleObject(g_thread, 3000); CloseHandle(g_thread); }
    if (g_mjpeg) mjpeg_close(g_mjpeg);

    /* ★★★ 必须在这里把 ADB 转发栈彻底收掉。
     *
     *   之前只调了 WSACleanup()，adbproxy 的转发线程和 USB 设备句柄
     *   全都留着：驱动的「关」是脏的（见 adbio_ce.c），句柄一直被占，
     *   下次再打开就返回 110(ERROR_OPEN_FAILED) ——
     *   现场表现就是「测一次就得重启车机才能再连」。
     *
     *   adbp_stop() 会停转发线程、关所有本地监听、释放 ADB 设备。 */
    {
        cl_log("=== 退出：释放 ADB 设备 ===");
#ifndef CARMODE_DESKTOP
        adbp_stop();
#else
        desktop_adb_cleanup();     /* 收掉 adb forward，别占着端口 */
#endif
        cl_log("=== 退出完成 ===");
        cl_log_sync();
        cl_log_close();
    }

    disp_free(&g_disp);
    WSACleanup();
    return 0;
}
