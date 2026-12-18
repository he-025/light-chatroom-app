# 轻量多人聊天室

支持多人实时聊天与语音通话的轻量系统:原生 C++ 桌面客户端 + 网页客户端 + Python 服务端,
主打**资源占用极低**——桌面客户端空闲内存约 14.5 MB,单个 exe 不到 1 MB;
服务端单进程事件驱动,最小资源档的云服务器即可运行。

## 功能

- 多人多房间文字聊天(昵称 + 口令登录,在线人数实时更新)
- 多人语音通话(20ms 短帧、自适应抖动缓冲、丢包补偿、成员独立音量)
- 聊天记录保存在各客户端本机,可导出 txt;服务端纯转发、不落库
- 断线自动重连、应用层心跳保活
- 桌面客户端在线更新(版本清单 + SHA-256 校验 + 失败回滚)

## 架构与协议

- 传输层:TCP 长连接;应用层:WebSocket(RFC 6455),公网走 WSS
- 文字消息:自定义 JSON 协议(join / chat / history / system / users)
- 语音:带序号的二进制音频帧,握手协商能力,兼容旧版 JSON/base64 帧
- 安全:口令恒定时间比较、登录失败锁定、令牌桶限流、Origin 校验

## 目录结构

```
server/   服务端(Python + aiohttp,含网页客户端与 Dockerfile)
client/   Windows 原生桌面客户端(C++20 + Win32 API,零第三方运行时)
```

## 快速开始

### 服务端

```bash
cd server
pip install -r requirements.txt
CHAT_PASSWORD=你的口令 python server.py   # Windows: set CHAT_PASSWORD=你的口令
```

浏览器打开 http://localhost:8000 即可聊天。部署到云平台时用 `server/Dockerfile`
构建镜像,容器端口 8000,并在环境变量里设置 `CHAT_PASSWORD`。

> 口令是必填项:未设置 `CHAT_PASSWORD` 时服务端会拒绝启动,避免裸奔上线。

### 桌面客户端(Windows)

需要 MSYS2 UCRT64 的 g++ 与 lld,详见 [client/README.md](client/README.md):

```bash
cd client
./build.sh
```

运行生成的 exe,填入服务器地址、昵称与口令即可进入。

## 说明

- 客户端配置与聊天记录只写在 exe 同目录,已在 `.gitignore` 中排除,请勿提交到仓库。
- 在线更新:服务端从 `update/` 目录托管版本清单与安装包(该目录默认不入库,
  发布时自行放入 `version.json` 与新版 exe)。
