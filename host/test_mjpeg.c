/* test_mjpeg.c — 用真实 socket 验证 mjpeg.c 的 multipart 切帧
 *
 * 造一个假 MJPEG 服务器，按真实格式发几帧（含跨 recv 边界的情况），
 * 检查客户端能不能一帧不多一帧不少地切出来。
 */
#include "clhost.h"
#include <pthread.h>
#include <unistd.h>

#include "../src/mjpeg.h"

#define PORT 18899

/* 两个最小的合法 JPEG（1x1），内容不同以便区分 */
static const unsigned char JPG1[] = {
    0xFF,0xD8,0xFF,0xE0,0x00,0x10,0x4A,0x46,0x49,0x46,0x00,0x01,
    0x01,0x00,0x00,0x01,0x00,0x01,0x00,0x00,
    0xFF,0xD9
};
static const unsigned char JPG2[] = {
    0xFF,0xD8,0xFF,0xE0,0x00,0x10,0x4A,0x46,0x49,0x46,0x00,0x01,
    0x01,0x01,0x00,0x01,0x00,0x01,0x00,0x00,0xAB,0xCD,
    0xFF,0xD9
};

static int srv_fd = -1;
static int frames_sent = 0;

static void *server_thread(void *arg)
{
    int c;
    struct sockaddr_in sa;
    char req[2048];
    (void)arg;

    srv_fd = socket(AF_INET, SOCK_STREAM, 0);
    {
        int on = 1;
        setsockopt(srv_fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    }
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(PORT);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(srv_fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        printf("  [服务器] bind 失败\n"); return NULL;
    }
    if (listen(srv_fd, 1) != 0) {
        printf("  [服务器] listen 失败\n"); return NULL;
    }
    printf("  [服务器] 已监听 %d\n", PORT);

    c = accept(srv_fd, NULL, NULL);
    if (c < 0) return NULL;
    recv(c, req, sizeof(req), 0);

    /* HTTP 头 */
    const char *hdr =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: multipart/x-mixed-replace; boundary=frame\r\n"
        "\r\n";
    send(c, hdr, strlen(hdr), 0);

    /* 发 3 帧，故意把 boundary 拆到两次 send，模拟真实网络分包 */
    {
        char b1[128];
        int n, i;
        for (i = 0; i < 3; i++) {
            const unsigned char *j = (i % 2 == 0) ? JPG1 : JPG2;
            int jl = (i % 2 == 0) ? (int)sizeof(JPG1) : (int)sizeof(JPG2);

            n = snprintf(b1, sizeof(b1),
                "--frame\r\nContent-Type: image/jpeg\r\nContent-Length: %d\r\n\r\n", jl);
            /* 拆成两段发，制造 recv 边界 */
            send(c, b1, n / 2, 0);
            usleep(20000);
            send(c, b1 + n / 2, n - n / 2, 0);
            usleep(20000);
            send(c, j, jl, 0);
            usleep(20000);
            send(c, "\r\n", 2, 0);
            usleep(20000);
            frames_sent++;
        }
    }
    sleep(1);
    close(c);
    close(srv_fd);
    return NULL;
}

static int got = 0;
static int got_len[8] = {0};
static unsigned char got_data[8][256];

static void on_frame(void *user, const unsigned char *jpg, int len)
{
    (void)user;
    if (got < 8) {
        got_len[got] = len;
        if (len < (int)sizeof(got_data[0])) memcpy(got_data[got], jpg, len);
        got++;
    }
}

static void on_state(void *user, const char *t)
{
    (void)user;
    printf("  [状态] %s\n", t);
}

int main(void)
{
    pthread_t th;
    MJPG *m = NULL;
    int rc, i, fail = 0;

    printf("=== mjpeg.c 端到端测试 ===\n");
    pthread_create(&th, NULL, server_thread, NULL);
    usleep(200000);

    rc = mjpeg_open(&m, "127.0.0.1", PORT, on_frame, on_state, NULL);
    if (rc != 0) {
        printf("open 失败: %d\n", rc);
        return 1;
    }

    for (i = 0; i < 60 && got < 3; i++) {
        int pr = mjpeg_poll(m, 200);
        if (i < 5 || pr != 0) {
            printf("  [轮%02d] poll=%d 收到字节=%d 帧=%d\n",
                   i, pr, mjpeg_bytes(m), mjpeg_frames(m));
        }
    }

    printf("收到帧数: %d / 应为 3\n", got);
    if (got != 3) { printf("  ❌ 帧数不符\n"); fail++; }

    if (got >= 1) {
        printf("  帧1 长度 %d （期望 %d）\n", got_len[0], (int)sizeof(JPG1));
        if (got_len[0] != (int)sizeof(JPG1)) { printf("  ❌ 帧1 长度不符\n"); fail++; }
    }
    if (got >= 2) {
        printf("  帧2 长度 %d （期望 %d）\n", got_len[1], (int)sizeof(JPG2));
        if (got_len[1] != (int)sizeof(JPG2)) { printf("  ❌ 帧2 长度不符\n"); fail++; }
    }
    if (got >= 2) {
        /* 校验内容没被弄错位 */
        if (memcmp(got_data[0], JPG1, sizeof(JPG1)) != 0) { printf("  ❌ 帧1 内容错位\n"); fail++; }
        if (memcmp(got_data[1], JPG2, sizeof(JPG2)) != 0) { printf("  ❌ 帧2 内容错位\n"); fail++; }
    }

    mjpeg_close(m);
    pthread_join(th, NULL);

    printf(fail == 0 ? "\n✅ mjpeg.c 测试全部通过\n" : "\n❌ %d 项失败\n", fail);
    return fail == 0 ? 0 : 1;
}
