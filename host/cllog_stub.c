/* cllog_stub.c — 主机端测试用的空日志实现
 *
 * 真正的 cllog.c 用了 CreateFileW / OPEN_ALWAYS / FILE_END 这类只在
 * WinCE 上有的东西，主机上编不过。测试只关心 ADB 协议字节，
 * 日志丢掉不影响任何验证结果。
 */
#include <stdarg.h>
#include <stdio.h>

void cl_log(const char *fmt, ...)
{
    (void)fmt;
}

void cl_log_stage(int step, int total, const char *name)
{
    (void)step; (void)total; (void)name;
}

void cl_log_step(const char *what, int ok, const char *why)
{
    (void)what; (void)ok; (void)why;
}

void cl_log_hex(const char *tag, const unsigned char *d, int n)
{
    (void)tag; (void)d; (void)n;
}

void cl_log_dumpfile(const char *name, const unsigned char *d, int n)
{
    (void)name; (void)d; (void)n;
}

void cl_log_sync(void) { }

void cl_log_close(void) { }

int cl_log_open(void) { return 0; }

const char *cl_log_path(void) { return "(host stub)"; }
