#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
轻量多人聊天室 · 服务端(单端口版, 可直接部署到 Sealos 等云平台)
架构: Python asyncio 单进程 + WebSocket 纯转发(服务端不存储任何聊天记录)
  - GET /       返回聊天页面(index.html)
  - WS  /ws     聊天/语音消息通道
  - GET /health 健康检查
  - GET /update/version.json  客户端版本清单(在线更新用)
  - GET /update/<安装包>      新版客户端安装包(按清单白名单流式下发)
特点: 事件驱动、零轮询、无数据库, 空闲几乎不占 CPU, 内存占用几十 MB
聊天记录只保存在各个客户端本机; 服务端只做口令校验、广播与语音帧中继。
运行: pip install -r requirements.txt && python server.py
端口: 默认 8000, 可用环境变量 PORT 修改(云平台部署时与容器端口保持一致)
口令: 通过环境变量 CHAT_PASSWORD 设置(必填, 未设置时服务端拒绝启动)

语音链路优化(与客户端配套):
  - 每条连接只有一个发送者(sender task), 文本可靠、音频可丢; 慢客户端
    只影响自己的队列, 不再拖住同房间其他人。
  - 队列容量与限流统一按"音频毫秒数"计费, 与帧长解耦(20ms/64ms 帧都适用)。
  - 音频帧带 seq(每连接独立)与 ts(仅用于接收端抖动估计), 服务端只透传。
  - 支持二进制音频帧与旧 JSON/base64 帧双格式; 按每个接收端在 join 时
    声明的能力分别下发, 旧客户端无需升级即可继续通话。
"""

import asyncio
import base64
import binascii
import hmac
import itertools
import json
import os
import struct
import time
from collections import deque
from pathlib import Path
from urllib.parse import quote, urlsplit

from aiohttp import WSMsgType, web

HOST = "0.0.0.0"
PORT = int(os.environ.get("PORT", "8000"))
# 进入聊天室的口令, 部署时可用环境变量 CHAT_PASSWORD 覆盖
ACCESS_PASSWORD = os.environ.get("CHAT_PASSWORD", "")
BASE_DIR = Path(__file__).resolve().parent
INDEX_BYTES = (BASE_DIR / "index.html").read_bytes()

# ---------- 客户端在线更新(OTA)发布目录 ----------
# 由 make_update.py 生成: version.json + 新版本安装包。
# 可用 UPDATE_DIR 环境变量指向别处, 便于本地测试复用同一份发布目录。
UPDATE_DIR = Path(os.environ.get("UPDATE_DIR", str(BASE_DIR / "update"))).resolve()
UPDATE_MANIFEST = UPDATE_DIR / "version.json"
UPDATE_MAX_SIZE = 120 * 1024 * 1024  # 安装包体积上限, 防止误发布超大文件

# ---------- 资源与限流上限 ----------
MAX_CLIENTS = int(os.environ.get("MAX_CLIENTS", "300"))
MAX_NICK_LEN = 20
MAX_ROOM_LEN = 20
MAX_CHAT_LEN = 500
MAX_AUDIO_B64_LEN = 60000
MAX_AUDIO_RAW_LEN = 30000
# 每连接令牌桶: 允许突发 / 每秒持续速率
CHAT_BURST, CHAT_RATE = 8.0, 2.0
# 音频限流按"音频时长"计费, 与帧长无关: 正常语音恒定 1000 ms 音频 / 秒。
# 若按帧数限流, 20ms 帧(50 帧/秒)会被误杀, 故不再使用帧数阈值。
AUDIO_MS_BURST, AUDIO_MS_RATE = 1500.0, 1100.0
AUDIO_BYTES_BURST, AUDIO_BYTES_RATE = 96 * 1024.0, 48 * 1024.0  # Opus 正常约 4KB/s, PCM 约 16KB/s
# 每条连接的音频发送队列上限(按音频时长), 超过就丢最旧帧, 保证延迟有界
AUDIO_QUEUE_MS = float(os.environ.get("AUDIO_QUEUE_MS", "160"))
MAX_TEXT_QUEUE = 400  # 文本/系统消息可靠队列上限, 防异常客户端撑爆内存
# 单 IP 口令爆破防护: 60 秒内最多失败 10 次
JOIN_FAIL_LIMIT, JOIN_FAIL_WINDOW = 10, 60.0

# ---------- 音频帧约定 ----------
# 两种编码同房共存、互不互通(服务端不转码), 按接收端能力分发:
#   PCM : 8kHz / 16bit / 单声道 / 小端, 魔数 0xA1(旧客户端/网页端)
#   Opus: 48kHz / 20ms 帧 / 约 32kbps, 魔数 0xA2(新版桌面客户端, cap.opus)
# 二进制帧:
#   客户端 -> 服务端: [魔数][seq:2B 大端][payload...]
#   服务端 -> 客户端: [魔数][from:4B 大端][seq:2B 大端][payload...]
# JSON 帧(base64 PCM)为最旧客户端保留。seq 每连接独立计数。
BIN_MAGIC = 0xA1
BIN_MAGIC_OPUS = 0xA2
OPUS_FRAME_MS = 20.0  # Opus 固定 20ms 帧, 限流/队列按此计费(不能按字节估算)
BIN_C2S_HEAD = 3
BIN_S2C_HEAD = 7
SR_HZ = 8000
BYTES_PER_SAMPLE = 2

# ---------- 房间与连接管理 ----------
rooms = {}          # room -> set(websocket)
clients = {}        # websocket -> {"id", "nickname", "room", "bin", "opus"}
voice_members = {}  # room -> set(websocket), 正在语音通话的成员
send_state = {}     # websocket -> 单一发送者状态(队列 + task)
_ids = itertools.count(1)  # 连接唯一编号(语音信令寻址用)
_join_fails = {}    # ip -> deque[monotonic], 口令失败时间窗口


class TokenBucket:
    """简单令牌桶限流器, 用于防刷屏/防音频帧泛洪, 不阻塞事件循环"""

    __slots__ = ("capacity", "rate", "tokens", "updated")

    def __init__(self, capacity, rate):
        self.capacity = float(capacity)
        self.rate = float(rate)
        self.tokens = float(capacity)
        self.updated = time.monotonic()

    def allow(self, cost=1.0):
        now = time.monotonic()
        self.tokens = min(self.capacity,
                          self.tokens + (now - self.updated) * self.rate)
        self.updated = now
        if self.tokens < cost:
            return False
        self.tokens -= cost
        return True


def _ip_blocked(ip):
    q = _join_fails.get(ip)
    if not q:
        return False
    now = time.monotonic()
    while q and now - q[0] > JOIN_FAIL_WINDOW:
        q.popleft()
    if not q:
        _join_fails.pop(ip, None)
        return False
    return len(q) >= JOIN_FAIL_LIMIT


def _record_join_fail(ip):
    now = time.monotonic()
    _join_fails.setdefault(ip, deque()).append(now)
    # 防止大量来源 IP 撑爆内存
    if len(_join_fails) > 10000:
        for key in list(_join_fails)[:1000]:
            _join_fails.pop(key, None)


def _origin_allowed(request):
    """防跨站 WebSocket 劫持: 浏览器带 Origin 时必须与本站同源;
    非浏览器客户端(如桌面端)不带 Origin, 放行。可用 ALLOWED_ORIGINS 追加白名单。"""
    origin = request.headers.get("Origin")
    if not origin:
        return True
    extra = {o.strip().rstrip("/") for o in
             os.environ.get("ALLOWED_ORIGINS", "").split(",") if o.strip()}
    if origin.rstrip("/") in extra:
        return True
    try:
        parsed = urlsplit(origin)
    except ValueError:
        return False
    if parsed.scheme not in ("http", "https"):
        return False
    return parsed.netloc.lower() == (request.host or "").lower()


# ---------- 单连接单发送者: 慢客户端自食其果, 不拖累全房间 ----------
async def _sender(ws, state):
    """该连接唯一的写入点。aiohttp 的 send_* 不允许多个协程并发调用,
    所以文本与音频统一从这里按序发出; 音频队列按时长有界, 满则丢最旧。"""
    try:
        while True:
            await state["ev"].wait()
            while state["q"]:
                payload, is_bytes, ms = state["q"].popleft()
                if ms:
                    state["audio_ms"] -= ms
                if ws.closed:
                    return
                try:
                    if is_bytes:
                        await ws.send_bytes(payload)
                    else:
                        await ws.send_str(payload)
                except Exception:
                    return
            state["ev"].clear()
    except asyncio.CancelledError:
        pass


def _new_send_state(ws):
    state = {"q": deque(), "audio_ms": 0.0,
             "ev": asyncio.Event(), "task": None}
    state["task"] = asyncio.create_task(_sender(ws, state))
    send_state[ws] = state
    return state


def enqueue(ws, payload, is_bytes=False, ms=0.0):
    """把一条出站消息放进该连接的队列; 同步、不等待网络。"""
    state = send_state.get(ws)
    if state is None or ws.closed:
        return
    q = state["q"]
    if ms > 0:  # 音频: 按时长有界, 超了从最旧的音频帧开始丢
        q.append((payload, is_bytes, ms))
        state["audio_ms"] += ms
        while state["audio_ms"] > AUDIO_QUEUE_MS:
            dropped = False
            for i, item in enumerate(q):
                if item[2] > 0:
                    state["audio_ms"] -= item[2]
                    del q[i]
                    dropped = True
                    break
            if not dropped:
                break
    else:  # 文本: 可靠, 只设总条数上限
        if len(q) >= MAX_TEXT_QUEUE:
            return
        q.append((payload, False, 0.0))
    state["ev"].set()


def _drop_send_state(ws):
    state = send_state.pop(ws, None)
    if state and state["task"]:
        state["task"].cancel()


def broadcast(room, payload, exclude=None):
    """把消息广播给房间内所有人(可选排除发送者自己); 只入队不等待网络"""
    text = json.dumps(payload, ensure_ascii=False)
    for ws in rooms.get(room, ()):
        if ws is not exclude and not ws.closed:
            enqueue(ws, text)


def push_users(room):
    users = [clients[ws]["nickname"] for ws in rooms.get(room, ())
             if ws in clients]
    broadcast(room, {"type": "users", "count": len(users), "users": users})


def push_voice(room):
    """把房间内语音成员名单(id+昵称)推给所有人"""
    members = [
        {"id": clients[ws]["id"], "nickname": clients[ws]["nickname"]}
        for ws in voice_members.get(room, ())
        if ws in clients
    ]
    broadcast(room, {"type": "voice", "members": members})


def audio_ms(raw_len):
    """PCM 字节数 -> 音频时长(毫秒). 队列与限流都用它, 与帧长解耦"""
    return raw_len / BYTES_PER_SAMPLE / SR_HZ * 1000.0


def relay_audio(room, sender_ws, sender_id, payload, seq=0, codec="pcm"):
    """按编码分发: Opus 帧只发给声明 cap.opus 的接收端, PCM 帧只发给其余
    接收端(支持二进制的收二进制帧, 旧客户端收 JSON), 服务端不做转码。
    只入队不 await, 慢接收端只丢自己的最旧帧, 不影响其他人。"""
    ms = OPUS_FRAME_MS if codec == "opus" else audio_ms(len(payload))
    magic = BIN_MAGIC_OPUS if codec == "opus" else BIN_MAGIC
    b64 = None
    for p in voice_members.get(room, ()):
        if p is sender_ws or p not in clients or p.closed:
            continue
        if bool(clients[p].get("opus")) != (codec == "opus"):
            continue  # 编码不同, 互不互通
        if clients[p].get("bin"):
            enqueue(p, struct.pack(">BIH", magic, sender_id, seq & 0xFFFF) + payload,
                    is_bytes=True, ms=ms)
        else:
            if b64 is None:
                b64 = base64.b64encode(payload).decode("ascii")
            enqueue(p, json.dumps({"type": "audio", "from": sender_id,
                                   "seq": seq, "data": b64},
                                  ensure_ascii=False), ms=ms)


async def ws_handler(request):
    if not _origin_allowed(request):
        return web.Response(status=403, text="forbidden origin",
                            content_type="text/plain")
    if len(clients) >= MAX_CLIENTS:
        return web.Response(status=503, text="server busy",
                            content_type="text/plain")

    ws = web.WebSocketResponse(heartbeat=10.0, autoping=True,
                               max_msg_size=1024 * 1024)
    await ws.prepare(request)

    ip = request.remote or "?"
    nickname = None
    room = None
    chat_bucket = TokenBucket(CHAT_BURST, CHAT_RATE)
    audio_ms_bucket = TokenBucket(AUDIO_MS_BURST, AUDIO_MS_RATE)
    audio_bytes_bucket = TokenBucket(AUDIO_BYTES_BURST, AUDIO_BYTES_RATE)
    _new_send_state(ws)

    def reply(payload):
        enqueue(ws, json.dumps(payload, ensure_ascii=False))

    try:
        async for msg in ws:
            if msg.type == WSMsgType.BINARY:
                # 二进制音频帧: 校验头部与 PCM 长度后透传(服务端不做 DSP)
                if not nickname or ws not in voice_members.get(room, set()):
                    continue
                raw = msg.data
                if len(raw) < BIN_C2S_HEAD + 1 or raw[0] not in (BIN_MAGIC, BIN_MAGIC_OPUS):
                    continue
                codec = "opus" if raw[0] == BIN_MAGIC_OPUS else "pcm"
                payload = raw[BIN_C2S_HEAD:]
                if not payload or len(payload) > MAX_AUDIO_RAW_LEN:
                    continue
                if codec == "pcm" and len(payload) % 2:
                    continue
                # Opus 固定 20ms 帧按时长计费; PCM 按字节换算时长
                ms = OPUS_FRAME_MS if codec == "opus" else audio_ms(len(payload))
                if not (audio_ms_bucket.allow(ms)
                        and audio_bytes_bucket.allow(len(payload))):
                    continue
                seq = struct.unpack_from(">H", raw, 1)[0]
                relay_audio(room, ws, clients[ws]["id"], payload, seq, codec)
                continue
            if msg.type != WSMsgType.TEXT:
                continue
            try:
                data = json.loads(msg.data)
            except (ValueError, TypeError):
                continue
            if not isinstance(data, dict):
                continue
            mtype = data.get("type")

            if mtype == "join":
                if nickname:  # 已加入, 忽略重复 join
                    continue
                if _ip_blocked(ip):
                    reply({"type": "error",
                           "content": "尝试次数过多, 请稍后再试"})
                    continue
                provided = data.get("password")
                if (not isinstance(provided, str)
                        or not hmac.compare_digest(provided, ACCESS_PASSWORD)):
                    _record_join_fail(ip)
                    reply({"type": "error", "content": "密码错误, 无法进入"})
                    continue
                _join_fails.pop(ip, None)
                raw_nick = data.get("nickname")
                raw_room = data.get("room")
                nickname = (raw_nick.strip()[:MAX_NICK_LEN]
                            if isinstance(raw_nick, str) else "") or "匿名"
                room = (raw_room.strip()[:MAX_ROOM_LEN]
                        if isinstance(raw_room, str) else "") or "大厅"
                # 能力协商: 客户端声明支持二进制音频帧, 服务端才给它发二进制。
                # 未声明(旧客户端)一律走 JSON/base64, 长期兼容。
                cap = data.get("cap")
                supports_bin = bool(isinstance(cap, dict) and cap.get("bin"))
                supports_opus = bool(isinstance(cap, dict) and cap.get("opus"))
                clients[ws] = {"id": next(_ids), "nickname": nickname,
                               "room": room, "bin": supports_bin,
                               "opus": supports_opus}
                rooms.setdefault(room, set()).add(ws)
                reply({"type": "welcome", "id": clients[ws]["id"],
                       "bin": supports_bin, "opus": supports_opus})
                broadcast(room, {
                    "type": "system",
                    "content": f"{nickname} 加入了房间",
                    "ts": time.time(),
                }, exclude=ws)
                push_users(room)
                print(f"[加入] {nickname} -> 房间「{room}」"
                      f"{' [opus]' if supports_opus else ' [bin]' if supports_bin else ''}",
                      flush=True)

            elif mtype == "chat" and nickname:
                content = data.get("content")
                if not isinstance(content, str):
                    continue
                content = content.strip()[:MAX_CHAT_LEN]
                if not content or not chat_bucket.allow():
                    continue
                ts = time.time()
                broadcast(room, {
                    "type": "chat", "nickname": nickname,
                    "content": content, "ts": ts,
                })

            # ---------- 语音成员管理 ----------
            elif mtype == "voice_join" and nickname:
                voice_members.setdefault(room, set()).add(ws)
                push_voice(room)

            elif mtype == "voice_leave" and nickname:
                voice_members.get(room, set()).discard(ws)
                push_voice(room)

            # ---------- 语音帧经 wss 中继(旧 JSON/base64 路径, 长期兼容) ----------
            elif mtype == "audio" and nickname:
                if ws not in voice_members.get(room, set()):
                    continue
                b64 = data.get("data")
                if not isinstance(b64, str) or len(b64) > MAX_AUDIO_B64_LEN:
                    continue
                try:
                    pcm = base64.b64decode(b64, validate=True)
                except (binascii.Error, ValueError):
                    continue
                if not pcm or len(pcm) > MAX_AUDIO_RAW_LEN or len(pcm) % 2:
                    continue
                ms = audio_ms(len(pcm))
                # 按音频时长限流, 而非帧数: 20ms 与 64ms 帧一视同仁
                if not (audio_ms_bucket.allow(ms)
                        and audio_bytes_bucket.allow(len(b64))):
                    continue
                seq = data.get("seq", 0)
                if not isinstance(seq, int) or seq < 0:
                    seq = 0
                relay_audio(room, ws, clients[ws]["id"], pcm, seq)

            # 旧版 WebRTC 客户端的信令兼容, 当前 WSS 语音方案不使用
            elif mtype == "signal" and nickname:
                target = data.get("target")
                signal_data = data.get("data")
                if not isinstance(signal_data, (dict, str)):
                    continue
                for peer, info in clients.items():
                    if info.get("id") == target and info.get("room") == room:
                        if not peer.closed:
                            enqueue(peer, json.dumps({
                                "type": "signal",
                                "from": clients[ws]["id"], "data": signal_data,
                            }, ensure_ascii=False))
                        break
    finally:
        if nickname and room:
            was_voice = ws in voice_members.get(room, set())
            voice_members.get(room, set()).discard(ws)
            rooms.get(room, set()).discard(ws)
            clients.pop(ws, None)
            if was_voice:
                push_voice(room)
            broadcast(room, {
                "type": "system",
                "content": f"{nickname} 离开了房间",
                "ts": time.time(),
            })
            push_users(room)
            # 空房间及时清理, 防止长期运行内存增长
            if not rooms.get(room):
                rooms.pop(room, None)
                voice_members.pop(room, None)
            print(f"[离开] {nickname} <- 房间「{room}」", flush=True)
        # 取消该连接唯一的发送者, 避免 task 泄漏
        _drop_send_state(ws)
        if not ws.closed:
            await ws.close()
    return ws


# ---------- HTTP: 页面 / 健康检查 / 在线更新 ----------
NO_STORE = {"Cache-Control": "no-store", "X-Content-Type-Options": "nosniff"}


async def index_handler(request):
    return web.Response(body=INDEX_BYTES, content_type="text/html",
                        charset="utf-8", headers=NO_STORE)


async def health_handler(request):
    return web.Response(text="ok", content_type="text/plain",
                        headers={"Cache-Control": "no-store"})


def read_manifest():
    """每次请求都重新读清单, 发布新版本后无需重启服务端"""
    try:
        manifest = json.loads(UPDATE_MANIFEST.read_text(encoding="utf-8"))
        return manifest if isinstance(manifest, dict) else None
    except (OSError, ValueError):
        return None


async def update_version_handler(request):
    manifest = read_manifest()
    if manifest is None:
        return web.json_response({"error": "no update published"},
                                 status=404, headers=NO_STORE)
    return web.Response(
        body=json.dumps(manifest, ensure_ascii=False).encode("utf-8"),
        content_type="application/json", charset="utf-8", headers=NO_STORE)


async def update_file_handler(request):
    """按清单白名单流式下发安装包: 不整包读入内存, 支持 Range 断点续传"""
    name = request.match_info.get("name", "")
    manifest = read_manifest()
    if (not name or name in (".", "..") or "/" in name or "\\" in name
            or not manifest or name != manifest.get("file")):
        raise web.HTTPNotFound(text="not found", content_type="text/plain")
    target = UPDATE_DIR / name
    try:
        if not target.is_file() or target.stat().st_size > UPDATE_MAX_SIZE:
            raise web.HTTPNotFound(text="not found", content_type="text/plain")
        resolved = target.resolve()
    except OSError:
        raise web.HTTPNotFound(text="not found", content_type="text/plain")
    # 防路径穿越: 解析后必须仍在 UPDATE_DIR 内
    if resolved.parent != UPDATE_DIR:
        raise web.HTTPNotFound(text="not found", content_type="text/plain")
    headers = {
        "Content-Type": "application/octet-stream",
        "Content-Disposition": "attachment; filename*=UTF-8''" + quote(name),
        "X-Content-Type-Options": "nosniff",
    }
    # FileResponse 分块发送并走事件循环背压, 不会占用数十 MB 常驻内存
    return web.FileResponse(resolved, headers=headers)


def create_app():
    app = web.Application(client_max_size=64 * 1024)
    app.router.add_get("/", index_handler)
    app.router.add_get("/index.html", index_handler)
    app.router.add_get("/health", health_handler)
    app.router.add_get("/update/version.json", update_version_handler)
    app.router.add_get("/update/{name:.+}", update_file_handler)
    app.router.add_get("/ws", ws_handler)
    return app


def main():
    print(f"聊天室已启动, 监听 {HOST}:{PORT}", flush=True)
    print(f"  本机打开 http://localhost:{PORT}", flush=True)
    if not ACCESS_PASSWORD:
        raise SystemExit("未设置环境变量 CHAT_PASSWORD, 请先设置进入聊天室的口令再启动")
    web.run_app(create_app(), host=HOST, port=PORT,
                access_log=None, print=None)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        print("\n已停止(服务端不保存聊天记录, 记录在各客户端本机)")
