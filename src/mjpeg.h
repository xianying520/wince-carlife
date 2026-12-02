/* mjpeg.h — HTTP MJPEG 拉流客户端
 *
 * 从手机的 127.0.0.1:8848/stream 拉 multipart/x-mixed-replace 流，
 * 逐帧切出 JPEG 交给调用方解码显示。
 *
 * 为什么走 HTTP 而不是 CarLife 协议：
 *   ADB forward 已经把 USB 变成 TCP 隧道，WinCE 只要当一个普通 HTTP 客户端
 *   就能拿到手机端已经在产出的 MJPEG，不需要在车机上重现 CarLife 协议栈。
 */
#ifndef MJPEG_H
#define MJPEG_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MJPG MJPG;

/* 收到一帧完整 JPEG 时的回调。data 只在回调期间有效。 */
typedef void (*MJPG_FRAME_CB)(void *user, const unsigned char *jpg, int len);

/* 状态文字回调（用于 UI 显示） */
typedef void (*MJPG_STATE_CB)(void *user, const char *text);

/* 建立到 host:port 的 MJPEG 连接。成功返回 0。 */
int  mjpeg_open(MJPG **out, const char *host, int port,
                MJPG_FRAME_CB onFrame, MJPG_STATE_CB onState, void *user);

/* 拉一帧（阻塞，带超时）。返回 1=收到帧, 0=超时, <0=断开 */
int  mjpeg_poll(MJPG *m, int timeoutMs);

/* 关闭并释放 */
void mjpeg_close(MJPG *m);

/* 统计 */
int  mjpeg_frames(const MJPG *m);
int  mjpeg_bytes(const MJPG *m);
int  mjpeg_reconnects(const MJPG *m);

#ifdef __cplusplus
}
#endif
#endif /* MJPEG_H */
