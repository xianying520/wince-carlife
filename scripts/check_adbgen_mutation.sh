#!/usr/bin/env bash
# 变异检查：把「按代过滤迟到包」那两行改回旧行为，回归测试必须变红。
# 只在本地做一次，用来证明 test_adbgen.c 真的测到了东西（否则它只是永远绿）。
set -u
cd "$(dirname "$0")/.." || exit 2
tmp="$(mktemp -d)"
sed 's/if ((unsigned int)c->remote_id == a0) {/if (1) { \/* 变异：不过滤 *\//' src/adb.c > "$tmp/adb_old.c"
grep -q '变异：不过滤' "$tmp/adb_old.c" || { echo "变异没生效（源码结构变了？）"; exit 2; }
gcc -O1 -g -w -DCL_HOST_TEST -DADBP_HOST_TEST -Isrc -Ihost \
    -o "$tmp/test_adbgen_old" host/test_adbgen.c "$tmp/adb_old.c" src/adb_crypto.c \
    src/bdsc_blob.c host/cllog_stub.c -lpthread || exit 2
echo "── 旧行为（不过滤迟到包）下运行，期望变红 ──"
if "$tmp/test_adbgen_old"; then
  echo "❌ 变异后仍然全绿 —— 说明这个回归测试没测到过滤逻辑"
  exit 1
fi
echo "✅ 变异后变红，证明回归测试确实覆盖了「按代过滤」"
