# 轻量多人聊天室

多人实时聊天 + 语音通话，主打**资源占用极低**。桌面客户端是单个原生 exe（约 333KB），服务端单端口运行，聊天记录只存在本机。

## 功能

- **多房间聊天**：昵称登录，房间名自拟；聊天记录保存在本机（桌面端按房间存 jsonl，网页端存 localStorage），服务端不存记录，可一键导出 txt
- **房间密码与房主**：加入已有房间需昵称、房间名、房间密码（4~32 位）；创建新房间需额外输入服务器密码验证，创建者成为房主，可改房间密码、移出成员；全员退出后房间密码与房主凭据自动清除
- **语音通话**：房间内多人语音，20ms 短帧经已有 WSS 通道由服务端中继转发，跨网稳定、无需 NAT 打洞；成员独立音量 0~200%，只改本机收听
- **通话质量设置**：全部放在「设置」里，每项写明作用与代价，桌面端与网页端同步：
  - 自适应码率（默认自动，48→32→24kbps 三档按丢包率升降，可手动固定）
  - NACK 重传、AEC 回声消除、播放端 80Hz 高通（默认关）
  - FEC 期望丢包率（默认 15%）、抖动缓冲（默认自动 40~80ms，可调上下限或固定）
  - 降噪 / VAD / AGC（强度可调）
- **托盘后台运行**：点关闭默认最小化到系统托盘，通话与连接不断；单实例，再次启动激活已有窗口
- **设备热插拔**：麦克风/扬声器可选择，运行中插拔自动刷新，语音中切换不断线，打不开自动回退系统默认
- **本地皮肤**：皮肤放在 `%APPDATA%\LightChatroom\skins\`，与程序目录分离，更新/重装不丢；配置同样外置到 `%APPDATA%\LightChatroom\`
- **在线更新**：客户端检查更新后下载新版，SHA256 校验通过才替换重启，配置与聊天记录不丢
- **安卓网页语音兼容**：旧接口回退、非 HTTPS/无麦克风时给出中文提示
- **下载限流**：更新包下载按真实客户端 IP 令牌桶限流（默认每分钟 5 次）

## 架构

```
浏览器 / 原生 exe --HTTPS/WSS--> 服务端(只转发, 不落库)
        GET / 拿页面, WS /ws 聊天与语音, 同一端口(8000)
        GET /update/version.json 与 /update/<安装包> 发布客户端新版本
聊天记录: 各客户端本机(jsonl / localStorage), 服务端重启不影响
```

- **传输层**：TCP 长连接，WebSocket 协议（RFC 6455），页面和聊天通道共用一个端口
- **消息协议**：JSON 文本帧，以 `type` 区分（`join`/`welcome`/`chat`/`users`/`voice_join`/`kick` 等）；语音走二进制帧 `[0xA1][from:4B][seq:2B][Opus]`，旧客户端自动兼容 JSON/base64 路径
- **服务端透明中继**：只校验格式与限流后原样转发，不做 DSP；单连接单发送者，音频队列按时长有界，慢客户端只丢自己的最旧帧
- **语音链路**：48kHz 采集，Opus 编码（20ms 帧、带内 FEC），自适应抖动缓冲，丢包 PLC 补帧，断线指数退避自动重连
- **心跳保活**：服务端每 20 秒 ping，超时未回 pong 判定掉线

服务端有两套实现，行为一致：Python 版 `server/server.py`（aiohttp）和原生 C++ 版 `server/server_native.cpp`（单线程 poll 事件循环，零第三方依赖）。桌面客户端为 C++20 + Win32 单文件实现。

## 为什么资源占用低

- 服务端单进程事件驱动，无数据库、无磁盘写入，只维护内存中的房间与连接状态，空闲 CPU 约 0，内存几十 MB
- 客户端原生实现，无框架、无运行时依赖，登录界面工作集约 1.5MB
- 网页端原生 JS/CSS，零构建，页面几十 KB；语音只用一个 AudioContext，采集与播放都在 AudioWorklet 线程

## 本地运行

服务端（Python 版）：

```bash
pip install -r server/requirements.txt
CHAT_PASSWORD=<你的服务器密码> python server/server.py
# 打开 http://localhost:8000
```

`CHAT_PASSWORD` 为创建新房间的服务器密码，必填，未设置时服务端拒绝启动。

桌面客户端（Windows）：用 `client/build.sh` 构建，或直接使用 Release 里的体验包；首次连接时填写服务器地址与房间信息即可。

## 部署

服务端单端口（默认 8000），可部署到任意支持长连接的云平台，平台提供 HTTPS 后网页端语音即可用（浏览器要求 HTTPS 或 localhost 才能访问麦克风）。

用 Docker：

```bash
docker build -t light-chatroom .
docker run -e CHAT_PASSWORD=<你的服务器密码> -p 8000:8000 light-chatroom
```

## 文件说明

```
client/     桌面客户端源码(C++20 + Win32)、构建脚本、配置示例
server/     服务端: server.py(Python 版)、server_native.cpp(C++ 版)、index.html(网页端)
installer/  Windows 离线安装向导源码(纯 C + Win32, 内嵌客户端)
skins/      本地皮肤说明
docs/       项目说明书
tools/      发布与运维脚本
```

## 运行参数与安全建议

- `CHAT_PASSWORD`：服务器密码，必填，不要使用弱口令，不要把真实口令写进代码或提交到仓库
- `PORT`：监听端口，默认 8000
- `MAX_CLIENTS` / `MAX_ROOMS`：连接与房间上限（C++ 服务端）
- `UPDATE_RATE_LIMIT` / `UPDATE_BURST`：更新包下载限流
- 房间密码在服务端仅存 PBKDF2 加盐摘要；房主凭据 `owner_token` 只存在房主本机
- 公网部署请放在 HTTPS 反向代理之后；更新包只按清单白名单放行，拒绝路径穿越
