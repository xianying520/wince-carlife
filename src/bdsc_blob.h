/* bdsc_blob.h —— 手机端守护进程 bdsc 的二进制（由 tools/mk_bdsc.py 生成）
 *
 * 为什么需要：这台车上能用的实现（CECarLife.exe）流程是
 *     sync 推 /data/local/tmp/bdsc → chmod 777 → 执行
 * 手机端不跑这个守护进程，7240 可能永远不开监听 —— 那时只 am start
 * 拉起 CarLife App 是没用的。
 *
 * 版本选择：bdsc16..bdsc23 对应 Android API 级别，用 getprop
 * ro.build.version.sdk 查到的值挑最接近且不高于它的那个。
 */
#ifndef BDSC_BLOB_H
#define BDSC_BLOB_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct bdsc_entry {
    int                    api;    /* 适用的 Android API 级别 */
    const unsigned char   *data;
    int                    len;
} bdsc_entry;

extern const bdsc_entry g_bdsc_table[];
extern const int        g_bdsc_count;

#ifdef __cplusplus
}
#endif

#endif
