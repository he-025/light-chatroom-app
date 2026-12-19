#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""客户端发版: 改版本号 -> 编译 -> 生成 version.json -> 上传 Sealos devbox2 -> 线上校验。

用法:
  python tools/release.py 1.4.2 "修复 xxx"          # 正式发布到你的服务器
  python tools/release.py 1.4.2 "测试" --dry-run    # 只在临时目录编译并生成清单, 不碰线上和 working tree
  python tools/release.py 1.4.2 "测试" --no-upload  # 更新本地工程(源码/update)但不发布到线上
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import urllib.parse
from datetime import date

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))  # 轻量聊天室-工程
WS = os.path.dirname(ROOT)
# 部署目标全部走环境变量, 仓库内不写死服务器地址（LIGHTCHAT_KEY 支持绝对路径）
KEY = os.environ.get("LIGHTCHAT_KEY", "~/.ssh/id_ed25519")
SSH_HOST = os.environ.get("LIGHTCHAT_SSH_HOST", "your-ssh-host.example.com")
SSH_PORT = os.environ.get("LIGHTCHAT_SSH_PORT", "22")
SSH_USER = os.environ.get("LIGHTCHAT_SSH_USER", "devbox")
REMOTE_UPDATE = os.environ.get("LIGHTCHAT_REMOTE_UPDATE", "project/update")
PUBLIC_BASE = os.environ.get("LIGHTCHAT_PUBLIC_BASE", "https://your-server.example.com")
EXE_NAME = "轻量聊天室.exe"
MIN_VERSION = "1.0.0"

SSH = shutil.which("ssh") or "ssh"
SCP = shutil.which("scp") or "scp"
BASH = shutil.which("bash") or "bash"
CURL = shutil.which("curl") or "curl"


def ssh_args():
    return [SSH, "-i", KEY, "-p", SSH_PORT, "-o", "BatchMode=yes",
            "-o", "StrictHostKeyChecking=accept-new", f"{SSH_USER}@{SSH_HOST}"]


def run_ok(cmd, cwd=None, input_text=None):
    r = subprocess.run(cmd, cwd=cwd or WS, input=input_text.encode("utf-8") if input_text else None,
                       capture_output=True)
    out = (r.stdout or b"").decode("utf-8", "replace").strip()
    err = (r.stderr or b"").decode("utf-8", "replace").strip()
    if r.returncode != 0:
        raise RuntimeError(f"命令失败({r.returncode}): {' '.join(cmd[:3])}...\n{out}\n{err}")
    return out


def remote_py(script):
    return run_ok(ssh_args() + ["python3", "-"], input_text=script)


def semver_tuple(v):
    if not re.fullmatch(r"\d+\.\d+\.\d+", v):
        raise SystemExit(f"版本号必须形如 1.4.2，当前: {v!r}")
    return tuple(int(x) for x in v.split("."))


def read_version(source_dir):
    s = open(os.path.join(source_dir, "native_client.cpp"), encoding="utf-8").read()
    m = re.search(r'CLIENT_VERSION\s*=\s*"([^"]+)"', s)
    if not m:
        raise SystemExit("源码里找不到 CLIENT_VERSION")
    return m.group(1)


def patch_version(source_dir, new):
    cpp = os.path.join(source_dir, "native_client.cpp")
    s = open(cpp, encoding="utf-8").read()
    s, n1 = re.subn(r'(CLIENT_VERSION\s*=\s*")[^"]+(")', lambda m: m.group(1) + new + m.group(2), s, count=1)
    s, n2 = re.subn(r'(UA_CLIENT\s*=\s*"LightChatroomNative/)[^"]+(")', lambda m: m.group(1) + new + m.group(2), s, count=1)
    if n1 != 1 or n2 != 1:
        raise SystemExit(f"版本号替换失败: CLIENT_VERSION={n1}, UA_CLIENT={n2}")
    open(cpp, "w", encoding="utf-8", newline="\n").write(s)

    man = os.path.join(source_dir, "app.manifest")
    s = open(man, encoding="utf-8").read()
    s, n3 = re.subn(r'(name="LightChatroom\.Native"\s+version=")[^"]+(")',
                    lambda m: m.group(1) + new + ".0" + m.group(2), s, count=1)
    if n3 != 1:
        raise SystemExit("app.manifest 版本号替换失败")
    open(man, "w", encoding="utf-8", newline="\n").write(s)


def build(source_dir):
    r = subprocess.run([BASH, "build.sh"], cwd=source_dir, capture_output=True)
    out = (r.stdout or b"").decode("utf-8", "replace")
    err = (r.stderr or b"").decode("utf-8", "replace")
    if r.returncode != 0:
        raise SystemExit(f"编译失败:\n{out}\n{err}")
    exe = os.path.join(source_dir, "dist", EXE_NAME)
    if not os.path.isfile(exe):
        raise SystemExit("编译后找不到 " + exe)
    if re.search(r"error:", err, re.I):
        print(err[-2000:])
    return exe


def make_manifest(exe_path, version, notes):
    data = open(exe_path, "rb").read()
    return {
        "version": version,
        "released": date.today().isoformat(),
        "notes": notes,
        "file": EXE_NAME,
        "size": len(data),
        "sha256": hashlib.sha256(data).hexdigest(),
        "min_version": MIN_VERSION,
    }


def write_manifest(path, manifest):
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        json.dump(manifest, f, ensure_ascii=False, indent=2)
        f.write("\n")


def deploy(exe_path, manifest_path):
    """上传 exe 与清单到远端 update 目录，先备份再原子替换。"""
    # 1) 上传到 ASCII 临时名，避免 Windows/SSH 中文文件名转义问题
    for local, tmp in ((exe_path, ".incoming.exe"), (manifest_path, ".incoming.json")):
        local_posix = os.path.abspath(local).replace("\\", "/")
        run_ok([SCP, "-q", "-i", KEY, "-P", SSH_PORT, "-o", "BatchMode=yes",
                "-o", "StrictHostKeyChecking=accept-new", local_posix,
                f"{SSH_USER}@{SSH_HOST}:{REMOTE_UPDATE}/{tmp}"])
    # 2) 备份旧文件并原子替换
    script = r"""
import os, shutil, time
base = os.path.expanduser("~/project")
upd = os.path.join(base, "update")
ts = time.strftime("%Y%m%d-%H%M%S")
bak = os.path.join(base, "update_backups", ts)
os.makedirs(bak, exist_ok=True)
for n in ("\u8f7b\u91cf\u804a\u5929\u5ba4.exe", "version.json"):
    p = os.path.join(upd, n)
    if os.path.exists(p):
        shutil.copy2(p, os.path.join(bak, n))
os.replace(os.path.join(upd, ".incoming.exe"), os.path.join(upd, "\u8f7b\u91cf\u804a\u5929\u5ba4.exe"))
os.replace(os.path.join(upd, ".incoming.json"), os.path.join(upd, "version.json"))
print("deployed", ts, bak)
"""
    out = remote_py(script)
    print(out)


def verify(manifest):
    url = PUBLIC_BASE + "/update/version.json"
    body = run_ok([CURL, "-fsS", "-m", "20", "-H", "Cache-Control: no-cache", url])
    remote = json.loads(body)
    for k in ("version", "file", "size", "sha256"):
        if remote.get(k) != manifest[k]:
            raise RuntimeError(f"清单校验不一致 {k}: 线上={remote.get(k)!r} 本地={manifest[k]!r}")
    # 下载安装包核对 sha256
    tmp = tempfile.NamedTemporaryFile(delete=False, suffix=".exe")
    tmp.close()
    try:
        run_ok([CURL, "-fsS", "-m", "60", "-o", tmp.name,
                PUBLIC_BASE + "/update/" + urllib.parse.quote(manifest["file"])])
        h = hashlib.sha256(open(tmp.name, "rb").read()).hexdigest()
        sz = os.path.getsize(tmp.name)
        if h != manifest["sha256"] or sz != manifest["size"]:
            raise RuntimeError(f"安装包校验不一致: 线上 sha={h} size={sz}")
    finally:
        os.unlink(tmp.name)
    print(f"线上校验通过: v{remote['version']} {remote['size']} bytes sha256={remote['sha256'][:16]}...")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("version", nargs="?", help="新版本号, 例如 1.4.2")
    ap.add_argument("notes", nargs="?", help="更新说明(写入 version.json 的 notes)")
    ap.add_argument("--dry-run", action="store_true", help="只临时编译，不改工程/不发布")
    ap.add_argument("--no-upload", action="store_true", help="更新本地工程但不发布")
    ap.add_argument("--deploy-only", action="store_true", help="不重新编译，把本地 update/ 现有版本上传并校验")
    args = ap.parse_args()

    if args.deploy_only:
        upd_dir = os.path.join(ROOT, "update")
        man = json.load(open(os.path.join(upd_dir, "version.json"), encoding="utf-8"))
        exe_path = os.path.join(upd_dir, EXE_NAME)
        actual = hashlib.sha256(open(exe_path, "rb").read()).hexdigest()
        if actual != man.get("sha256") or os.path.getsize(exe_path) != man.get("size"):
            raise SystemExit("本地 update/ 的 exe 与 version.json 不一致，拒绝发布")
        print(f"上传本地已构建版本 v{man['version']} {man['size']} bytes ...")
        deploy(exe_path, os.path.join(upd_dir, "version.json"))
        verify(man)
        print("发布完成")
        return
    if not args.version or not args.notes:
        ap.error("需要提供 version 和 notes（或使用 --deploy-only）")

    src = os.path.join(ROOT, "client")
    if not os.path.isdir(src):
        src = os.path.join(ROOT, "source")  # 兼容本地工程的 source/ 布局
    cur = read_version(src)
    if semver_tuple(args.version) <= semver_tuple(cur):
        raise SystemExit(f"新版本 {args.version} 必须大于当前版本 {cur}")

    if args.dry_run:
        tmp_root = tempfile.mkdtemp(prefix=".dryrun-", dir=ROOT)
        try:
            tsrc = os.path.join(tmp_root, "source")
            shutil.copytree(src, tsrc, ignore=shutil.ignore_patterns("build", "dist"))
            patch_version(tsrc, args.version)
            exe = build(tsrc)
            man = make_manifest(exe, args.version, args.notes)
            write_manifest(os.path.join(tmp_root, "version.json"), man)
            print(json.dumps(man, ensure_ascii=False, indent=2))
            print(f"[dry-run] 编译通过，未改动 {ROOT} 与线上")
        finally:
            shutil.rmtree(tmp_root, ignore_errors=True)
        return

    patch_version(src, args.version)
    exe = build(src)
    man = make_manifest(exe, args.version, args.notes)
    upd_dir = os.path.join(ROOT, "update")
    os.makedirs(upd_dir, exist_ok=True)
    shutil.copy2(exe, os.path.join(upd_dir, EXE_NAME))
    write_manifest(os.path.join(upd_dir, "version.json"), man)
    print(f"本地构建: v{args.version} {man['size']} bytes sha256={man['sha256'][:16]}...")
    if args.no_upload:
        print("--no-upload: 仅更新本地工程")
        return
    deploy(os.path.join(upd_dir, EXE_NAME), os.path.join(upd_dir, "version.json"))
    verify(man)
    print("发布完成")


if __name__ == "__main__":
    main()
