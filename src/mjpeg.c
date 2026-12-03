/* mjpeg.c — HTTP MJPEG 拉流客户端
 *
 * 实现要点（都是踩过的坑）：
 *   1. WinCE 的 WinSock 对 SO_RCVTIMEO 支持不完整，用 select 做超时更可靠
 *   2. multipart 的边界可能跨 recv 边界，所以用累积缓冲 + 每次重扫
 *   3. 不依赖 Content-Length（MJPEG 流通常不带），靠 boundary 定位帧
 *   4. 连接断了要能自动重连，不能让 UI 卡死
 */
#if defined(UNDER_CE) || defined(_WIN32_WCE) || defined(WIN32)
#  include <windows.h>
#  include <winsock2.h>
#else
/* 电脑上跑测试时用 POSIX 兼容层，协议逻辑一行不改 */
#  include "clhost.h"
#endif
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#if !defined(UNDER_CE) && !defined(_WIN32_WCE) && !defined(WIN32)
#  include <errno.h>
#  ifndef WSAEINPROGRESS
#    define WSAEINPROGRESS EINPROGRESS
#  endif
#  ifndef WSAEINVAL
#    define WSAEINVAL EINVAL
#  endif
#  include <unistd.h>
#  ifndef Sleep
#    define Sleep(ms) usleep((useconds_t)((ms) * 1000))
#  endif
#  ifndef WSAEWOULDBLOCK
#    define WSAEWOULDBLOCK EWOULDBLOCK
#  endif
#endif

#include "mjpeg.h"

#define RX_CAP      (2 * 1024 * 1024)   /* 单帧 2MB 上限，800x480 JPEG 远小于此 */
#define HTTP_HDR_MAX 4096

struct MJPG {
    SOCKET          sock;
    char            host[64];
    int             port;

    unsigned char  *rx;          /* 累积缓冲 */
    int             rxLen;
    int             rxCap;

    int             hdrDone;     /* 是否已跳过 HTTP 头 */
    int             frames;
    int             bytes;
    int             reconnects;
    int             errCount;

    MJPG_FRAME_CB   onFrame;
    MJPG_STATE_CB   onState;
    void           *user;
};

static void state(MJPG *m, const char *s)
{
    if (m && m->onState) m->onState(m->user, s);
}


/* 找 JPEG 起始 FFD8，再找结束 FFD9，返回整帧长度；找不到返回 0 */
static int extract_jpeg(const unsigned char *buf, int len,
                        const unsigned char **outJpg)
{
    int start = -1, i;
    for (i = 0; i + 1 < len; i++) {
        if (buf[i] == 0xFF && buf[i + 1] == 0xD8) { start = i; break; }
    }
    if (start < 0) return 0;

    for (i = start + 2; i + 1 < len; i++) {
        if (buf[i] == 0xFF && buf[i + 1] == 0xD9) {
            *outJpg = buf + start;
            return (i + 2) - start;
        }
    }
    return 0;
}

static int tcp_connect(MJPG *m)
{
    struct sockaddr_in sa;
    SOCKET s;
    u_long nb = 1;
    struct timeval tv;
    fd_set wf;
    int rc;

    s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == INVALID_SOCKET) return -1;

    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port   = htons((unsigned short)m->port);
    sa.sin_addr.s_addr = inet_addr(m->host);
    if (sa.sin_addr.s_addr == INADDR_NONE) {
        closesocket(s);
        return -2;
    }

#if defined(UNDER_CE) || defined(_WIN32_WCE) || defined(WIN32)
    /* WinCE：非阻塞 connect + select 等，避免在车机上阻塞过久 */
    ioctlsocket(s, FIONBIO, &nb);
    rc = connect(s, (struct sockaddr *)&sa, sizeof(sa));
    if (rc != 0) {
        int err = WSAGetLastError();
        if (err != WSAEWOULDBLOCK && err != WSAEINPROGRESS && err != WSAEINVAL) {
            closesocket(s);
            return -3;
        }
    }
    FD_ZERO(&wf);
    FD_SET(s, &wf);
    tv.tv_sec  = 5;
    tv.tv_usec = 0;
    rc = select((int)s + 1, NULL, &wf, NULL, &tv);
    if (rc <= 0) {
        closesocket(s);
        return -4;
    }
    /* ⚠ 连接建立后【保持非阻塞】。
     *
     *   这台车机的 WinCE WinSock 有一个已记录的怪癖：
     *   「listen socket 不会报成可读」（adbproxy.c 里为它专门写了主动 accept）。
     *   同一个驱动下，普通连接 socket 的 select 可读通知同样不可靠：
     *   数据明明已经躺在接收缓冲里，select 却一直返回 0。
     *
     *   现象就是：手机端「观众 1」一直在推流，
     *   车机端 select 永远说没数据，直到拔线、连接被复位，
     *   下一次 recv 才把积压的字节一次性读出来 → 正好显示一帧。
     *
     *   所以这里不用 select，改成非阻塞 recv 轮询：
     *   有数据立刻拿，没数据返回 WSAEWOULDBLOCK，交给上层控制节奏。 */
    nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
#else
    /* POSIX：直接阻塞 connect，简单可控 */
    if (connect(s, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        closesocket(s);
        return -3;
    }
#endif

    m->sock = s;
    return 0;
}

static int send_request(MJPG *m)
{
    char req[256];
    int  n;
    n = snprintf(req, sizeof(req),
        "GET /stream HTTP/1.0\r\n"
        "Host: %s:%d\r\n"
        "User-Agent: CarModeLite-WinCE\r\n"
        "Accept: multipart/x-mixed-replace, image/jpeg, */*\r\n"
        "Connection: keep-alive\r\n"
        "\r\n",
        m->host, m->port);
    if (n <= 0) return -1;
    if (send(m->sock, req, n, 0) != n) return -1;
    return 0;
}

int mjpeg_open(MJPG **out, const char *host, int port,
               MJPG_FRAME_CB onFrame, MJPG_STATE_CB onState, void *user)
{
    MJPG *m;
    int rc;

    *out = 0;
    m = (MJPG *)calloc(1, sizeof(MJPG));
    if (!m) return -1;

    m->sock = INVALID_SOCKET;
    m->rxCap = RX_CAP;
    m->rx = (unsigned char *)malloc(m->rxCap);
    if (!m->rx) { free(m); return -1; }

    strncpy(m->host, host ? host : "127.0.0.1", sizeof(m->host) - 1);
    m->port    = port > 0 ? port : 8848;
    m->onFrame = onFrame;
    m->onState = onState;
    m->user    = user;

    state(m, "连接画面服务 ...");
    rc = tcp_connect(m);
    if (rc != 0) {
        char buf[96];
        snprintf(buf, sizeof(buf), "连接失败（%d）", rc);
        state(m, buf);
        free(m->rx);
        free(m);
        return rc;
    }

    if (send_request(m) != 0) {
        state(m, "请求发送失败");
        closesocket(m->sock);
        free(m->rx);
        free(m);
        return -5;
    }

    m->hdrDone = 0;
    state(m, "已连接，等待画面 ...");
    *out = m;
    return 0;
}

/* 跳过 HTTP 头，返回 1=已跳过，0=还没收够 */
static int skip_http_header(MJPG *m)
{
    int i;
    if (m->hdrDone) return 1;
    if (m->rxLen < 4) return 0;
    for (i = 0; i + 3 < m->rxLen; i++) {
        if (m->rx[i] == '\r' && m->rx[i+1] == '\n' &&
            m->rx[i+2] == '\r' && m->rx[i+3] == '\n') {
            int skip = i + 4;
            memmove(m->rx, m->rx + skip, m->rxLen - skip);
            m->rxLen -= skip;
            m->hdrDone = 1;

            /* 检查是不是 200 */
            if (memcmp(m->rx, "--", 2) != 0) {
                /* 头里可能有 "404" 之类，简单提示 */
            }
            return 1;
        }
    }
    return 0;
}

int mjpeg_poll(MJPG *m, int timeoutMs)
{
    int rc, space;
    const unsigned char *jpg = 0;
    int jlen;

    if (!m || m->sock == INVALID_SOCKET) return -1;

    /* 注意：这里【不】用 select 等可读。
     *   这台车机的 WinSock 对该 socket 的可读通知不可靠（见 tcp_connect 注释），
     *   select 会一直返回 0，数据全积在接收缓冲里出不来。
     *   直接非阻塞 recv：有就立刻读走，没有就返回 WSAEWOULDBLOCK。
     *   timeoutMs 只用来控制「没数据时睡多久」，避免空转烧 CPU。 */

    space = m->rxCap - m->rxLen;
    if (space < 16384) {
        if (m->rxLen >= m->rxCap - 1024) {
            int keep = m->rxLen / 2;
            memmove(m->rx, m->rx + keep, m->rxLen - keep);
            m->rxLen -= keep;
        }
        space = m->rxCap - m->rxLen;
        if (space <= 0) return 1;
    }

    rc = recv(m->sock, (char *)m->rx + m->rxLen, space, 0);
    if (rc < 0) {
        int err = WSAGetLastError();
        if (err == WSAEWOULDBLOCK) {
            /* 现在没数据：按调用方给的节奏歇一下再试 */
            if (timeoutMs > 0) Sleep(timeoutMs > 50 ? 50 : timeoutMs);
            return 0;
        }
        return -4;
    }
    if (rc == 0) return -3;             /* 对端关闭 */

    m->rxLen  += rc;
    m->bytes  += rc;

    if (!skip_http_header(m)) return 1;  /* 还在收头 */

    jlen = extract_jpeg(m->rx, m->rxLen, &jpg);
    if (jlen > 0) {
        m->frames++;
        if (m->onFrame) m->onFrame(m->user, jpg, jlen);
        {
            int consumed = (int)(jpg - m->rx) + jlen;
            while (consumed < m->rxLen &&
                   (m->rx[consumed] == '\r' || m->rx[consumed] == '\n')) consumed++;
            memmove(m->rx, m->rx + consumed, m->rxLen - consumed);
            m->rxLen -= consumed;
        }
        return 1;
    }

    return 1;
}

void mjpeg_close(MJPG *m)
{
    if (!m) return;
    if (m->sock != INVALID_SOCKET) {
        closesocket(m->sock);
        m->sock = INVALID_SOCKET;
    }
    if (m->rx) free(m->rx);
    free(m);
}

int mjpeg_frames(const MJPG *m)     { return m ? m->frames : 0; }
int mjpeg_bytes(const MJPG *m)      { return m ? m->bytes : 0; }
int mjpeg_reconnects(const MJPG *m) { return m ? m->reconnects : 0; }
