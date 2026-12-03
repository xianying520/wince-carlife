/* adbproxy.h — ADB 端口转发器
 *
 * 作用：把「手机上的某个端口」搬到「车机本机的 127.0.0.1:某个端口」上，
 * 这样 CarLife 协议层用普通 socket 连本地端口就行，底下是 USB 还是网络
 * 它完全不需要知道 —— 已验证过的 carlife.c 因此一行都不用改。
 *
 * 这正是 EasyConnected 的做法（它的字符串里有 AdbForwardServer、
 * ForwardEntiity::AcceptorThread、"re_connect 127.0.0.1 port: %d"）。
 */
#ifndef ADBPROXY_H
#define ADBPROXY_H

#include "adb.h"

/* 启动转发。services 形如 {"tcp:7240","tcp:8240","tcp:9340"}。
 * 本地监听端口由系统分配，写回 local_ports。
 * 成功返回 0；失败返回负数，reason 里给出可读原因（可直接显示给用户）。 */
int  adbp_start(const char * const *services, int n_services,
                unsigned short *local_ports,
                char *reason, int reason_cap);

/* 用外部提供的设备 I/O 启动转发（主机端到端测试用）。
 * adbp_start 内部会先打开 ADB 设备再调它。 */
int  adbp_start_with_io(ADB_IO io, const char * const *services, int n_services,
                        unsigned short *local_ports,
                        char *reason, int reason_cap);

/* 停止转发并释放设备 */
void adbp_stop(void);

/* 是否允许"通道被拒就去手机里拉起 App"的兜底（默认开）。
 * 有线模式必须关：那几步 adb shell 整段持着 ADB 锁、占着同一条 USB 管道，
 * 实测会把正在跑的 CarLife 会话饿死（5 秒无消息 → 判定掉线）。 */
void adbp_set_auto_launch(int on);

/* 暴露内部 ADB 连接（主机测试/诊断用；转发器已连上时才有效）*/
ADB *adbp_shared_adb(void);

/* 用 SYNC 服务把文件推到手机。**带 ADB 锁**，可以安全地在别的线程调。
 * 为什么需要：这台车上能用的实现（CECarLife.exe）靠它把 bdsc 推到
 * /data/local/tmp/ 再 chmod 777 执行；手机端不跑这个守护进程可能就不会
 * 监听 7240 —— 光用 am start 拉起 App 是不够的。
 * 返回 0 成功（负数见 adb_sync_push 的说明）。 */
int adbp_sync_push(const char *remote, const unsigned char *data, int len, int timeout_ms);

/* 注入手机端【截屏程序】bdsc 的二进制（随 exe 分发的那份）。
 *
 * ⚠ bdsc 不是 CarLife 组件 —— 它是 BD Screen Capture：
 *   用 android::ScreenshotClient 抓屏 + Skia 缩放 + 通过
 *   /data/local/tmp/sc.sock 送出来。跟 CarLife 协议、跟 7240 端口无关。
 *   （详见 docs/已验证-未验证清单.md 附录 C）
 *
 * 它属于另一条独立的「截屏投屏」路径，不接在 CarLife 协议的拉起流程里。 */
void adbp_set_bdsc(const unsigned char *data, int len);

/* 部署手机端截屏程序 bdsc（sync 推送 → chmod 777 → 执行）。
 * 调用时机由上层决定（建议在连接稳定后），不要塞进端口被拒的重试流程里 ——
 * 那段时间可能还有别的通道在传数据，混在一起会把时序搞乱。
 * 返回 0 = 已执行；-1 = 没注入二进制/推送失败。 */
int  adbp_deploy_bdsc(void);

/* 手机端截屏能力自检：一次问完 API 级别 / selinux 状态 / 目录上下文 /
 * Android 版本，结果多行写进 out。返回问到的条数。
 * 为什么先做这个而不是直接逆向 sc.sock 协议：bdsc 在 Android 10+ 很可能
 * 因为 selinux / 私有库 ABI / 截屏权限而根本跑不起来 —— 那三条不成立，
 * 协议解出来也没用。而这些用 shell 一条命令就能问清楚。 */
int  adbp_probe_screencap(char *out, int cap, int timeout_ms);

/* ── 通用 ADB 服务通道 ──
 * 手机端截屏程序 bdsc 用的是文件系统 socket /data/local/tmp/sc.sock，
 * 在 ADB 里对应服务名 "localfilesystem:/data/local/tmp/sc.sock"。
 * 我们原来只有 tcp:/shell:/sync:，接不上它，所以把通用通道暴露出来。
 * 可以传任意服务名：tcp:7240 / localabstract:xxx / localfilesystem:/path
 */
int  adbp_open_service(const char *service);
int  adbp_chan_write(int chan, const unsigned char *data, int len);
int  adbp_chan_read(int chan, unsigned char *buf, int cap, int timeout_ms);
void adbp_close_service(int chan);

/* 是否正在运行 */
int  adbp_running(void);
/* 崩溃定位用：返回关键函数的运行时地址（0..5），见 adbproxy.c 里的 switch */
unsigned long adbp_anchor(int which);

/* 可读的状态描述（给界面显示） */
const char *adbp_status(void);

/* 尝试在手机上把 CarLife / Jovi InCar 拉起来。
 * 转发被拒时调用（被拒通常意味着手机端没在跑）。
 * 成功返回 0；detail 里写一段可读的说明，现场排查时很有用。 */
int  adbp_launch_phone_app(char *detail, int cap);

/* 手机包名清单（诊断用，可能在手机上直接看出 CarLife 叫什么） */
const char *adbp_phone_packages(void);

/* 把 ADB 握手的每一步【同步显示到屏幕上】。
 *
 * 为什么必须有：握手过程原来只写日志，屏幕上一直停在「没认到手机」——
 * 于是现场会出现最难解释的一幕：日志里明明握手成功了，
 * 用户盯着屏幕却什么也没看到，只有把日志拷回来才知道「刚才连上过」。
 * 装了这个回调，站车边上就能看见握手走到哪一步、
 * 以及【现在该在手机上点「允许」】。
 * 回调在会话线程里被调用，实现里更新界面变量即可。 */
void adbp_set_trace_cb(void (*cb)(const char *what, unsigned int a, unsigned int b));

/* 借已经建好的 ADB 通道，在手机上执行一条 shell 命令，把输出取回来。
 *
 * 为什么需要它：ADB 一旦通了，手机对我们就不是一个黑盒了 ——
 * 可以【直接问手机】它现在处在哪种 USB 配置里（getprop sys.usb.config），
 * 而不是靠猜「传输文件 / 连接车辆」哪个才行。现场那种二选一的争论，
 * 用一条命令就能变成数据。
 *
 * 成功返回 0，输出写进 out（已去掉行尾 \r\n 并截断）；失败返回负数。 */
int  adbp_shell(const char *cmd, char *out, int cap, int timeout_ms);

/* 最近一次"拉起手机端"的结果说明（现场排查用） */
const char *adbp_last_note(void);

/* 统计：已转发字节数，用于判断"到底有没有数据在流动" */
void adbp_stats(unsigned long *to_phone, unsigned long *from_phone);

#endif
