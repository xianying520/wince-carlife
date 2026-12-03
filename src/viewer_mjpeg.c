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
#include "adbproxy.h"
#include "cllog.h"
#include "adbio_ce.h"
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

/* ---------------------------------------------------------------- 触摸回传 */

/* 把触摸坐标 POST 给手机。手机端 /touch 接口接收归一化 0..1 坐标。
 * 用短连接：一次点击一两个包，开销可忽略，比维持长连接简单可靠。 */
static int touch_post(const char *action, double nx, double ny)
{
    SOCKET s;
    struct sockaddr_in sa;
    char body[128], header[256];
    int blen;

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
    sa.sin_port   = htons(8848);
    sa.sin_addr.s_addr = inet_addr("127.0.0.1");
    if (connect(s, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        closesocket(s);
        return -3;
    }

    snprintf(header, sizeof(header),
        "POST /touch HTTP/1.0\r\n"
        "Host: 127.0.0.1:8848\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: %d\r\n"
        "Connection: close\r\n\r\n", blen);
    send(s, header, (int)strlen(header), 0);
    send(s, body, blen, 0);
    closesocket(s);
    return 0;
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

    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_FRAME, 0, 0);
}

static void on_state(void *user, const char *text)
{
    WCHAR w[128];
    (void)user;
    if (!text) return;
    MultiByteToWideChar(CP_ACP, 0, text, -1, w, 127);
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

    /* ---- 第二步：拉 MJPEG ---- */
    attempt = 0;
    while (!g_quit && localPort > 0) {
        SYSINFO si;

        set_status(attempt == 0 ? L"Starting video service ..." : L"Reconnecting video service ...");
        set_step(2, 1);

        /* 报到：手机收到就知道车机连上了，把开始按钮点亮 */
        /* 报到只发一次就够 —— 每次重连都发等于给 USB 上行再加一份负担。
         * （手机端只需要知道「车机连上了」，重复上报没有意义） */
        if (!g_reported) {
            report_collect(&si);
            if (report_send("127.0.0.1", localPort, &si) == 0) {
                g_reported = 1;
                set_step(2, 2);
                cl_log("车机信息已上报");
            }
        } else {
            set_step(2, 2);
        }
        if (!g_reported) {
            /* 上报都要连 8848，失败基本等于「手机端没在跑」 */
            wcscpy(g_reason, L"No answer from phone - is the phone app open?");
            cl_log("车机信息上报失败（端口 %d）：手机端 8848 可能没在监听", localPort);
        }

        g_mjpeg = 0;
        {
        int rcOpen = mjpeg_open(&g_mjpeg, "127.0.0.1", localPort,
                                on_frame, on_state, 0);
        if (rcOpen == 0) {
            g_connected = 1;
            cl_log("MJPEG 已连接");
            if (g_hwnd) InvalidateRect(g_hwnd, 0, FALSE);

            while (!g_quit) {
                int rc = mjpeg_poll(g_mjpeg, 300);
                if (rc < 0) { cl_log("MJPEG 断开 rc=%d", rc); break; }
            }

            g_connected = 0;
            mjpeg_close(g_mjpeg);
            g_mjpeg = 0;
            if (g_hwnd) InvalidateRect(g_hwnd, 0, FALSE);
        } else {
            /* ⚠ 连接失败必须同时上屏。
             *   原来这里只写日志，屏幕上第三步一直亮着蓝色「进行中」，
             *   现场看到的就是「卡在第三步、没有画面」，完全无从判断原因。
             *   最常见的原因是【手机上的 App 没打开】——8848 没有监听，
             *   adb 转发就会立刻被拒绝。 */
            set_step(2, 3);
            /* mjpeg_open 的失败码对应人话 */
            if (rcOpen == -3) {
                wcscpy(g_reason, L"Phone app not running? Open CarModeLite on phone");
            } else if (rcOpen == -4) {
                wcscpy(g_reason, L"Connect timeout - phone not listening on 8848");
            } else {
                wsprintfW(g_reason, L"Video connect failed (code %d, port %d)",
                          rcOpen, localPort);
            }
            cl_log("MJPEG 连接失败 rc=%d（端口 %d）", rcOpen, localPort);
            if (g_hwnd) InvalidateRect(g_hwnd, 0, FALSE);
        }
        }

        /* ⚠ 重连间隔不能太短。
         *
         *   实机日志（carlife-log.txt）：
         *     每 1.2 秒重连一次 → 每次都发一遍 OPEN（24 字节）
         *     而手机正在大量下行推帧，USB 上行被挤满：
         *       「写设备 0/24 字节，耗时 1232 毫秒（没写完，驱动收不下）」
         *     → 开通道失败 → 连接被关 → 立刻再重连 → 写风暴
         *   一旦进入这个循环，就再也开不出通道了。
         *
         *   改成退避：3 秒起，每失败一次加 1 秒，最多 10 秒。
         *   短暂故障能自愈，长期故障也不会把 USB 上行走廊堵死。 */
        {
            int waitMs = 3000 + (attempt > 7 ? 7 : attempt) * 1000;
            if (waitMs > 10000) waitMs = 10000;
            Sleep(waitMs);
        }
        attempt++;
        if (attempt > 500) break;
    }

    cl_log("=== 线程结束 ===");
    cl_log_close();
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

    case WM_DESTROY:
        g_quit = 1;
        KillTimer(h, TIMER_POLL);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE hPrev, LPWSTR cmd, int show)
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
    disp_free(&g_disp);
    WSACleanup();
    return 0;
}
