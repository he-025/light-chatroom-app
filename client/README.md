# 桌面客户端（v1.7.7）

C++20 + Win32 原生实现，单文件 exe 约 333KB，无运行时依赖，登录界面工作集约 1.5MB。

## 功能

- 多房间聊天，记录按房间存本机 jsonl，可导出 txt
- 房间内多人语音：Opus 编码（20ms 帧、带内 FEC），默认 48kbps 自适应码率（48→32→24kbps 按丢包率升降）
- 通话质量设置：码率、NACK 重传、AEC 回声消除、播放端 80Hz 高通、FEC 期望丢包率、抖动缓冲、降噪/VAD/AGC，每项写明作用与代价，NACK/AEC/高通默认关
- 托盘后台运行（点关闭默认进托盘，通话不断）、单实例
- 麦克风/扬声器选择与热插拔，语音中切换不断线
- 本地皮肤与配置外置到 `%APPDATA%\LightChatroom\`，更新/重装不丢
- 在线更新：下载新版后 SHA256 校验，替换重启

## 构建

```bash
bash build.sh
```

## 配置

配置保存在 `%APPDATA%\LightChatroom\native_client_config.json`，字段示例见 `native_client_config.example.json`。皮肤放在 `%APPDATA%\LightChatroom\skins\`，说明见仓库根目录 README 与 `skins/README.md`。
