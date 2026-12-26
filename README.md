# 轻量多人聊天室

一个把「轻量」做到极致的多人聊天 + 语音通话项目：**C++20 / Win32 原生桌面客户端** + **Python aiohttp 服务端 / C++ 原生服务端** + **单页网页端**（零外部资源）。三端同房聊天，语音走 48kHz Opus 编码。当前版本 **v1.7.2**。

## 下载

最新版发布包在 [GitHub Releases](https://github.com/he-025/light-chatroom-app/releases/latest)：下载 zip 解压后，桌面端直接运行 `轻量聊天室.exe`（免安装），服务端按包内使用说明启动；体验包说明里示例设置的口令为 `123456`，仅供本地体验，不是服务端内置默认口令。源码/Docker 启动必须自行设置环境变量 `CHAT_PASSWORD`，未设置时服务端拒绝启动；公网部署务必改成强口令。

## 功能

- **房间系统**：房间名 + 房间密码进入；创建新房间需服务器密码验证（`CHAT_PASSWORD`，无默认值），房主可改房间密码、移出成员，房间清空后密码随之清除
- **多人聊天**：在线成员列表、加入/离开提示；聊天记录只存客户端本机，服务端不保存任何消息
- **语音通话**：48kHz Opus（20ms 帧、FEC 丢包重建、DTX 静音压缩），自适应抖动缓冲、成员独立音量、静音/挂断
- **设备选择与热切换（v1.7.2）**：桌面端与网页端均可选择麦克风/扬声器，通话中切换只重启对应一侧，打开失败自动回退系统默认并提示，支持热插拔重新枚举
- **三端互通**：桌面端用 libopus，网页端用浏览器 WebCodecs 编解码 Opus，同房语音互通
- **在线更新与下载限流（v1.7.2）**：客户端从当前服务器 `/update/version.json` 检查更新，SHA-256 校验；安装包下载按真实客户端 IP 令牌桶限流（默认每分钟 5 次，`UPDATE_RATE_LIMIT` / `UPDATE_BURST` 可调）
- **断线重连**：指数退避重连 + 应用层心跳半开检测
- **安全与限流**：口令验证、令牌桶限流、单 IP 登录失败锁定、Origin 校验、每客户端独立发送队列

## 快速开始

### 服务端（Python）

```bash
pip install -r server/requirements.txt
cd server
PORT=8000 CHAT_PASSWORD=<redacted> python server.py
```

浏览器打开 `http://localhost:8000` 即可使用网页版。`CHAT_PASSWORD` 为必填环境变量，未设置时服务端拒绝启动。创建新房间需要该服务器密码，加入已有房间只需要房间密码。

也可以用 Docker（仓库根目录自带 Dockerfile）：

```bash
docker build -t lightchat .
docker run -d --name lightchat --restart unless-stopped \
  -p 8000:8000 -e CHAT_PASSWORD=<redacted> \
  -v /srv/lightchat/update:/app/update lightchat
```

### 服务端（C++ 原生，可选）

`server/server_native.cpp` 为原生实现，内存占用更低；编译后需与 `index.html` 放在同一目录运行，同样必须设置 `CHAT_PASSWORD`：

```bash
g++ -std=c++17 -O2 -static -s server/server_native.cpp -o server_native
CHAT_PASSWORD=<redacted> PORT=8000 ./server_native
```

### 桌面客户端

依赖 MSYS2 UCRT64 工具链（g++ ≥ 13、windres、lld）与 libopus、RNNoise：

```bash
pacman -S --needed mingw-w64-ucrt-x86_64-opus mingw-w64-ucrt-x86_64-rnnoise
cd client
bash build.sh          # 产出 client/dist/轻量聊天室.exe
```

首次启动手动填写服务器地址、昵称与口令，之后自动回填。

### 安装向导（可选）

```bash
cd installer
LIGHTCHAT_SERVER=<你的服务器域名> bash build_installer_native.sh
```

默认内嵌 `../client/dist/轻量聊天室.exe`，可用 `CLIENT_EXE` 指定其他客户端 exe。

## 仓库结构

```
├── README.md
├── Dockerfile                  # Python 服务端镜像
├── UPLOAD-CHECKLIST.md         # 上传前检查清单（一致性/通用性/隐私）
├── client/                     # 桌面客户端源码与构建脚本
├── server/                     # Python/C++ 服务端 + 网页版
├── installer/                  # 离线安装向导源码与构建脚本
├── tools/                      # 发版/重启工具脚本
└── docs/                       # 项目说明书
```

exe、预览图、部署脚本与线上配置不进仓库；`update/` 发布目录通过卷挂载或运行时放入。

## 部署说明

代码不写死任何域名或服务器密码：客户端首次启动手动填服务器地址，网页版走同源 `/ws`，检查更新与下载都从当前服务器的 `/update/` 拉取。

- 反向代理需支持 `/ws` 的 WebSocket Upgrade，建议读超时 ≥ 60s、关闭代理缓冲
- `/update/version.json` 返回 `Cache-Control: no-store`，网关不要再做缓存
- 健康检查：`GET /health` 返回 `ok`
- 发版脚本的部署目标通过环境变量配置，仓库内不写死任何服务器地址

## 注意事项

- 客户端会在 exe 同目录写 `native_client_config.json`（含明文口令）与聊天记录文件，分发 exe 时请勿把这些文件一起带走
- 客户端在线更新只接受更高版本号，降级需手动覆盖安装

## 版本记录

- **v1.7.2**（2026-12-25）：房间系统/房主完善；桌面端与网页端声音设备选择、通话中热切换与失败回退修复；安装包下载 IP 限流；同步 C++ 原生服务端与安装向导源码
- **v1.5.2**（2026-12-20）：修复点挂断偶发卡死（WinMM 回调在途计数，关设备前等回调归零）
- **v1.5.1**（2026-12-20）：修复抖动缓冲电流声；麦克风/扬声器设备下拉选择
- **v1.5.0**（2026-12-19）：采集端信号链升级——80Hz 高通 → RNNoise 降噪/VAD → AGC → 软限幅
- **v1.4.1**（2026-12-19）：新增「退出房间」按钮；网页端深色主题
- **v1.4.0**（2026-12-18）：语音升级 48kHz Opus
- **v1.3.x**：原生 Win32 客户端成型——语音通话、抖动缓冲与丢包补偿、成员独立音量、断线重连、在线更新
