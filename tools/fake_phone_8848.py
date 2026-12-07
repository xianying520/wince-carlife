#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""fake_phone_8848.py —— 桌面版联调用的「假手机」。

它照 CarModeLite（手机端 App）的 8848 接口实现，用来在没有手机、没有 USB 的
情况下把「取帧 → 解码 → 上屏 → 触摸回传」这条链在电脑上验通：

    GET  /snapshot   → 一张 JPEG（真机上是 CarLife 的最新一帧）
    POST /hello      → 车机上报信息（真机上手机据此点亮「开始投屏」）
    POST /touch      → 触摸事件（真机上会注入到 CarLife）

用法：
    python fake_phone_8848.py [--port 8848] [--jpeg 图片路径] [--fps 2] [--seq]

--seq 会每帧在左上角画一个递增序号（依赖 Pillow，没有就跳过），
用来一眼看出「画面是不是在动」。
"""
import argparse
import http.server
import os
import socketserver
import struct
import sys
import threading
import time

STATE = {
    "snap": 0,
    "hello": 0,
    "touch": 0,
    "jpeg": b"",
    "fps": 2.0,
}


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *a):
        # 安静一点，只在 stderr 打一行摘要
        pass

    def _drain(self):
        n = int(self.headers.get("Content-Length") or 0)
        if n > 0:
            self.rfile.read(n)

    def do_POST(self):
        self._drain()
        if self.path.startswith("/hello"):
            STATE["hello"] += 1
            sys.stderr.write("[假手机] /hello 第 %d 次\n" % STATE["hello"])
        elif self.path.startswith("/touch"):
            STATE["touch"] += 1
            if STATE["touch"] <= 5 or STATE["touch"] % 20 == 0:
                sys.stderr.write("[假手机] /touch 第 %d 次\n" % STATE["touch"])
        body = b"OK"
        self.send_response(200)
        self.send_header("Content-Type", "text/plain")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.path.startswith("/snapshot"):
            j = STATE["jpeg"]
            STATE["snap"] += 1
            if STATE["snap"] <= 3 or STATE["snap"] % 20 == 0:
                sys.stderr.write("[假手机] /snapshot 第 %d 次（%d 字节）\n"
                                 % (STATE["snap"], len(j)))
            if not j:
                self.send_response(503)
                self.send_header("Content-Length", "0")
                self.send_header("Connection", "close")
                self.end_headers()
                return
            self.send_response(200)
            self.send_header("Content-Type", "image/jpeg")
            self.send_header("Content-Length", str(len(j)))
            self.send_header("Cache-Control", "no-store")
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(j)
            self.close_connection = True
            return
        if self.path.startswith("/state"):
            body = ('{"snap":%d,"hello":%d,"touch":%d}'
                    % (STATE["snap"], STATE["hello"], STATE["touch"])).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        self.send_response(404)
        self.send_header("Content-Length", "0")
        self.send_header("Connection", "close")
        self.end_headers()


class Server(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True


def load_jpeg(path):
    with open(path, "rb") as f:
        return f.read()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=8848)
    ap.add_argument("--jpeg", default="")
    ap.add_argument("--fps", type=float, default=2.0,
                    help="只影响 --seq 的动画节奏，/snapshot 永远是即取即回")
    ap.add_argument("--seq", action="store_true", help="每帧带递增序号（需 Pillow）")
    a = ap.parse_args()

    here = os.path.dirname(os.path.abspath(__file__))
    jpeg_path = a.jpeg
    if not jpeg_path:
        for cand in (
            os.path.join(here, "testdata", "frame_1280x720.jpg"),
            os.path.join(here, "testdata", "frame_800x480.jpg"),
            os.path.join(here, "..", "scripts", "test_gray.jpg"),
        ):
            if os.path.exists(cand):
                jpeg_path = cand
                break
    if not jpeg_path or not os.path.exists(jpeg_path):
        sys.stderr.write("找不到测试 JPEG，用 --jpeg 指定一张\n")
        return 2

    STATE["jpeg"] = load_jpeg(jpeg_path)
    sys.stderr.write("[假手机] 帧源 %s（%d 字节）\n" % (jpeg_path, len(STATE["jpeg"])))
    sys.stderr.write("[假手机] 监听 http://127.0.0.1:%d/\n" % a.port)

    srv = Server(("127.0.0.1", a.port), Handler)
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()

    try:
        while True:
            time.sleep(0.5)
    except KeyboardInterrupt:
        sys.stderr.write("\n[假手机] 收到 %d 次取帧 / %d 次 hello / %d 次触摸\n"
                         % (STATE["snap"], STATE["hello"], STATE["touch"]))
        srv.shutdown()
    return 0


if __name__ == "__main__":
    sys.exit(main())
