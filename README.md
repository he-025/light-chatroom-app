# 轻量多人聊天室 · v1.4.1

C++20 / Win32 原生桌面客户端 + Python aiohttp 服务端 + 单页网页端。

## 版本说明（v1.4.1）

- 基于**官方 v1.4.0 客户端源码**构建，界面为 v1.4.0 原生 Win32 界面，右上角新增「退出房间」按钮。
- 保留 v1.4.0 的 48kHz Opus 语音（20ms 帧、约 32kbps、FEC 丢包重建、重连重置解码器、`cap.opus` 协商、`0xA2` 二进制帧）。
- 保留 1.3.8 起的内存/句柄修复：进程级复用 WinHTTP 会话、复用 64KB 接收缓冲、退出时清理缓冲并 `_heapmin`/`HeapCompact`。
- 实测空闲 / 进房 / 语音三项内存与句柄数均**不高于官方 v1.4.0 exe**（语音时私有内存 4.45MB vs 4.51MB，句柄 374 vs 387）。
- 首次进入手动输入服务器/昵称/口令，房间默认「大厅」；配置与聊天记录只存客户端本机（exe 同目录）。
- 版本号：`CLIENT_VERSION=1.4.1`、`UA=LightChatroomNative/1.4.1`、manifest `1.4.1.0`。

## 目录结构

```
轻量聊天室-v1.4.1/
├── README.md
├── Dockerfile                  # 通用服务端镜像（python:3.10-slim + aiohttp）
├── source/                     # 桌面客户端源码
│   ├── native_client.cpp       # 单文件 Win32 客户端（登录/聊天/语音/退出房间/更新）
│   ├── app.manifest            # 清单（版本 1.4.1.0）
│   ├── app.ico / resource.rc
│   └── build.sh                # MSYS2 UCRT64 构建脚本
├── server/                     # 服务端 + 网页版
│   ├── server.py               # aiohttp WebSocket：聊天/语音纯转发，无存储
│   ├── index.html              # 液态玻璃网页版（WebCodecs Opus）
│   └── requirements.txt        # aiohttp>=3.9
├── update/                     # 发布产物（上传到 Sealos ~/project/update/）
│   ├── version.json            # 1.4.1 版本清单
│   └── 轻量聊天室.exe          # 1,213,440 字节，sha256=22222ddabbfe501b...
├── tools/
│   ├── release.py              # 一键发版：改号→编译→生成清单→scp 上传→线上校验
│   └── restart_server.py       # 重启远端 server.py 并等待 /health
└── preview/                    # 界面截图（登录页 / 聊天页）
```

## 客户端构建

依赖 MSYS2 UCRT64 工具链（g++ ≥ 13、windres、lld）与 libopus：

```bash
pacman -S --needed mingw-w64-ucrt-x86_64-opus
cd source
bash build.sh          # 产出 source/dist/轻量聊天室.exe
```

## 服务端 / 网页端运行

```bash
pip install -r server/requirements.txt
cd server
PORT=8000 CHAT_PASSWORD=你的私密口令 python server.py
```

- 服务端只做转发，不存消息、不存账号；房间状态在内存，重启即清空。
- `server.py` 启动时把 `index.html` 读入内存，**修改页面后需重启**才生效。
- 公网部署务必设置 `CHAT_PASSWORD` 环境变量，别用源码默认口令。
- 更新目录由 `/update/*` 提供：`version.json` + `轻量聊天室.exe`；清单每次请求重读，换客户端版本不用重启。
- 网页版是单页内联 CSS/JS，无外部资源；Opus 语音依赖浏览器 WebCodecs（新版 Chrome/Edge）。

## 部署到另一台服务器 / 另一个 Sealos

代码里**没有写死任何域名**：客户端首次启动要求手动填服务器地址，网页版走同源 `/ws`，检查更新与下载都从当前服务器地址的 `/update/` 拉取。

**1) 直接运行（Python 3.10+）**

部署目录（三者要放同一层，`server.py` 与 `index.html` 同目录、`update/` 为子目录）：

```
/app/server.py
/app/index.html
/app/update/version.json
/app/update/轻量聊天室.exe
```

```bash
pip install -r server/requirements.txt
cd 部署目录
PORT=8000 CHAT_PASSWORD=换成你的口令 python server.py
```

**2) Docker（包内自带 Dockerfile）**

```bash
docker build -t lightchat .
docker run -d --name lightchat --restart unless-stopped \
  -p 8000:8000 -e CHAT_PASSWORD=换成你的口令 \
  -v /srv/lightchat/update:/app/update lightchat
```

挂载 `update` 卷后，以后发版只需替换卷里的 `version.json` 和 exe，不用重建镜像或重启容器。

**3) 网关/反向代理要求**

- `/ws`：必须支持 WebSocket Upgrade；建议读超时 ≥ 60s、关闭代理缓冲（Nginx: `proxy_buffering off`）。
- `/update/version.json`：服务端已返回 `Cache-Control: no-store`，网关不要再做缓存。
- `/update/<文件>` 下载可能到 1~2MB，放开请求体/响应体限制即可。
- 健康检查：`GET /health` 返回 `ok`。

**4) 客户端与在线更新**

- 用户首次打开桌面客户端输入新服务器地址即可；之后「检查更新」从该地址的 `/update/version.json` 读取版本。
- 网页右上角“下载桌面客户端”读取同域 `/update/` 的清单和 exe，上传 `update/` 后自动显示新版本。

**5) 发版脚本换目标**

`tools/release.py` 默认目标是原 devbox2，现已支持环境变量覆盖（不改代码）：

```
LIGHTCHAT_KEY            SSH 私钥路径（支持绝对路径）
LIGHTCHAT_SSH_HOST       你的服务器域名或 IP
LIGHTCHAT_SSH_PORT       默认 2233
LIGHTCHAT_SSH_USER       如 devbox 或 root
LIGHTCHAT_REMOTE_UPDATE  远端 update 目录，如 /srv/lightchat/update
LIGHTCHAT_PUBLIC_BASE    公网根地址，如 https://chat.example.com
```

`tools/restart_server.py` 同样是按旧 devbox2 写的，换服务器后请改用 systemd / `docker restart lightchat` 或平台自带的重启方式。

## 发版（上传到已配置的 Sealos Devbox）

```bash
# 完整发版：改版本号 → 编译 → 生成 version.json → 上传 → 线上校验
python tools/release.py 1.4.2 "本次更新说明"

# 只上传 update/ 里已生成的 exe + version.json
python tools/release.py --deploy-only

# 本地打包但不发布
python tools/release.py 1.4.2 "说明" --no-upload
```

换服务器时可通过 `LIGHTCHAT_SSH_HOST` / `LIGHTCHAT_REMOTE_UPDATE` / `LIGHTCHAT_PUBLIC_BASE` 等环境变量覆盖默认目标（见上一节）。

- `release.py` 的部署目标通过环境变量配置（见上一节），仓库内不写死任何服务器地址。
- 需要本机 SSH 私钥（不在本包内，请自行保存好私钥）。
- 每次上传前会自动备份旧版到 `~/project/update_backups/<时间>/`。
- `tools/restart_server.py` 用于改 `server.py`/`index.html` 后重启远端服务；只换客户端 exe/清单不需要重启。

## 注意事项

- 客户端会在 exe 同目录写 `native_client_config.json`（含**明文口令**）与 `chat_history_<房间>.jsonl`；分发前请勿把这两个文件一起带走。
- 客户端在线更新只接受**更高版本号**；从 1.4.1 升到更高版本可自动完成，降级需手动覆盖安装。
- 语音互通：1.4.x Opus 客户端之间互通；更早的 1.3.x PCM 客户端语音不互通（聊天正常）。
