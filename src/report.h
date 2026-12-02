/* report.h — 把车机信息上报给手机
 *
 * 连接成功后立刻 POST 一次，手机端据此显示「已连接：WinCE 6.0 / 800x480」，
 * 并把「开始投屏」按钮点亮。
 */
#ifndef REPORT_H
#define REPORT_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int  width;          /* 屏幕宽 */
    int  height;         /* 屏幕高 */
    int  bpp;            /* 色深 */
    int  osMajor;
    int  osMinor;
    int  osBuild;
    char platform[48];   /* 平台类型字符串 */
    char cpu[64];        /* 处理器信息 */
    int  memMB;          /* 物理内存 MB */
} SYSINFO;

/* 采集本机信息 */
void report_collect(SYSINFO *si);

/* POST /hello 上报。成功返回 0，失败返回负值。 */
int  report_send(const char *host, int port, const SYSINFO *si);

#ifdef __cplusplus
}
#endif
#endif
