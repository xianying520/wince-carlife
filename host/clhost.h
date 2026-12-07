/* clhost.h — 把 carlife.c 编到电脑上运行所需的兼容层
 *
 * 目的：让【真实的协议代码】在电脑上真正跑起来，对着一个"假手机"逐字节验证
 * 它发出的包。光读代码看不出字节序、对齐、时序这类错，跑一遍才看得见。
 *
 * 本文件只做类型与函数名的等价映射，【不改动任何协议逻辑】。
 */
#ifndef CLHOST_H
#define CLHOST_H

#include <arpa/inet.h>
#include <errno.h>

/* adbproxy.c / adbio_ce.c 在电脑上要用到下面这几个 Win32 基本类型，
 * 真机的 windows.h 里有，POSIX 没有。
 * 注意 LONG 必须是 32 位（Win32 定义），不能直接用 long ——
 * x86-64 上 long 是 64 位，会让结构体布局和真机不一致。 */
#ifndef CLHOST_WIN32_BASIC_TYPES
#define CLHOST_WIN32_BASIC_TYPES
#include <stdint.h>
typedef int32_t   LONG;
typedef uintptr_t DWORD_PTR;
typedef uintptr_t ULONG_PTR;
#endif
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>        /* gettimeofday —— adbproxy.c 的 adbp_now_ms 用。
                            * Linux 上由 sys/select.h 间接带进来，cygwin/mingw
                            * 不会，gcc 14+ 下缺它直接是 error 而不是警告。 */
#include <sys/types.h>
#include <unistd.h>
#include <wchar.h>

typedef int     SOCKET;
typedef wchar_t WCHAR;          /* 与 L"..." 字面量类型一致，不能用 unsigned short */

#define INVALID_SOCKET (-1)
#define SOCKET_ERROR   (-1)

#define closesocket(s)            close(s)
#define ioctlsocket(s, cmd, arg)  ioctl((s), (cmd), (arg))
#define WSAStartup(a, b)          (0)
#define WSACleanup()              (0)

/* errno → Winsock 语义。
 * 关键点：非阻塞 connect 在 Linux 上返回 EINPROGRESS，Windows 用的是
 * WSAEWOULDBLOCK。协议代码只判断"是不是 would-block"，所以必须把几个
 * 等价错误归一化，否则 connect 会被误判成失败。 */
#define CL_WSA_WOULDBLOCK 10035

static inline int clhost_wsa_error(void)
{
    int e = errno;
    if (e == EAGAIN || e == EWOULDBLOCK || e == EINPROGRESS || e == EALREADY)
        return CL_WSA_WOULDBLOCK;
    return e;
}

#define WSAGetLastError() clhost_wsa_error()
#define WSAEWOULDBLOCK    CL_WSA_WOULDBLOCK

#endif /* CLHOST_H */

/* InterlockedXxx：Win32 原子操作，POSIX 用 __sync 内建实现。
 * adbproxy.c 用它做停止标志和计数器的交叉线程同步。 */
#ifndef CLHOST_INTERLOCKED
#define CLHOST_INTERLOCKED
static inline LONG InterlockedExchange(volatile LONG *p, LONG v)
{ return __sync_lock_test_and_set(p, v); }
static inline LONG InterlockedCompareExchange(volatile LONG *p, LONG v, LONG c)
{ return __sync_val_compare_and_swap(p, c, v); }
static inline LONG InterlockedIncrement(volatile LONG *p)
{ return __sync_add_and_fetch(p, 1); }
static inline LONG InterlockedDecrement(volatile LONG *p)
{ return __sync_sub_and_fetch(p, 1); }
#endif

/* GetTickCount：Win32 的毫秒计时。POSIX 用 monotonic clock 等价实现，
 * 通道冷却、帧间隔这些都依赖它。 */
#ifndef CLHOST_GETTICK
#define CLHOST_GETTICK
#include <time.h>
static inline unsigned long GetTickCount(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
}
#endif
