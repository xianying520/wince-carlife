/* report.c — 车机信息采集与上报 */
#include <windows.h>
#include <winsock2.h>
#include <string.h>
#include <stdio.h>

#include "report.h"

void report_collect(SYSINFO *si)
{
    HDC hdc;

    if (!si) return;
    memset(si, 0, sizeof(*si));

    si->width  = GetSystemMetrics(SM_CXSCREEN);
    si->height = GetSystemMetrics(SM_CYSCREEN);

    hdc = GetDC(NULL);
    if (hdc) {
        if (si->width <= 0)  si->width  = GetDeviceCaps(hdc, HORZRES);
        if (si->height <= 0) si->height = GetDeviceCaps(hdc, VERTRES);
        si->bpp = GetDeviceCaps(hdc, BITSPIXEL);
        ReleaseDC(NULL, hdc);
    }

    {
        OSVERSIONINFOW osv;
        memset(&osv, 0, sizeof(osv));
        osv.dwOSVersionInfoSize = sizeof(osv);
        if (GetVersionExW(&osv)) {
            si->osMajor = (int)osv.dwMajorVersion;
            si->osMinor = (int)osv.dwMinorVersion;
            si->osBuild = (int)osv.dwBuildNumber;
        }
    }

    /* 平台字符串：CE 上 SPI_GETOEMINFO 不一定有，用确定存在的 SYSTEM_INFO 兜底。
       OEM 名字对本项目只是显示用，取不到不影响功能。 */
    {
        SYSTEM_INFO sysinfo;
        memset(&sysinfo, 0, sizeof(sysinfo));
        GetSystemInfo(&sysinfo);
        strncpy(si->platform, "WinCE", sizeof(si->platform) - 1);

        /* 处理器架构：这份信息对排查「车机到底什么 U」最有用 */
        switch (sysinfo.wProcessorArchitecture) {
        case 5:  strncpy(si->cpu, "ARM", sizeof(si->cpu) - 1); break;
        case 0:  strncpy(si->cpu, "x86", sizeof(si->cpu) - 1); break;
        case 9:  strncpy(si->cpu, "MIPS", sizeof(si->cpu) - 1); break;
        case 10: strncpy(si->cpu, "SHx", sizeof(si->cpu) - 1); break;
        default: strncpy(si->cpu, "ARM", sizeof(si->cpu) - 1); break;
        }
        /* 带上处理器数量，信息更实用 */
        {
            char tmp[64];
            snprintf(tmp, sizeof(tmp), "%s x%d", si->cpu, (int)sysinfo.dwNumberOfProcessors);
            strncpy(si->cpu, tmp, sizeof(si->cpu) - 1);
            si->cpu[sizeof(si->cpu) - 1] = 0;
        }
    }

    {
        MEMORYSTATUS ms;
        memset(&ms, 0, sizeof(ms));
        ms.dwLength = sizeof(ms);
        GlobalMemoryStatus(&ms);
        si->memMB = (int)(ms.dwTotalPhys / (1024 * 1024));
    }
}

/* 极简 JSON 字符串转义 */
static void json_escape(const char *in, char *out, int cap)
{
    int o = 0, i = 0;
    if (!out || cap <= 1) return;
    while (in && in[i] && o < cap - 2) {
        char c = in[i++];
        if (c == '"' || c == '\\') {
            if (o < cap - 3) { out[o++] = '\\'; out[o++] = c; }
        } else if ((unsigned char)c < 0x20) {
            out[o++] = ' ';
        } else {
            out[o++] = c;
        }
    }
    out[o] = 0;
}

int report_send(const char *host, int port, const SYSINFO *si)
{
    SOCKET s;
    struct sockaddr_in sa;
    char body[512], header[256], esc[96];
    int  blen;

    if (!si) return -1;

    json_escape(si->platform, esc, sizeof(esc));
    blen = snprintf(body, sizeof(body),
        "{\"type\":\"wince\","
        "\"w\":%d,\"h\":%d,\"bpp\":%d,"
        "\"os\":\"WinCE %d.%d\",\"build\":%d,"
        "\"platform\":\"%s\",\"cpu\":\"%s\",\"memMB\":%d}",
        si->width, si->height, si->bpp,
        si->osMajor, si->osMinor, si->osBuild,
        esc, si->cpu, si->memMB);
    if (blen <= 0 || blen >= (int)sizeof(body)) return -2;

    s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == INVALID_SOCKET) return -3;

    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port   = htons((unsigned short)(port > 0 ? port : 8848));
    sa.sin_addr.s_addr = inet_addr(host ? host : "127.0.0.1");
    if (sa.sin_addr.s_addr == INADDR_NONE) { closesocket(s); return -4; }

    if (connect(s, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        closesocket(s);
        return -5;
    }

    snprintf(header, sizeof(header),
        "POST /hello HTTP/1.0\r\n"
        "Host: %s:%d\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: %d\r\n"
        "Connection: close\r\n\r\n",
        host ? host : "127.0.0.1", port, blen);

    if (send(s, header, (int)strlen(header), 0) < 0 ||
        send(s, body, blen, 0) < 0) {
        closesocket(s);
        return -6;
    }

    closesocket(s);
    return 0;
}
