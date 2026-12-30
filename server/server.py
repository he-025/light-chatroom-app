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

两级权限:
  - 服务器密码(CHAT_PASSWORD): 固定存储在服务端, 验证通过才允许建立连接/创建或进入房间
  - 房间密码: 每个房间独立, 由第一个创建该房间的用户设置(4~32 位), 服务端只存
    PBKDF2 加盐摘要; 房主凭创建时下发的 owner_token 可修改房间密码, 其他人不可修改。
    房间密码与房主身份保存在内存中(与房间列表一致), 服务端重启后房间需重新创建。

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
import hashlib
import hmac
import ipaddress
import itertools
import json
import math
import os
import secrets
import struct
import time
from collections import deque
from pathlib import Path
from urllib.parse import quote, urlsplit

from aiohttp import WSMsgType, web

HOST = "0.0.0.0"
PORT = int(os.environ.get("PORT", "8000"))
# 创建新房间的服务器密码(加入已有房间不需要), 必须通过环境变量 CHAT_PASSWORD 设置
CREATE_PASSWORD = os.environ.get("CHAT_PASSWORD", "") or ""
BASE_DIR = Path(__file__).resolve().parent
INDEX_BYTES = (BASE_DIR / "index.html").read_bytes()

# ---------- 客户端在线更新(OTA)发布目录 ----------
# 由 make_update.py 生成: version.json + 新版本安装包。
# 可用 UPDATE_DIR 环境变量指向别处, 便于本地测试复用同一份发布目录。
UPDATE_DIR = Path(os.environ.get("UPDATE_DIR", str(BASE_DIR / "update"))).resolve()
UPDATE_MANIFEST = UPDATE_DIR / "version.json"
UPDATE_MAX_SIZE = 120 * 1024 * 1024  # 安装包体积上限, 防止误发布超大文件
# 下载限流: 仅限制 /update/<安装包> 大文件下载(version.json/首页/health/ws 不限)
# 默认每个真实客户端 IP 每分钟 5 次、突发 5 次; 可用环境变量调整
def _env_int(name, default):
    try:
        return int(os.environ.get(name, str(default)))
    except (TypeError, ValueError):
        return default


UPDATE_RATE_LIMIT = max(1, _env_int("UPDATE_RATE_LIMIT", 5))
UPDATE_BURST = max(1, _env_int("UPDATE_BURST", UPDATE_RATE_LIMIT))
UPDATE_BUCKET_MAX = 10000
_update_buckets = {}   # ip -> TokenBucket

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
AUDIO_BYTES_BURST, AUDIO_BYTES_RATE = 96 * 1024.0, 48 * 1024.0  # 正常约 21KB/s
# 每条连接的音频发送队列上限(按音频时长), 超过就丢最旧帧, 保证延迟有界
AUDIO_QUEUE_MS = float(os.environ.get("AUDIO_QUEUE_MS", "160"))
MAX_TEXT_QUEUE = 400  # 文本/系统消息可靠队列上限, 防异常客户端撑爆内存
# 单 IP 口令爆破防护: 60 秒内最多失败 10 次(服务器密码与房间密码共用计数)
JOIN_FAIL_LIMIT, JOIN_FAIL_WINDOW = 10, 60.0
# 房间密码策略与内存上限(防止恶意创建大量房间撑爆内存)
ROOM_PW_MIN, ROOM_PW_MAX = 4, 32
MAX_ROOMS = int(os.environ.get("MAX_ROOMS", "2000"))
ROOM_PW_ITERATIONS = 60_000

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
room_auth = {}      # room -> {"salt": bytes|None, "hash": bytes|None, "owner": token|None}
clients = {}        # websocket -> {"id", "nickname", "room", "bin", "opus"}
voice_members = {}  # room -> set(websocket), 正在语音通话的成员
audio_cache = {}    # (room, sender_id) -> {seq: (payload, codec, ts)}, NACK 重传最近 64 帧 Opus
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


def _valid_ip(s):
    try:
        ipaddress.ip_address(s.strip())
        return True
    except ValueError:
        return False


def _ip_is_private(ip):
    try:
        addr = ipaddress.ip_address(ip)
    except ValueError:
        return False
    return bool(addr.is_private or addr.is_loopback or addr.is_link_local)


def _header_ip_token(value, rightmost=False, skip_private=False):
    parts = [p.strip() for p in value.split(",") if p.strip()]
    valid = [p for p in parts if _valid_ip(p)]
    if not valid:
        return None
    if skip_private:
        for p in reversed(valid):
            if not _ip_is_private(p):
                return p
        return None
    return valid[-1] if rightmost else valid[0]


def _update_client_ip(request):
    """线上在 Sealos 网关之后: peer 为内网/回环时优先取网关写入的真实客户端 IP 头"""
    peer = request.remote or "?"
    if not _ip_is_private(peer):
        return peer
    for h in ("X-Envoy-External-Address", "X-Real-IP"):
        v = request.headers.get(h, "")
        if v:
            ip = _header_ip_token(v)
            if ip:
                return ip
    xff = request.headers.get("X-Forwarded-For", "")
    if xff:
        # 代理通常追加地址: 取最右侧公网 IP; 若全是内网取最左
        ip = _header_ip_token(xff, skip_private=True)
        if ip:
            return ip
        ip = _header_ip_token(xff)
        if ip:
            return ip
    return peer


def _update_rate_check(request):
    """返回 0=放行; >0=需要等待的秒数(429 Retry-After)"""
    ip = _update_client_ip(request)
    now = time.monotonic()
    tb = _update_buckets.get(ip)
    if tb is None:
        if len(_update_buckets) >= UPDATE_BUCKET_MAX:
            for k in [k for k, v in _update_buckets.items() if now - v.updated > 600.0]:
                _update_buckets.pop(k, None)
            if len(_update_buckets) >= UPDATE_BUCKET_MAX:
                _update_buckets.clear()
        tb = TokenBucket(UPDATE_BURST, UPDATE_RATE_LIMIT / 60.0)
        _update_buckets[ip] = tb
    if tb.allow():
        return 0
    rate = UPDATE_RATE_LIMIT / 60.0
    wait = max(1.0, (1.0 - tb.tokens) / rate) if rate > 0 else 60.0
    return int(math.ceil(wait))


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


def _hash_room_pw(password, salt):
    """房间密码只保存加盐摘要, 不落明文"""
    return hashlib.pbkdf2_hmac("sha256", password.encode("utf-8"), salt,
                               ROOM_PW_ITERATIONS)


def _verify_room_pw(password, meta):
    if not meta or not meta.get("hash") or not meta.get("salt"):
        return False
    try:
        calc = _hash_room_pw(password, meta["salt"])
    except (UnicodeError, ValueError):
        return False
    return hmac.compare_digest(calc, meta["hash"])


def _check_room_access(room, data):
    """校验/创建房间权限。返回 (允许进入, 房主 owner_token|None, 错误信息, 错误码)。
    规则:
      - action=join: 房间必须已存在, 只校验房间密码
      - action=create: 房间必须不存在, 先校验服务器密码 CREATE_PASSWORD, 再设置 4~32 位房间密码
      - 无 action(auto): 房间存在按加入处理; 不存在按创建处理(需要 create_password)
      - 房间清空时 finally 会删除 room_auth[room], 所以这里存在的都是仍有人的房间
    """
    meta = room_auth.get(room)
    exists = meta is not None
    action = data.get("action")
    if action not in ("create", "join"):
        action = "auto"
    if action == "join" and not exists:
        return False, None, "房间不存在, 请先创建房间", "room_not_found"
    if action == "create" and exists:
        return False, None, "房间已存在, 请直接加入", "room_exists"
    has_pw_field = "room_password" in data
    rp = data.get("room_password")
    if not exists:
        # 创建新房间: 必须先通过服务器密码验证, 防止公网被刷出大量房间
        cp = data.get("create_password")
        if not isinstance(cp, str) or not cp:
            return False, None, "创建新房间需要输入服务器密码", "create_password_required"
        if not hmac.compare_digest(cp, CREATE_PASSWORD):
            return False, None, "服务器密码错误, 无法创建房间", "create_password_wrong"
        if len(room_auth) >= MAX_ROOMS:
            return False, None, "房间数量已达上限, 请稍后再试", "too_many_rooms"
        if (not has_pw_field or not isinstance(rp, str) or not rp
                or not (ROOM_PW_MIN <= len(rp) <= ROOM_PW_MAX)):
            return (False, None,
                    f"创建房间需设置 {ROOM_PW_MIN}~{ROOM_PW_MAX} 位房间密码",
                    "bad_room_password")
        salt = os.urandom(16)
        token = secrets.token_urlsafe(24)
        room_auth[room] = {"salt": salt, "hash": _hash_room_pw(rp, salt),
                           "owner": token}
        return True, token, None, None
    if meta.get("hash") is None:
        return True, None, None, None  # 无房间密码的兼容房间
    if not has_pw_field:
        return False, None, "该房间已设置房间密码, 请使用新版网页端进入", "legacy_blocked"
    if not isinstance(rp, str) or not _verify_room_pw(rp, meta):
        return False, None, "房间密码错误, 无法进入", "room_password_wrong"
    tok = data.get("owner_token")
    is_owner = bool(isinstance(tok, str) and meta.get("owner")
                    and hmac.compare_digest(tok, meta["owner"]))
    return True, (meta["owner"] if is_owner else None), None, None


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
    members = [{"id": clients[ws]["id"], "nickname": clients[ws]["nickname"]}
               for ws in rooms.get(room, ()) if ws in clients]
    broadcast(room, {"type": "users", "count": len(users),
                     "users": users, "members": members})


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


AUDIO_CACHE_FRAMES = 64      # NACK 缓存窗口: 64 帧约 1.28s


def cache_audio(room, sender_id, seq, payload, codec):
    """缓存发送方最近的 Opus 帧, 供 NACK 重传(20ms*64=1.28s, 单连接约 15KB 上限)"""
    if codec != "opus":
        return
    key = (room, sender_id)
    d = audio_cache.get(key)
    if d is None:
        d = {}
        audio_cache[key] = d
    d[seq & 0xFFFF] = (payload, codec, time.time())
    while len(d) > AUDIO_CACHE_FRAMES:
        del d[next(iter(d))]


def send_audio_frame(p, sender_id, seq, payload, codec):
    """按接收端能力下发一帧音频(二进制 0xA2 或旧 JSON/base64)"""
    ms = OPUS_FRAME_MS if codec == "opus" else audio_ms(len(payload))
    magic = BIN_MAGIC_OPUS if codec == "opus" else BIN_MAGIC
    if clients[p].get("bin"):
        enqueue(p, struct.pack(">BIH", magic, sender_id, seq & 0xFFFF) + payload,
                is_bytes=True, ms=ms)
    else:
        b64 = base64.b64encode(payload).decode("ascii")
        enqueue(p, json.dumps({"type": "audio", "from": sender_id,
                               "seq": seq, "data": b64},
                              ensure_ascii=False), ms=ms)


def relay_audio(room, sender_ws, sender_id, payload, seq=0, codec="pcm"):
    """按编码分发: Opus 帧只发给声明 cap.opus 的接收端, PCM 帧只发给其余
    接收端(支持二进制的收二进制帧, 旧客户端收 JSON), 服务端不做转码。
    只入队不 await, 慢接收端只丢自己的最旧帧, 不影响其他人。"""
    if codec == "opus":
        cache_audio(room, sender_id, seq, payload, codec)
    for p in voice_members.get(room, ()):
        if p is sender_ws or p not in clients or p.closed:
            continue
        if bool(clients[p].get("opus")) != (codec == "opus"):
            continue  # 编码不同, 互不互通
        send_audio_frame(p, sender_id, seq, payload, codec)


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
            if clients.get(ws, {}).get("kicked"):
                continue   # 已被房主移出: 关闭前的残余消息一律忽略

            if mtype == "join":
                if nickname:  # 已加入, 忽略重复 join
                    continue
                if _ip_blocked(ip):
                    reply({"type": "error",
                           "content": "尝试次数过多, 请稍后再试"})
                    continue
                raw_nick = data.get("nickname")
                raw_room = data.get("room")
                nickname = (raw_nick.strip()[:MAX_NICK_LEN]
                            if isinstance(raw_nick, str) else "") or "匿名"
                room = (raw_room.strip()[:MAX_ROOM_LEN]
                        if isinstance(raw_room, str) else "") or "大厅"
                # 创建新房间需服务器密码(create_password), 加入已有房间只需房间密码
                ok, owner_token, room_err, room_code = _check_room_access(room, data)
                if not ok:
                    if room_code in ("room_password_wrong", "create_password_wrong"):
                        _record_join_fail(ip)
                    err_msg = {"type": "error", "content": room_err}
                    if room_code:
                        err_msg["code"] = room_code
                    reply(err_msg)
                    continue
                _join_fails.pop(ip, None)
                # 能力协商: 客户端声明支持二进制音频帧, 服务端才给它发二进制。
                # 未声明(旧客户端)一律走 JSON/base64, 长期兼容。
                cap = data.get("cap")
                supports_bin = bool(isinstance(cap, dict) and cap.get("bin"))
                supports_opus = bool(isinstance(cap, dict) and cap.get("opus"))
                clients[ws] = {"id": next(_ids), "nickname": nickname,
                               "room": room, "bin": supports_bin,
                               "opus": supports_opus}
                rooms.setdefault(room, set()).add(ws)
                welcome = {"type": "welcome", "id": clients[ws]["id"],
                           "bin": supports_bin, "opus": supports_opus,
                           "nack": True,
                           "owner": bool(owner_token),
                           "has_room_password": bool(room_auth.get(room, {}).get("hash"))}
                if owner_token:
                    welcome["owner_token"] = owner_token
                reply(welcome)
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

            # ---------- 房间权限: 仅房主可修改房间密码 ----------
            elif mtype == "set_room_password" and nickname:
                meta = room_auth.get(room)
                token = data.get("owner_token")
                new_pw = data.get("password")
                if (not meta or not meta.get("owner") or not isinstance(token, str)
                        or not hmac.compare_digest(token, meta["owner"])):
                    reply({"type": "room_error",
                           "content": "只有房主可以修改房间密码"})
                elif (not isinstance(new_pw, str)
                      or not (ROOM_PW_MIN <= len(new_pw) <= ROOM_PW_MAX)):
                    reply({"type": "room_error",
                           "content": f"房间密码需为 {ROOM_PW_MIN}~{ROOM_PW_MAX} 位"})
                else:
                    salt = os.urandom(16)
                    meta["salt"] = salt
                    meta["hash"] = _hash_room_pw(new_pw, salt)
                    reply({"type": "room_pw_updated",
                           "content": "房间密码已修改, 新成员需使用新密码进入"})
                    print(f"[改房间密码] 房间「{room}」", flush=True)

            # ---------- 语音成员管理 ----------
            elif mtype == "voice_join" and nickname:
                voice_members.setdefault(room, set()).add(ws)
                push_voice(room)

            elif mtype == "voice_leave" and nickname:
                voice_members.get(room, set()).discard(ws)
                push_voice(room)

            # ---------- NACK 重传: 被丢弃/延迟的 Opus 帧按需补发(仅发给请求者) ----------
            elif mtype == "nack" and nickname:
                target = data.get("target")
                seqs = data.get("seqs")
                if not isinstance(target, int) or not isinstance(seqs, list):
                    continue
                d = audio_cache.get((room, target))
                if not d:
                    continue
                for sq in seqs[:8]:
                    if not isinstance(sq, int):
                        continue
                    item = d.get(sq & 0xFFFF)
                    if item:
                        send_audio_frame(ws, target, sq & 0xFFFF, item[0], item[1])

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

            # ---------- 房主移出成员 ----------
            elif mtype == "kick" and nickname:
                meta = room_auth.get(room)
                token = data.get("owner_token")
                if (not meta or not meta.get("owner") or not isinstance(token, str)
                        or not hmac.compare_digest(token, meta["owner"])):
                    reply({"type": "room_error",
                           "content": "只有房主可以移出成员"})
                else:
                    tid = data.get("target_id")
                    try:
                        tid = int(tid)
                    except (TypeError, ValueError):
                        tid = None
                    target_ws = None
                    for w in rooms.get(room, ()):
                        if w in clients and clients[w]["id"] == tid:
                            target_ws = w
                            break
                    if target_ws is None:
                        reply({"type": "room_error",
                               "content": "该成员已不在房间"})
                    elif target_ws is ws:
                        reply({"type": "room_error", "content": "不能移出自己"})
                    else:
                        tnick = clients[target_ws]["nickname"]
                        clients[target_ws]["kicked"] = True
                        enqueue(target_ws, json.dumps({
                            "type": "kicked", "content": "你已被房主移出房间",
                        }, ensure_ascii=False))
                        async def _close_kicked(w):
                            await asyncio.sleep(0.15)
                            if not w.closed:
                                await w.close()
                        asyncio.create_task(_close_kicked(target_ws))
                        print(f"[移出] {tnick} <- 房间「{room}」(房主 {nickname})",
                              flush=True)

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
            was_kicked = bool(clients.get(ws, {}).get("kicked"))
            was_voice = ws in voice_members.get(room, set())
            voice_members.get(room, set()).discard(ws)
            rooms.get(room, set()).discard(ws)
            audio_cache.pop((room, clients.get(ws, {}).get("id")), None)
            clients.pop(ws, None)
            if was_voice:
                push_voice(room)
            broadcast(room, {
                "type": "system",
                "content": (f"{nickname} 已被房主移出房间" if was_kicked
                            else f"{nickname} 离开了房间"),
                "ts": time.time(),
            })
            push_users(room)
            # 空房间及时清理, 防止长期运行内存增长; 房间内所有人都离开后
            # 一并清除房间密码与房主凭据, 下次进入按新房间重新创建
            if not rooms.get(room):
                rooms.pop(room, None)
                voice_members.pop(room, None)
                for k in [k for k in audio_cache if k[0] == room]:
                    audio_cache.pop(k, None)
                if room_auth.pop(room, None) is not None:
                    print(f"[清空] 房间「{room}」已无人, 已清除房间密码", flush=True)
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
    retry_after = _update_rate_check(request)
    if retry_after:
        headers = dict(NO_STORE)
        headers["Retry-After"] = str(retry_after)
        return web.Response(status=429, text="请求过于频繁，请稍后再试",
                            content_type="text/plain", charset="utf-8",
                            headers=headers)
    name = request.match_info.get("name", "")
    manifest = read_manifest()
    allowed = set()
    if manifest:
        for key in ("file", "installer"):
            val = manifest.get(key)
            if isinstance(val, str) and val:
                allowed.add(val)
    if (not name or name in (".", "..") or "/" in name or "\\" in name
            or name not in allowed):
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
    web.run_app(create_app(), host=HOST, port=PORT,
                access_log=None, print=None)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        print("\n已停止(服务端不保存聊天记录, 记录在各客户端本机)")
