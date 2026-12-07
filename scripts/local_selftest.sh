#!/usr/bin/env bash
# local_selftest.sh —— 在本机（MSYS2/Cygwin 或 Linux）上跑一遍全部主机自检。
#
# 为什么要有这个文件：
#   原工程的这些检查只写在 .github/workflows/2-build-app.yml 里，本地要么去读
#   yaml 手工抄命令，要么把改动推到 GitHub 等 CI —— 一轮 5~10 分钟。
#   本脚本把 CI 里那 9 步原样搬下来，改一行就能在本地跑完，回归成本降到几十秒。
#
# 用法：
#   bash scripts/local_selftest.sh          # 跑全部
#   bash scripts/local_selftest.sh adb      # 只跑名字里带 adb 的
#
# 退出码：0 = 全绿；1 = 有失败（逐项列出）。
set -u

cd "$(dirname "$0")/.." || exit 2

FILTER="${1:-}"
FAILED=()
PASSED=()

run() {
  local name="$1"; shift
  if [ -n "$FILTER" ] && ! echo "$name" | grep -qi "$FILTER"; then
    return 0
  fi
  printf '\n\033[1m===== %s =====\033[0m\n' "$name"
  if "$@"; then
    PASSED+=("$name")
  else
    FAILED+=("$name")
  fi
}

run_rsa()        { python3 scripts/rsa_test.py; }
run_protocol()   { python3 scripts/protocol_test.py; }
run_adb()        { python3 scripts/adb_test.py; }
run_adbproxy()   { python3 scripts/adbproxy_test.py; }
run_integration(){ python3 scripts/integration_test.py; }
run_ce_dev()     { timeout 120 python3 scripts/ce_dev_test.py; }
run_display()    {
  local tmp; tmp="$(mktemp -d)"
  gcc -O1 -g -Wall -DDISP_HOST_TEST -Ihost -Isrc \
      -o "$tmp/test_display" host/test_display.c src/display.c && "$tmp/test_display"
}
run_nanojpeg()   {
  local tmp; tmp="$(mktemp -d)"
  python3 scripts/make_test_jpeg.py "$tmp/gray.jpg" &&
  gcc -O2 -Wall -o "$tmp/test_nj" src/third_party/test_nanojpeg.c &&
  "$tmp/test_nj" "$tmp/gray.jpg"
}
run_mjpeg()      {
  local tmp; tmp="$(mktemp -d)"
  gcc -O1 -g -Wall -Ihost -Isrc -o "$tmp/test_mjpeg" \
      host/test_mjpeg.c src/mjpeg.c -lpthread && "$tmp/test_mjpeg"
}
run_adbgen()     {
  local tmp; tmp="$(mktemp -d)"
  gcc -O1 -g -Wall -DCL_HOST_TEST -DADBP_HOST_TEST -Isrc -Ihost \
      -o "$tmp/test_adbgen" host/test_adbgen.c src/adb.c src/adb_crypto.c \
      src/bdsc_blob.c host/cllog_stub.c -lpthread && "$tmp/test_adbgen"
}
run_static()     { python3 scripts/check_order.py && python3 scripts/check_proto.py; }

run "rsa      （ADB 认证签名 + 独立验签）"        run_rsa
run "protocol （CarLife 协议逐字节）"             run_protocol
run "adb      （ADB 协议 + 假 adbd）"             run_adb
run "adbproxy （真实转发器 + 假手机）"            run_adbproxy
run "integration（全链路：假手机→转发器→客户端）" run_integration
run "ce_dev   （真实 adbio_ce + 假车机驱动）"     run_ce_dev
run "display  （像素格式/铺屏/触摸换算）"         run_display
run "nanojpeg （JPEG 解码断言像素）"              run_nanojpeg
run "mjpeg    （multipart 切帧）"                 run_mjpeg
run "adbgen   （通道代际：旧代迟到包 / 未知 CLSE）" run_adbgen
run "static   （函数声明顺序 + 协议规格核对）"    run_static

printf '\n\033[1m──────── 汇总 ────────\033[0m\n'
printf '通过 %d 项\n' "${#PASSED[@]}"
for p in "${PASSED[@]}"; do printf '  ✅ %s\n' "$p"; done
if [ "${#FAILED[@]}" -gt 0 ]; then
  printf '失败 %d 项\n' "${#FAILED[@]}"
  for f in "${FAILED[@]}"; do printf '  ❌ %s\n' "$f"; done
  exit 1
fi
printf '\n全部通过。\n'
