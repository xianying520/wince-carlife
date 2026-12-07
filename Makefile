# WinCE 6.0 ARM 应用 —— 用 CeGCC (arm-mingw32ce) 交叉编译
#
# 四个独立程序，各自有自己的 WinMain，所以必须分别链接：
#   build/WinCE-CarLifeHU.exe     主程序骨架（只用 coredll）
#   build/WinCE-NetProbe.exe      网络/解码器/握手 全探测（额外链 ws2）
#   build/WinCE-CarLifeClient.exe 协议客户端：握手→视频初始化→收帧取证
#   build/XianyCar+.exe          ⭐ 最终程序：显示手机画面 + 触屏回传
#     （原名 WinCE-CarLifeView.exe —— 用户要求改成品牌名并去掉扩展名前的横杠）
CROSS  ?= arm-mingw32ce-
CC     := $(CROSS)gcc

BUILD  := build

CFLAGS  := -Os -Wall -DUNICODE -D_UNICODE -Isrc

# PE 子系统必须是 9(WINDOWS_CE_GUI)，否则车机不认。
#
# ⚠ 实测教训（两轮 CI 换来的，别再走回头路）：
#   · -mwindows              → CeGCC 不认："unrecognized command line option"
#   · -Wl,--subsystem,windowsce → ld 不认："invalid subsystem type windowsce"
#   · 不加任何旗标            → ✅ 链接成功（CeGCC 的 arm-mingw32ce 目标
#                              本来就默认产出 WinCE 程序，不需要额外旗标）
# CI 仍会先探测一次再覆盖这里，以防工具链换版本后行为改变。
LDFLAGS ?= -s

# 导入库名同样可能因工具链而异，CI 探测后覆盖。
# 注意 NETLIB 必须是 WinCE 的 ws2（对应 ws2.dll），
# 绝不是桌面的 ws2_32（对应 WS2_32.dll，车机上不存在）。
CORELIB ?= -lcoredll
NETLIB  ?= -lws2

# ⚠ 真机验证过的链接参数，独立于上面三个可覆盖变量。
#   workflow 的「探测子系统旗标」步骤依赖 runner 上的 arm-mingw32ce-gcc，
#   而那个工具链是静态链接的 x86-64 二进制，runner 的 glibc 一升级就可能跑不起来，
#   探测失败后 WINCE_* 是空串，会把 -lcoredll / -lws2 一起抹掉。
#   这两个程序只需要 coredll + ws2，不需要其它导入库，直接固定即可。
REAL_LDFLAGS := -s
REAL_CORELIB := -lcoredll
REAL_NETLIB  := -lws2

MAIN_EXE   := $(BUILD)/WinCE-CarLifeHU.exe
PROBE_EXE  := $(BUILD)/WinCE-NetProbe.exe
CLIENT_EXE := $(BUILD)/WinCE-CarLifeClient.exe
VIEWER_EXE := $(BUILD)/XianyCar+.exe
MJPEG_EXE  := $(BUILD)/CarModeLite.exe

.PHONY: all main probe client viewer mjpeg check clean

all: main probe client viewer mjpeg

main: $(MAIN_EXE)
	@echo "==> 主程序: $(MAIN_EXE)"
	@ls -l $(MAIN_EXE)

# ⚠ 网络探测必须链 -lws2 —— 那是 WinCE 的 ws2.dll（已真机实证存在）。
#   绝不能写 -lws2_32：那会导入桌面的 WS2_32.dll，车机上没有，程序直接起不来。
probe: $(PROBE_EXE)
	@echo "==> 探测工具: $(PROBE_EXE)"
	@ls -l $(PROBE_EXE)

$(BUILD)/main.o: src/main.c | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/netprobe.o: src/netprobe.c src/carlife.h src/hwdump.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/huclient.o: src/huclient.c src/carlife.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/hwdump.o: src/hwdump.c src/hwdump.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/carlife.o: src/carlife.c src/carlife.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

# ── ADB 直连栈 ──
# rsa 是 ADB 认证要用的签名（自足实现，不依赖任何加密库）。
# adbproxy 是转发器：把手机端口搬到本机 127.0.0.1，这样 carlife.c 完全不用改。
$(BUILD)/rsa.o: src/rsa.c src/rsa.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/adb_crypto.o: src/adb_crypto.c src/adb_crypto.h src/adb_key.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/bdsc_blob.o: src/bdsc_blob.c src/bdsc_blob.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/adb.o: src/adb.c src/adb.h src/rsa.h src/adbkey.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/adbio_ce.o: src/adbio_ce.c src/adbio_ce.h src/adb.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/adbproxy.o: src/adbproxy.c src/adbproxy.h src/adb.h src/adbio_ce.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

# ── 车机体检程序：结构照骨架来，逐项验主程序用到的能力 ──
CHECK_EXE := $(BUILD)/WinCE-CarLifeCheck.exe

.PHONY: check_exe
check_exe: $(CHECK_EXE)
	@echo "==> 体检程序: $(CHECK_EXE)"
	@ls -l $(CHECK_EXE)

$(BUILD)/check.o: src/check.c src/ui.h src/cllog.h src/ui_layout.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

# ⚠ 体检程序要链【真实的】ui.o 和 cllog.o ——
#   它测的不只是 API 零件，还要把主程序真正跑的那些代码一起测。
#   另外它要用 Winsock（第 17 项），所以也要链 ws2。
$(CHECK_EXE): $(BUILD)/check.o $(BUILD)/ui.o $(BUILD)/cllog.o
	$(CC) $(LDFLAGS) -o $@ $^ $(CORELIB) $(NETLIB)

$(MAIN_EXE): $(BUILD)/main.o
	$(CC) $(LDFLAGS) -o $@ $^ $(CORELIB)

$(PROBE_EXE): $(BUILD)/netprobe.o $(BUILD)/carlife.o $(BUILD)/hwdump.o
	$(CC) $(LDFLAGS) -o $@ $^ $(CORELIB) $(NETLIB)

# 主客户端：握手 + 视频初始化 + 收帧（也链 ws2）
client: $(CLIENT_EXE)
	@echo "==> 客户端: $(CLIENT_EXE)"
	@ls -l $(CLIENT_EXE)

$(CLIENT_EXE): $(BUILD)/huclient.o $(BUILD)/carlife.o
	$(CC) $(LDFLAGS) -o $@ $^ $(CORELIB) $(NETLIB)

# ⭐ 最终程序：收帧 → nanojpeg 解码 → 显示 → 触摸回传
viewer: $(VIEWER_EXE) $(MJPEG_EXE)
	@echo "==> 最终程序: $(VIEWER_EXE)"
	@ls -l $(VIEWER_EXE)

mjpeg: $(MJPEG_EXE)
	@echo "==> MJPEG 版: $(MJPEG_EXE)"
	@ls -l $(MJPEG_EXE)

# ── 桌面 Windows 版（先用电脑把解码/显示/触摸验通，再上车）──────────────
# 和车机版是同一份 viewer_mjpeg.c，只差一个 -DCARMODE_DESKTOP：
#   · 不链接 ADB 栈（ADB1: 流驱动是 WinCE 车机独有的，桌面上没有）
#   · 改为直连 127.0.0.1:8848 —— 由真 adb.exe 做转发：
#         adb forward tcp:8848 tcp:8848
#   · 加一个 Esc 退出键（车机上不需要，桌面上没有它就只能去任务管理器杀）
DESK_CC    ?= x86_64-w64-mingw32-gcc
DESKTOP_EXE := $(BUILD)/CarModeLiteDesktop.exe
DESK_SRC   := src/viewer_mjpeg.c src/mjpeg.c src/report.c src/display.c \
              src/cllog.c src/third_party/nanojpeg.c

.PHONY: desktop
desktop: $(DESKTOP_EXE)
	@echo "==> 桌面版: $(DESKTOP_EXE)"
	@ls -l $(DESKTOP_EXE)

$(DESKTOP_EXE): $(DESK_SRC) | $(BUILD)
	$(DESK_CC) -Os -Wall -DCARMODE_DESKTOP -DUNICODE -D_UNICODE \
	  -DWIN32_LEAN_AND_MEAN -Isrc -o $@ $(DESK_SRC) \
	  -mwindows -lws2_32 -lgdi32 -luser32

MJPEG_OBJS := $(BUILD)/viewer_mjpeg.o $(BUILD)/mjpeg.o $(BUILD)/report.o \
              $(BUILD)/display.o $(BUILD)/nanojpeg.o $(BUILD)/adbproxy.o \
              $(BUILD)/adb.o $(BUILD)/adbio_ce.o $(BUILD)/cllog.o \
              $(BUILD)/adb_crypto.o $(BUILD)/bdsc_blob.o

$(MJPEG_EXE): $(MJPEG_OBJS)
	$(CC) $(REAL_LDFLAGS) -o $@ $^ $(REAL_CORELIB) $(REAL_NETLIB)

$(BUILD)/mjpeg.o: src/mjpeg.c src/mjpeg.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/report.o: src/report.c src/report.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/viewer_mjpeg.o: src/viewer_mjpeg.c src/mjpeg.h src/report.h src/display.h src/third_party/nanojpeg.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/viewer.o: src/viewer.c src/carlife.h src/display.h src/adbproxy.h src/third_party/nanojpeg.h $(if $(H264_OBJS),src/h264dec.h) | $(BUILD)
	$(CC) $(CFLAGS) $(H264_FLAG) -c $< -o $@

$(BUILD)/display.o: src/display.c src/display.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

# 分阶段日志（cllog）：现场那一次运行的唯一凭证，必须进 viewer
$(BUILD)/cllog.o: src/cllog.c src/cllog.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

# 界面（ui）：配色与几何在 ui_layout.h 里，电脑上的设计稿脚本读同一份
$(BUILD)/ui.o: src/ui.c src/ui.h src/ui_layout.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

# nanojpeg 是第三方源码（MIT），不套用项目自身的 -DUNICODE 等旗标，
# 并且关掉它自身的警告噪音 —— 我们不改第三方代码。
$(BUILD)/nanojpeg.o: src/third_party/nanojpeg.c | $(BUILD)
	$(CC) -Os -w -c $< -o $@

# ── H.264 软解（可选）──────────────────────────────────────────────────────
# h264bsd 是第三方源码（Apache-2.0 + MIT，源自 AOSP），**不进仓库**：
# CI 按固定 commit 拉到 third_party/h264bsd，可复现，也不污染本仓库。
# 没有它的时候 viewer 照样能编（只支持 JPEG），
# 所以缺了它不会把本仓库的构建搞挂。
H264BSD  ?= third_party/h264bsd/src
H264_SRCS := $(wildcard $(H264BSD)/*.c)

ifeq ($(H264_SRCS),)
  H264_OBJS :=
  H264_FLAG :=
  $(info 提示: 没找到 $(H264BSD)，viewer 将【不含】H.264 解码，只支持 JPEG)
else
  H264_OBJS := $(BUILD)/h264dec.o $(patsubst $(H264BSD)/%.c,$(BUILD)/h264bsd_%.o,$(H264_SRCS))
  H264_FLAG := -DHAS_H264 -I$(H264BSD)
  $(info 提示: 找到 $(words $(H264_SRCS)) 个 h264bsd 源文件，viewer 将【含】H.264 解码)
endif

$(BUILD)/h264dec.o: src/h264dec.c src/h264dec.h | $(BUILD)
	$(CC) $(CFLAGS) $(H264_FLAG) -c $< -o $@

# 第三方源码不套用本项目旗标，也不看它的警告噪音
$(BUILD)/h264bsd_%.o: $(H264BSD)/%.c | $(BUILD)
	$(CC) -Os -w -I$(H264BSD) -c $< -o $@

VIEWER_OBJS := $(BUILD)/viewer.o $(BUILD)/carlife.o $(BUILD)/display.o \
               $(BUILD)/nanojpeg.o $(BUILD)/adbproxy.o $(BUILD)/adb.o \
               $(BUILD)/adbio_ce.o $(BUILD)/cllog.o \
               $(BUILD)/adb_crypto.o $(BUILD)/bdsc_blob.o \
               $(BUILD)/ui.o $(H264_OBJS)

$(VIEWER_EXE): $(VIEWER_OBJS)
	$(CC) $(LDFLAGS) -o $@ $^ $(CORELIB) $(NETLIB)

$(BUILD):
	mkdir -p $(BUILD)

# 自检：把编译器实际报的名字打出来（CI 里用来确认工具链真的可用）
check:
	@$(CC) --version | head -1
	@mkdir -p $(BUILD)
	@echo "--- 语法检查新增模块 ---"
	@$(CC) $(CFLAGS) -c src/mjpeg.c -o $(BUILD)/_mjpeg_probe.o
	@$(CC) $(CFLAGS) -c src/report.c -o $(BUILD)/_report_probe.o
	@$(CC) $(CFLAGS) -c src/viewer_mjpeg.c -o $(BUILD)/_viewer_probe.o
	@rm -f $(BUILD)/_mjpeg_probe.o $(BUILD)/_report_probe.o $(BUILD)/_viewer_probe.o
	@echo "--- 新增模块语法检查通过 ---"

clean:
	rm -rf $(BUILD)
