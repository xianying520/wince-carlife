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

static WCHAR     g_status[128] = L"正在准备 ...";
static SYSINFO   g_sys;
static int       g_connected = 0;
static int       g_have_frame = 0;

static int       g_fps = 0, g_fpsCount = 0;
static DWORD     g_fpsTick = 0;
static int       g_frames = 0;
static int       g_bpp = 16;
static int       g_sw = 800, g_sh = 480;

/* 步骤轨道 */
#define STEP_N 4
static int g_stepState[STEP_N];
static const WCHAR *g_stepName[STEP_N] = {
    L"USB 连接", L"ADB 授权", L"画面服务", L"接收画面"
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

/* ---------------------------------------------------------------- 绘制 */

/* CeGCC 的 coredll 导入表里没有 TextOutW/Arc，只有 DrawTextW/Ellipse/Rectangle。
 * 这两个函数是全项目验证过能链接的，所有绘制都走它们。 */
static void draw_text(HDC dc, int x, int y, const WCHAR *t, COLORREF col)
{
    RECT r;
    SetTextColor(dc, col);
    SetBkMode(dc, TRANSPARENT);
    r.left = x; r.top = y; r.right = x + 2000; r.bottom = y + 40;
    DrawTextW(dc, t, -1, &r, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
}

static void draw_text_c(HDC dc, int cx, int y, const WCHAR *t, COLORREF col)
{
    RECT r;
    SIZE sz;
    int x = cx;
    SetBkMode(dc, TRANSPARENT);
    if (GetTextExtentPoint32W(dc, t, (int)wcslen(t), &sz) && sz.cx > 0)
        x = cx - sz.cx / 2;
    SetTextColor(dc, col);
    r.left = x; r.top = y; r.right = x + 2000; r.bottom = y + 40;
    DrawTextW(dc, t, -1, &r, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
}


/* 状态环：cdll 没有 Arc，用 Ellipse 画环 + 底部进度条表示进度。
 * 视觉上仍是仪表盘：外圈是状态色，底部一条进度条指示步骤完成度。 */
static void draw_ring(HDC dc, int cx, int cy, int r, int pct, COLORREF col)
{
    HPEN pen, old;
    int d = r * 2;
    (void)d;

    /* 外环 */
    pen = CreatePen(PS_SOLID, 5, col);
    old = (HPEN)SelectObject(dc, pen);
    Ellipse(dc, cx - r, cy - r, cx + r, cy + r);
    SelectObject(dc, old);
    DeleteObject(pen);

    /* 内环（细、暗），形成双环观感 */
    pen = CreatePen(PS_SOLID, 2, C_LINE);
    old = (HPEN)SelectObject(dc, pen);
    Ellipse(dc, cx - r + 10, cy - r + 10, cx + r - 10, cy + r - 10);
    SelectObject(dc, old);
    DeleteObject(pen);

    /* 底部进度条：宽度按 pct 填充 */
    if (pct > 0) {
        RECT bar, fill;
        HBRUSH b, b2;
        int barW = r * 2;
        int barH = 8;
        int barX = cx - r;
        int barY = cy + r + 10;

        bar.left = barX; bar.top = barY;
        bar.right = barX + barW; bar.bottom = barY + barH;
        b = CreateSolidBrush(C_LINE);
        FillRect(dc, &bar, b);
        DeleteObject(b);

        fill = bar;
        fill.right = barX + (barW * pct) / 100;
        b2 = CreateSolidBrush(col);
        FillRect(dc, &fill, b2);
        DeleteObject(b2);
    }
}

/* 画状态点 */
static void draw_dot(HDC dc, int x, int y, int r, COLORREF col)
{
    HBRUSH br = CreateSolidBrush(col);
    HBRUSH old = (HBRUSH)SelectObject(dc, br);
    HPEN pen = CreatePen(PS_SOLID, 1, col);
    HPEN oldPen = (HPEN)SelectObject(dc, pen);
    Ellipse(dc, x - r, y - r, x + r, y + r);
    SelectObject(dc, oldPen);
    SelectObject(dc, old);
    DeleteObject(pen);
    DeleteObject(br);
}

/* 连接仪表盘 */
static void paint_connect(HDC dc, const RECT *rc)
{
    HBRUSH bg = CreateSolidBrush(C_BG);
    FillRect(dc, rc, bg);
    DeleteObject(bg);

    SetBkMode(dc, TRANSPARENT);
    {
        int w = rc->right - rc->left;
        int h = rc->bottom - rc->top;
        int cx = w / 2;
        int cy = h / 2 - 40;
        int r  = (h / 5 < 62) ? h / 5 : 62;
        int i;
        WCHAR buf[128];

        /* 大圆环：已完成的步骤比例 */
        {
            int done = 0;
            for (i = 0; i < STEP_N; i++) if (g_stepState[i] == 2) done++;
            draw_ring(dc, cx, cy, r, (done * 100) / STEP_N,
                      g_connected ? C_ACCENT2 : C_ACCENT);
        }

        /* 环内文字 */
        {
            const WCHAR *t = g_connected ? L"已连接" : L"连接中";
            draw_text_c(dc, cx, cy - 14, t, g_connected ? C_ACCENT2 : C_ACCENT);
        }

        /* 状态文字 */
        draw_text_c(dc, cx, cy + r + 26, g_status, C_TEXT);

        /* 车机信息 */
        if (g_sys.width > 0) {
            wsprintfW(buf, L"%d x %d   %d 位色", g_sys.width, g_sys.height, g_sys.bpp);
            draw_text(dc, 32, 20, buf, C_DIM);
        }

        /* 步骤列表 */
        {
            int y0 = cy + r + 66;
            for (i = 0; i < STEP_N; i++) {
                COLORREF c = (g_stepState[i] == 2) ? C_ACCENT2
                           : (g_stepState[i] == 1) ? C_ACCENT
                           : (g_stepState[i] == 3) ? C_ERR : C_LINE;
                draw_dot(dc, 48, y0 + i * 26, 5, c);
                draw_text(dc, 66, y0 + i * 26 - 10, g_stepName[i],
                          (g_stepState[i] == 0) ? C_DIM : C_TEXT);
            }
        }

        /* 右下角提示 */
        {
            const WCHAR *tip = L"用 USB 线连接车机与手机";
            SIZE sz;
            if (GetTextExtentPoint32W(dc, tip, (int)wcslen(tip), &sz))
                draw_text(dc, w - sz.cx - 24, h - 32, tip, C_DIM);
        }
    }
}

/* 画面视图：全屏显示 + 细状态条 */
static void paint_video(HDC dc, const RECT *rc)
{
    HBRUSH bg = CreateSolidBrush(RGB(0, 0, 0));
    FillRect(dc, rc, bg);
    DeleteObject(bg);

    disp_paint(&g_disp, dc, rc);

    /* 顶部细状态条 */
    {
        RECT bar = *rc;
        WCHAR buf[96];
        HBRUSH b = CreateSolidBrush(RGB(0, 0, 0));
        bar.bottom = bar.top + 22;
        FillRect(dc, &bar, b);
        DeleteObject(b);

        wsprintfW(buf, L"%d fps   %d 帧   %d x %d",
                  g_fps, g_frames, g_sys.width, g_sys.height);
        draw_text(dc, 8, 1, buf, C_ACCENT);

        {
            const WCHAR *rt = L"已连接车机";
            SIZE sz;
            if (GetTextExtentPoint32W(dc, rt, (int)wcslen(rt), &sz))
                draw_text(dc, rc->right - sz.cx - 8, 1, rt, C_DIM);
        }
    }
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
    (void)param;

    report_collect(&g_sys);
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_INFO, 0, 0);

    set_step(0, 2);   /* USB 假定已连（本程序由用户手动启动） */

    for (attempt = 0; attempt < 100000 && !g_quit; attempt++) {
        SYSINFO si;

        set_status(attempt == 0 ? L"正在启动画面服务 ..." : L"重新连接画面服务 ...");
        set_step(2, 1);

        /* 每轮都试着上报一次车机信息：手机端靠它点亮开始按钮 */
        report_collect(&si);
        if (report_send("127.0.0.1", 8848, &si) == 0) {
            set_step(1, 2);
            set_step(2, 2);
        }

        g_mjpeg = 0;
        if (mjpeg_open(&g_mjpeg, "127.0.0.1", 8848,
                       on_frame, on_state, 0) == 0) {
            g_connected = 1;
            if (g_hwnd) InvalidateRect(g_hwnd, 0, FALSE);

            while (!g_quit) {
                int rc = mjpeg_poll(g_mjpeg, 300);
                if (rc < 0) break;
            }

            g_connected = 0;
            mjpeg_close(g_mjpeg);
            g_mjpeg = 0;
            if (g_hwnd) InvalidateRect(g_hwnd, 0, FALSE);
        }

        Sleep(1200);
    }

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
            GetClientRect(h, &rc);
            handle_touch(rc.right, rc.bottom, LOWORD(lp), HIWORD(lp), "down");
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
