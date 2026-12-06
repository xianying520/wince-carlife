/* host/windows.h — 主机测试专用的 windows.h 入口
 *
 * src/adbio_ce.h 和 src/cllog.c 都 #include <windows.h>，
 * 而车机上的真实头文件在电脑上不存在。
 * 这里把已有的 ceemu.h（HANDLE/DWORD/WCHAR 等类型、假设备 API 都齐了）
 * 直接转出去，再补几个 ceemu.h 没覆盖的量，避免维护第二套兼容层。
 */
#ifndef HOST_WINDOWS_H
#define HOST_WINDOWS_H
#include "ceemu.h"

/* ceemu.h 没有的类型：真机上 windows.h 里都有 */
#ifndef HOST_LONG_DEFINED
#define HOST_LONG_DEFINED
typedef long LONG;
#endif

/* 文件 API 里用到、ceemu.h 未定义的常量 */
#ifndef OPEN_ALWAYS
#define OPEN_ALWAYS 4
#endif
#ifndef FILE_END
#define FILE_END 2
#endif
#ifndef GENERIC_WRITE
#define GENERIC_WRITE 0x40000000
#endif
#ifndef FILE_ATTRIBUTE_NORMAL
#define FILE_ATTRIBUTE_NORMAL 0x00000080
#endif
/* 写路径用到的 Win32 错误码（host 兼容层原来没有） */
#ifndef ERROR_WRITE_FAULT
#define ERROR_WRITE_FAULT  29
#endif
#ifndef ERROR_TIMEOUT
#define ERROR_TIMEOUT      1460
#endif
#ifndef ERROR_IO_PENDING
#define ERROR_IO_PENDING   997
#endif
#ifndef WAIT_OBJECT_0
#define WAIT_OBJECT_0      0
#endif
#ifndef WAIT_TIMEOUT
#define WAIT_TIMEOUT       258
#endif

#ifndef MAX_PATH
#define MAX_PATH 260
#endif
#ifndef INVALID_HANDLE_VALUE
#define INVALID_HANDLE_VALUE ((HANDLE)(long)-1)
#endif
#endif

/* cllog 用它打 pid，host 上给个常量即可（没有重复声明风险时才安全） */
#ifndef HOST_GETPID_DEFINED
#define HOST_GETPID_DEFINED
static inline DWORD GetCurrentProcessId(void) { return 1; }
#endif

/* adbproxy.c 用它把函数指针转成整数（诊断用），真机上是 ULONG_PTR */
#ifndef HOST_DWORD_PTR_DEFINED
#define HOST_DWORD_PTR_DEFINED
typedef unsigned long DWORD_PTR;
typedef unsigned long ULONG_PTR;
#endif
