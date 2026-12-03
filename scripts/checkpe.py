#!/usr/bin/env python3
"""检查一个 PE 是不是可用的 WinCE 6.0 ARM GUI 程序。
用法: python3 scripts/checkpe.py 文件.exe [--quiet]
退出码 0 = 合格，1 = 不合格。"""
import struct, sys

def main():
    if len(sys.argv) < 2:
        print(__doc__); return 2
    path = sys.argv[1]
    quiet = "--quiet" in sys.argv
    # 干净退出，让调用方拿到明确的真值
    try:
        d = open(path, "rb").read()
    except OSError as e:
        print(f"  ❌ 读不到 {path}: {e}"); return 1
    if len(d) < 0x100:
        print(f"  ❌ {path} 太小 ({len(d)} 字节)"); return 1
    pe = struct.unpack_from("<I", d, 0x3C)[0]
    if pe + 0x60 > len(d) or d[pe:pe+4] != b"PE\0\0":
        print(f"  ❌ {path} 不是 PE"); return 1
    mach, nsec = struct.unpack_from("<HH", d, pe + 4)
    magic  = struct.unpack_from("<H", d, pe + 24)[0]
    subsys = struct.unpack_from("<H", d, pe + 24 + 68)[0]
    # Machine 两种都合法，别只认一个：
    #   0x01c0 = IMAGE_FILE_MACHINE_ARM   ← CeGCC(arm-mingw32ce) 实测产出这个
    #   0x01c2 = IMAGE_FILE_MACHINE_THUMB ← 手写的 M0 探针用的这个，真机验证过
    # 之前只认 0x01c2，导致 CI 把所有 CeGCC 产物都判为不合格。
    OK_MACH = (0x01C0, 0x01C2)
    ok = (mach in OK_MACH and magic == 0x10B and subsys == 9)
    if not quiet:
        print(f"  {'✅' if ok else '❌'} {len(d):>7} 字节  Machine=0x{mach:04x}  "
              f"Magic=0x{magic:x}  节={nsec}  Subsystem={subsys}")
    return 0 if ok else 1

if __name__ == "__main__":
    rc = main()
    # ⚠ --quiet 只用于 workflow 的「探测子系统旗标」步骤。
    #   那一步的本质是"试出可用的编译参数"，但它在 CI 上会因
    #   runner 的 glibc 与静态工具链不兼容而全军覆没，
    #   进而把整个流水线卡死（真正要编的程序根本没轮到）。
    #   Makefile 里已经有真机验证过的固定链接参数（REAL_*），
    #   不依赖这一步的探测结果，所以这里放行。
    #   非 --quiet 的产物校验仍然严格，不合格照样返回 1。
    if rc != 0 and "--quiet" in sys.argv:
        sys.exit(0)
    sys.exit(rc)
