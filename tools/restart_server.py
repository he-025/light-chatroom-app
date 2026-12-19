#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""重启服务器上的 server.py 并等待 /health 恢复。

server.py 修改后需要重启(index.html 在启动时读入内存); update/ 里的客户端清单不需要重启。
keepalive.sh 每 5 秒探测一次 /health，进程被杀后会自动拉起，本脚本只负责 kill + 等待。
"""
import os
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WS = os.path.dirname(ROOT)
KEY = os.environ.get("LIGHTCHAT_SSH_KEY", "~/.ssh/id_ed25519")
SSH_HOST = os.environ.get("LIGHTCHAT_SSH_HOST", "your-ssh-host.example.com")
SSH_PORT = os.environ.get("LIGHTCHAT_SSH_PORT", "22")
SSH_USER = os.environ.get("LIGHTCHAT_SSH_USER", "devbox")
SSH = shutil.which("ssh") or "ssh"


def main():
    script = r"""
import os, signal, time, urllib.request
base = os.path.expanduser("~/project")
pub = os.path.expanduser("~")
pidfile = os.path.join(base, "server.pid")
old = None
try:
    old = int(open(pidfile).read().strip())
except Exception:
    pass
if old:
    try:
        os.kill(old, signal.SIGTERM)
        print("killed", old)
    except ProcessLookupError:
        print("pid not running", old)
for i in range(40):
    time.sleep(1)
    try:
        r = urllib.request.urlopen("http://127.0.0.1:8000/health", timeout=2)
        if r.read().strip() == b"ok":
            print("health ok after", i + 1, "s; new pid", open(pidfile).read().strip())
            raise SystemExit(0)
    except SystemExit:
        raise
    except Exception:
        pass
raise SystemExit("server did not recover in 40s")
"""
    cmd = [SSH, "-i", KEY, "-p", SSH_PORT, "-o", "BatchMode=yes",
           "-o", "StrictHostKeyChecking=accept-new", f"{SSH_USER}@{SSH_HOST}", "python3", "-"]
    r = subprocess.run(cmd, cwd=WS, input=script.encode("utf-8"))
    sys.exit(r.returncode)


if __name__ == "__main__":
    main()
