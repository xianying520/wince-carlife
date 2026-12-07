#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""用 GitHub 的 git-data API 把本地 HEAD 推到远端分支（git push 走不通时的备用通道）。

背景：这台机器上 api.github.com 可达，但 github.com 的 git-http 会超时，
`git push` 直接报 "Failed to connect to github.com:443"。
git-data API 在同一个 api.github.com 上，所以能用。

做法：
  1. 读远端分支的 commit → 它的 tree（递归展开成 路径→blob sha）
  2. 用 `git ls-tree -r HEAD` 拿本地每个文件的 blob sha
  3. 只上传「sha 不同/远端没有」的文件；远端有、本地删掉的置 null
  4. 组新树 → 建 commit（父提交 = 远端 sha）→ 把分支指针指过去

用法：
    GH_TOKEN=... python push_via_api.py --repo owner/name --branch fix/xxx
"""
import argparse
import base64
import json
import os
import subprocess
import sys
import urllib.request

API = "https://api.github.com"


def http(method, url, token, payload=None):
    data = json.dumps(payload).encode() if payload is not None else None
    req = urllib.request.Request(url, data=data, method=method)
    req.add_header("Authorization", "Bearer " + token)
    req.add_header("Accept", "application/vnd.github+json")
    req.add_header("User-Agent", "dsh")
    if data:
        req.add_header("Content-Type", "application/json")
    with urllib.request.urlopen(req, timeout=90) as r:
        body = r.read()
        return json.loads(body) if body else {}


def git(*args):
    # core.quotepath=false：否则中文路径被转义成 "\346\241\214..."，本地找不到文件
    return subprocess.check_output(
        ["git", "-c", "core.quotepath=false"] + list(args), text=True).strip()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--repo", required=True)
    ap.add_argument("--branch", required=True)
    a = ap.parse_args()

    token = os.environ.get("GH_TOKEN", "")
    if not token:
        sys.stderr.write("缺 GH_TOKEN\n")
        return 2

    ref = http("GET", "%s/repos/%s/git/ref/heads/%s" % (API, a.repo, a.branch), token)
    remote_sha = ref["object"]["sha"]
    local_sha = git("rev-parse", "HEAD")
    print("远端 %s\n本地 %s" % (remote_sha, local_sha))
    if remote_sha == local_sha:
        print("已经一致，不用推")
        return 0

    remote_commit = http("GET", "%s/repos/%s/git/commits/%s" % (API, a.repo, remote_sha), token)
    base_tree = remote_commit["tree"]["sha"]
    rt = http("GET", "%s/repos/%s/git/trees/%s?recursive=1" % (API, a.repo, base_tree), token)
    remote_map = {e["path"]: e["sha"] for e in rt.get("tree", []) if e["type"] == "blob"}
    print("远端树里 %d 个文件" % len(remote_map))

    local_map = {}
    for line in git("ls-tree", "-r", "HEAD").splitlines():
        meta, path = line.split("\t", 1)
        mode, typ, sha = meta.split()
        local_map[path] = (mode, sha)

    entries = []
    for path, (mode, sha) in sorted(local_map.items()):
        if remote_map.get(path) == sha:
            continue
        full = os.path.join(".", path)
        with open(full, "rb") as fh:
            content = base64.b64encode(fh.read()).decode()
        blob = http("POST", "%s/repos/%s/git/blobs" % (API, a.repo), token,
                    {"content": content, "encoding": "base64"})
        entries.append({"path": path, "mode": mode, "type": "blob", "sha": blob["sha"]})
        print("  += %s" % path)

    for path in sorted(remote_map):
        if path not in local_map:
            entries.append({"path": path, "mode": "100644", "type": "blob", "sha": None})
            print("  -- %s" % path)

    if not entries:
        print("内容已经一致（只差提交对象），不造空提交")
        return 0

    tree = http("POST", "%s/repos/%s/git/trees" % (API, a.repo), token,
                {"base_tree": base_tree, "tree": entries})
    msg = git("log", "-1", "--pretty=%B", local_sha)
    commit = http("POST", "%s/repos/%s/git/commits" % (API, a.repo), token,
                  {"message": msg, "tree": tree["sha"], "parents": [remote_sha]})
    print("新提交 %s" % commit["sha"])
    http("PATCH", "%s/repos/%s/git/refs/heads/%s" % (API, a.repo, a.branch), token,
         {"sha": commit["sha"], "force": False})
    print("✅ 分支 %s 已更新" % a.branch)
    return 0


if __name__ == "__main__":
    sys.exit(main())
