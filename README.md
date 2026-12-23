# 轻量多人聊天室

一个把「轻量」做到极致的多人聊天 + 语音通话项目：**C++20 / Win32 原生桌面客户端**（单文件源码、单 exe 约 2.5MB、空闲内存约 15MB）+ **Python aiohttp 服务端**（纯转发、不落库）+ **单页网页端**（零外部资源）。三端同房聊天，语音走 48kHz Opus 编码。

## 下载

最新版发布包在 [GitHub Releases](https://github.com/he-025/light-chatroom-app/releases/latest)：下载 zip 解压后，桌面端直接运行 `轻量聊天室.exe`（免安装），服务端按包内使用说明启动；体验包说明里示例设置的口令为 `123456`，仅供本地体验，不是服务端内置默认口令。源码/Docker 启动必须自行设置环境变量 `CHAT_PASSWORD`，未设置时服务端拒绝启动；公网部署务必改成强口令。

## 功能

- **多人聊天**：多房间、在线成员列表、加入/离开提示；聊天记录只存客户端本机，服务端不保存任何消息
- **语音通话**：48kHz Opus（20ms 帧、约 32kbps、FEC 丢包重建、DTX 静音压缩），带宽约为裸 PCM 的 1/4；40–80ms 自适应抖动缓冲、成员独立音量（0–200%）、静音/挂断
- **三端互通**：桌面端用 libopus，网页端用浏览器 WebCodecs 编解码 Opus，同房语音互通；不支持 WebCodecs 的浏览器自动回退旧 PCM
- **在线更新**：客户端从当前服务器 `/update/version.json` 检查更新，SHA-256 校验、失败自动回滚
- **断线重连**：指数退避重连 + 应用层心跳半开检测
- **安全与限流**：口令验证、令牌桶限流（按音频时长计费）、单 IP 登录失败锁定、Origin 校验、每客户端独立发送队列（慢接收端只丢自己的帧）

## 架构

```
桌面客户端 (Win32) ─┐
                    ├─ WebSocket (/ws) ─ 服务端 (aiohttp, 纯转发) ─ 同房间其他成员
网页端 (单页 HTML) ─┘        │
                             ├─ /        网页版页面
                             ├─ /health  健康检查
                             └─ /update/ 客户端版本清单与 exe 下载
```

- 握手时能力协商：`cap: {bin: true, opus: true}`；服务端按编码分发，Opus 帧（魔数 `0xA2`）只发给 Opus 客户端，旧 PCM 帧（魔数 `0xA1`）只发给旧客户端，同编码互通、聊天不受影响
- 二进制语音帧：上行 `[魔数][seq:2B 大端][payload]`，下行 `[魔数][from:4B 大端][seq:2B 大端][payload]`
- 服务端无数据库、无账号系统，房间状态全在内存，重启即清空

## 快速开始

### 服务端

```bash
pip install -r server/requirements.txt
cd server
PORT=8000 CHAT_PASSWORD=换成你的口令 python server.py
```

浏览器打开 `http://localhost:8000` 即可使用网页版。`CHAT_PASSWORD` 为必填环境变量，未设置时服务端拒绝启动。

也可以用 Docker（仓库根目录自带 Dockerfile）：

```bash
docker build -t lightchat .
docker run -d --name lightchat --restart unless-stopped \
  -p 8000:8000 -e CHAT_PASSWORD=换成你的口令 \
  -v /srv/lightchat/update:/app/update lightchat
```

挂载 `update` 卷后，发版只需替换卷里的 `version.json` 和 exe，不用重建镜像或重启容器。

### 桌面客户端

依赖 MSYS2 UCRT64 工具链（g++ ≥ 13、windres、lld）与 libopus、RNNoise：

```bash
pacman -S --needed mingw-w64-ucrt-x86_64-opus mingw-w64-ucrt-x86_64-rnnoise
cd client
bash build.sh          # 产出 client/dist/轻量聊天室.exe
```

首次启动手动填写服务器地址、昵称与口令（房间默认「大厅」），之后自动回填。

## 仓库结构

```
├── README.md
├── Dockerfile                  # 服务端镜像（python:3.10-slim + aiohttp，含健康检查）
├── client/                     # 桌面客户端
│   ├── native_client.cpp       # 单文件 Win32 客户端（登录/聊天/语音/在线更新）
│   ├── build.sh                # MSYS2 UCRT64 构建脚本
│   ├── app.manifest / resource.rc
│   └── README.md               # 客户端详细说明与实测数据
├── server/                     # 服务端 + 网页版
│   ├── server.py               # aiohttp WebSocket 服务端（聊天/语音纯转发）
│   ├── index.html              # 单页网页版（WebCodecs Opus、深色主题）
│   ├── Dockerfile
│   └── requirements.txt
├── tools/
│   ├── release.py              # 一键发版：改号→编译→生成清单→上传→线上校验
│   └── restart_server.py       # 重启远端 server.py 并等待 /health
└── docs/
    └── 项目说明书.md
```

## 部署说明

代码不写死任何域名：客户端首次启动手动填服务器地址，网页版走同源 `/ws`，检查更新与下载都从当前服务器的 `/update/` 拉取。

- 反向代理需支持 `/ws` 的 WebSocket Upgrade，建议读超时 ≥ 60s、关闭代理缓冲（Nginx: `proxy_buffering off`）
- `/update/version.json` 已返回 `Cache-Control: no-store`，网关不要再做缓存
- 健康检查：`GET /health` 返回 `ok`
- `server.py` 启动时把 `index.html` 读入内存，修改页面后需重启才生效；`update/` 清单每次请求重读，换客户端版本不用重启
- 发版脚本的部署目标通过环境变量配置（`LIGHTCHAT_SSH_HOST` / `LIGHTCHAT_SSH_PORT` / `LIGHTCHAT_SSH_USER` / `LIGHTCHAT_KEY` / `LIGHTCHAT_REMOTE_UPDATE` / `LIGHTCHAT_PUBLIC_BASE`），仓库内不写死任何服务器地址

## 注意事项

- 客户端会在 exe 同目录写 `native_client_config.json`（含明文口令）与 `chat_history_<房间>.jsonl`，分发 exe 时请勿把这两个文件一起带走
- 客户端在线更新只接受更高版本号，降级需手动覆盖安装
- 语音互通：1.4.x Opus 客户端之间互通；更早的 1.3.x PCM 客户端与新版同房聊天正常、语音不互通，需全员升级

## 版本记录

- **v1.5.2**（2026-12-20）：修复点挂断偶发卡死（WinMM 回调在途计数，关设备前等回调归零）
- **v1.5.1**（2026-12-20）：修复抖动缓冲逐采样裁剪导致的说话电流声（整帧丢弃+淡入）；麦克风/扬声器设备下拉选择，通话中切换即生效；打开设备失败自动重试/枚举兜底并报系统错误原文
- **v1.5.0**（2026-12-19）：采集端信号链升级——80Hz 高通 → RNNoise 降噪/VAD → AGC 自动增益 → 软限幅，治说话时电流声与音量不一致；DSP 参数可在配置文件调
- **v1.4.1**（2026-12-19）：新增「退出房间」按钮；修复反复进出房间句柄/内存累积；网页端深色主题；新增发布/重启工具脚本
- **v1.4.0**（2026-12-18）：语音升级 48kHz Opus（桌面端 libopus + 网页端 WebCodecs，服务端按 `cap.opus` 分发），带宽降至约 1/4
- **v1.3.x**：原生 Win32 客户端成型——语音通话、抖动缓冲与丢包补偿、成员独立音量、断线重连、在线更新
