# 轻量多人聊天室

计算机网络课程项目:多人实时聊天 + 本机聊天记录,主打**资源占用极低**。  
单端口运行,可直接部署到 Sealos 等云平台,生成公网 HTTPS 链接分享给同学。

## 功能

- 多人多房间实时聊天(昵称登录,房间名自拟)
- **房间名 + 房间密码进入**: 加入已有房间只需 昵称、房间名、房间密码(4~32 位); **创建新房间**需额外输入服务器密码验证(默认 `<通过环境变量 CHAT_PASSWORD 设置>`, 环境变量 `CHAT_PASSWORD`), 防止公网被刷出大量房间
- **网页端双按钮(1.7.0)**: 登录页为「创建房间」「加入房间」两个按钮; 创建弹出服务器密码输入框, 验证通过才创建并成为房主; 加入不存在的房间会提示「房间不存在, 请先创建房间」
- **桌面客户端创建流程(1.7.0)**: 填房间名+房间密码点进入; 房间不存在时弹出服务器密码输入框(错误会重新提示), 验证通过后创建并成为房主
- **房主移出成员(1.7.0)**: 房主可在成员列表(网页「👥 成员」面板 / 客户端「移出成员」对话框)移出房间内其他成员; 被移出者收到提示并断开连接
- **<u>房</u>间内多人语音通话**:20ms 短帧经已有 WSS 通道由服务端中继转发,跨网稳定、无需 NAT 打洞
- **音频透明中继**:服务端只校验格式并转发,不做任何 DSP;新客户端走二进制帧,旧客户端自动兼容 JSON/base64
- **语音稳定与低延迟**:单连接单发送者、按音频时长有界的发送队列、自适应抖动缓冲、丢包补偿、断线自动重连
- 聊天记录只保存在客户端本机(原生 exe 按房间存 jsonl,网页存 localStorage),服务端不存记录
- 一键从本机记录导出 txt 文件
- 在线人数实时显示,加入/离开系统提示
- 心跳保活,掉线自动感知
- **客户端在线更新**: 旧版客户端点"检查更新"即可下载新版、SHA256 校验后替换重启,配置与聊天记录不丢
- **成员独立音量**: 语音时给房间内每个其他成员一个 0~200% 滑块,只改本机收听音量,不影响别人、不改音频帧
- **单文件 exe 启动自愈**: 内置 Tcl/Tk 冗余副本,临时解压目录被清理时自动补齐,避免 "Can't find a usable init.tcl"
- **安卓网页语音兼容(1.6.0)**: `navigator.mediaDevices` 缺失时自动回退 `webkitGetUserMedia` 等旧接口;
  非 HTTPS 页面/无麦克风接口给出明确中文提示; 约束不被安卓机型支持时退回 `{audio:true}`;
  在用户点击手势内先建/恢复 AudioContext; 不安全采样率设备回退 ScriptProcessor;
  回退 PCM 统一重采样为 8kHz/16bit(上行 48k→8k 降采样、下行 8k→48k 上采样), 修复安卓回退无声/变调
- **房间密码与房主(1.7.0)**: 创建新房间需服务器密码验证(默认 `<通过环境变量 CHAT_PASSWORD 设置>`), 房间密码(4~32 位)由创建者设置并成为房主,
  服务端仅存 PBKDF2 加盐摘要; 房主凭 `owner_token`(网页存 localStorage / 客户端存本机配置)可「改房间密码」与「移出成员」,
  其他人无法操作; **房间内所有人都退出(房间清空)后自动清除该房间的密码与房主凭据**, 下次进入按新房间重新创建
- **离线微型 Windows 安装向导(纯 C + Win32 + UPX, 约 316.5KB)**: 只有安装向导本身从服务器下载, **客户端已用 UPX --lzma 压缩内嵌在安装向导中**, 点安装后原样写出并校验 SHA-256 写入指定目录, **关闭服务器也能安装**; 单页窗口(安装目录 + 浏览 + 状态 + 开始安装/完成);
  不创建快捷方式/不自动启动; 默认装到 `%LOCALAPPDATA%\Programs\轻量聊天室`, 无需管理员权限; 预填服务器地址, 已有配置与聊天记录不覆盖
- **声音设备选择与切换修复(1.7.2)**: 聊天页恢复「麦克风 / 扬声器」下拉(默认项「系统默认」+ 枚举本机设备), 配置保存 `mic_device` / `speaker_device`(0=默认, N=设备 N-1), 展开下拉/加入语音时重新枚举支持热插拔;
  语音中切换设备按微信通话思路做到不断线: 先两阶段安全停止(置停止标志→Stop/Reset→等待在途音频回调全部退出→Unprepare/Close→释放缓冲, 全程不持 `audioMu` 等回调, 避免死锁),
  只重启被切换的麦克风或扬声器一侧, 另一侧设备、Opus 编解码器与服务器语音房间保持不动(不重发 `voice_join`、不退出语音);
  所选设备打不开依次回退「系统默认」→其他可用设备并提示, 默认也打不开先切其他设备, 全部不可用才干净退出语音并恢复按钮。
- **网页端声音设备选择(1.7.2)**: 网页聊天页语音条新增「🎛 设备」浮层面板(与整体液态玻璃风格一致), 提供麦克风/扬声器下拉(「系统默认」+ `enumerateDevices` 枚举的真实设备, 授权后显示完整名称, 选择存 `localStorage`),
  支持 `devicechange` 热插拔刷新; 语音中切换麦克风只重建采集链路(同一 `AudioContext`/播放节点/Opus 编解码器/WebSocket 语音会话保持不变, 不重发 `voice_join`), 切换到扬声器用 `AudioContext.setSinkId`(Chrome/Edge 110+),
  打不开自动回退系统默认或恢复原设备并提示, 不支持 `setSinkId` 的浏览器禁用扬声器下拉并提示; 语音测试按钮同样走所选扬声器。
- **下载限流(1.7.2)**: `GET /update/<安装包>`(exe / 安装向导)按真实客户端 IP 令牌桶限流, 默认**每分钟 5 次、突发 5 次**(`UPDATE_RATE_LIMIT` / `UPDATE_BURST` 可调);
  超限返回 `429 Too Many Requests` + `Retry-After` + `Cache-Control: no-store`, 在打开文件前拦截; `/update/version.json`、`/`、`/health`、`/ws` 不受限。
  线上位于 Sealos 网关后: peer 为内网/回环时优先取 `X-Envoy-External-Address` / `X-Real-IP` / `X-Forwarded-For`(最右公网 IP), 公网直连直接用 peer IP; 内存状态封顶 1 万 IP、10 分钟不活跃自动清理。Python `server.py` 与 C++ `server_native.cpp` 行为一致。
- **托盘后台运行(1.7.4)**: 点右上角关闭按钮默认最小化到系统托盘后台继续运行, 语音通话与聊天连接保持不断(不退出语音、不重发 `voice_join`);
  托盘图标左键双击恢复主窗口、提示文字显示「未连接/在线/通话中」, 右键菜单提供「打开主窗口 / 关闭窗口时最小化到后台运行(可勾选) / 退出程序」;
  配置项 `close_to_tray`(默认 1=后台运行, 0=点×直接退出)记忆用户选择; 真正退出只走托盘菜单「退出程序」或关闭=退出设置; 系统注销/关机不拦截。
- **通话质量设置(客户端与网页端同步, 全部放在「设置」里, 每项写明作用与代价, 默认关闭/保持当前值)**: 桌面端登录页/聊天页「设置」按钮、网页端右上角 ⚙ 打开同一套设置:
  - **码率(默认自动自适应 0~48kbps)**: 用户可改自适应上下限(0~48 kbps, 默认 0~48; 下限 0 实际最低 6 kbps), 发送码率在范围内按接收方向丢包率连续自适应(约 20 kbps 起步, 100bps 量化; 单窗口 ≥25% ×0.5、连续 2 窗口 ≥10% ×0.85、连续 3 窗口 ≤3% ×1.15、样本 <25 帧忽略); 另有手动滑块/输入(6~48 kbps, 修改即切手动固定)和自动开关; 代价: 拉高占带宽、弱网更卡。
  - **NACK 重传(默认关)**: 服务端缓存每位发送者最近 64 帧 Opus(约 1.28s), 两端客户端在检测到序号缺口时发 `{"type":"nack","target":from,"seqs":[...]}`, 服务端按原 `from/seq` 只向请求者补发; 客户端按序号重排并等待约一个往返(80ms), 超时用 PLC 补帧/跳过; 代价: 延迟增加约一个往返、弱网多耗流量。旧客户端/旧服务端不声明 `cap.nack` 时自动退回原直解路径。
  - **AEC 回声消除(默认关)**: 网页端用 `echoCancellation` 约束(改动时立即按新约束重开采集, 不断通话); 桌面端用 `client/voice_dsp.h` 的 256 阶 NLMS 自适应抵消 + 残留回声抑制(以播放输出为参考); 代价: 多耗 CPU、双讲时可能压人声, 戴耳机不用开。
  - **播放端 80Hz 高通(默认关)**: 桌面端混音后、网页端播放 worklet 混音后各加二阶 Butterworth 高通(80Hz, Q=0.707); 代价: 声音稍薄。
  - **FEC 期望丢包率(默认 15%)**: 桌面端 `OPUS_SET_PACKET_LOSS_PERC` 可调 0~40%; 网页端 WebCodecs 不提供该参数(设置里保留数值并标注仅桌面端生效); 代价: 拉高抗丢包强但同码率下语音可用带宽减少。
  - **抖动缓冲(默认自动)**: 与自适应码率一致——自动时在设置里自定上下限(默认 40~80ms, 上下限均可 20~200ms), 范围内按实测抖动连续调节; 拖滑块/输入数值改为手动固定值(20~200ms)(桌面 `SpeakerRing` / 网页播放 worklet); 代价: 拉大抗卡顿但延迟变大。
  - **降噪/VAD/AGC(默认保持当前值)**: 桌面端 `voicedsp::NoiseSuppressor` 1024 点频谱门 + 强度 0~100%、`Agc` 目标 RMS 500~20000(默认 4000)、VAD 阈值 0~1(默认 0.5 对应原峰值 100)+ 尾音 0~1000ms(默认 200ms); 网页端浏览器 `noiseSuppression` + 采集 worklet 强度门限、AGC 目标 RMS、同款 VAD 阈值/尾音; 代价: 多耗 CPU、降噪过强可能吞字、AGC 会放大环境噪声、VAD 灵敏/尾音长更耗流量。
  - 设置保存在本机: 桌面端 `%APPDATA%\LightChatroom\native_client_config.json`(旧版在 exe 同目录的配置首次启动自动迁移, 更新/重装/换目录不丢设置; 字段 `bitrate_auto/bitrate_min/bitrate_max/bitrate_bps/nack/aec/highpass/fec_loss/jitter_auto/jitter_min/jitter_max/jitter_ms/ns_enabled/ns_strength/vad_threshold/vad_hangover_ms/agc_enabled/agc_target_rms`), 网页端 `localStorage`(键 `lightweight_chat_audio_opts_v1`); 不随更新上传或覆盖。
- **设备热插拔卡死修复(1.7.4)**: 运行中接入的麦克风/扬声器选择卡死、启动时已拔出的残留设备加入语音卡死:
  设备打开移到工作线程并约 2 秒超时(单次流程总预算 3 秒), 先 `WAVE_FORMAT_QUERY` 校验共享模式支持 48kHz 单声道 16bit, 超时/失败按「所选 → 系统默认 → 其他可用设备」回退并提示(全部失败才干净退出语音);
  设备选择改按**设备名称**记录(`mic_device_name` / `speaker_device_name`), 热插拔后索引错位自动重定位, 名称不存在回退「系统默认」;
  新增 `IMMNotificationClient` 音频端点监听(并保留 `WM_DEVICECHANGE` 兜底): 插入设备实时刷新下拉, 语音中选中设备被拔自动切换系统默认并重启该侧设备, 不影响另一侧与语音会话。
- **状态栏提示优化(1.7.4)**: 未加入语音时在聊天页改选麦克风/扬声器, 不再往聊天区写入「[系统] 已选择…」提示(此前会被误当成聊天记录); 改为底部状态栏临时显示「已选麦克风/扬声器：设备名（加入语音后生效）」约 2.6 秒后自动恢复原房间状态文字, 选择仍立即写入本地配置。
- **客户端内存优化(1.7.1)**: 启动完成、退出语音、退出房间后自动 `_heapmin/HeapCompact + SetProcessWorkingSetSize(-1,-1)` 回收空闲工作集;
  登录界面实测任务管理器「内存(工作集)」约 **17.4MB → 1.4~1.5MB**(Private Commit 约 2.7MB), 功能不变
- **全链路 C++ 化(1.6.0)**: 桌面客户端(C++)、安装向导(纯 Win32 无标准库)、服务端(C++ 单线程 poll 事件循环,
  零第三方依赖, 见 `server_native.cpp`) 全部为原生 C++; 仅浏览器网页端保留 HTML/CSS/JS(由浏览器执行)

## 架构与协议

```
浏览器 / 原生 exe --HTTPS/WSS--> Python asyncio 服务端(只转发, 不落库)
        GET / 拿页面,WS /ws 聊天与语音,同一端口(8000)
        GET /update/version.json 与 /update/<安装包> 发布客户端新版本
聊天记录: 各客户端本机(jsonl / localStorage), 服务端重启不影响
```

- **传输层**:TCP 长连接。聊天是双向、低延迟场景,不用 HTTP 轮询。
- **应用层**:WebSocket 协议(RFC 6455)。先用一次 HTTP 请求完成握手升级  
  (Upgrade: websocket),之后双方用帧(frame)互发消息,服务端可主动推送。  
  页面和聊天通道共用一个端口,部署到云平台时只需暴露一个端口。
- **自定义消息协议**:JSON 文本帧,以 `type` 字段区分语义
  - `join` 加入/创建房间(昵称 `nickname`+房间名 `room`+房间密码 `room_password`+`action`(`create`/`join`/省略自动)
    +创建时 `create_password`(服务器密码)+可选 `owner_token`)
    / `welcome` 分配连接 id 并返回 `owner`(是否房主)与 `owner_token`(仅房主)
    / `error` 带 `code`: `room_not_found`/`room_exists`/`create_password_required`/`create_password_wrong`/`bad_room_password`/`room_password_wrong`/`legacy_blocked`
  - `set_room_password` 房主修改房间密码(携带 `owner_token`+新 `password`) → `room_pw_updated` 成功 / `room_error` 非房主或长度不合法
  - `kick` 房主移出成员(携带 `owner_token`+`target_id`) → 被移出者收到 `kicked` 并断开, 房间广播系统提示与新的 `users`; 失败返回 `room_error`
  - `users` 在线名单含 `count`/`users`(昵称数组)/`members`(`[{"id","nickname"}]` 供成员面板与移出使用)
  - `chat` 聊天消息(服务端只广播,不落库;各客户端自行写本机记录)
  - `system` / `users` 系统提示与在线名单
  - `voice_join` / `voice_leave` / `voice` 语音成员管理与名单广播
  - `audio` base64 PCM 音频帧(旧客户端兼容路径,带 `seq`;服务端只校验并转发)
  - **二进制音频帧** `[0xA1][from:4B][seq:2B][PCM]`(新客户端在 `join` 里
    带 `cap:{bin:1}` 协商后启用,服务端按接收端能力分别下发)
  - `signal` 兼容旧版 WebRTC 客户端的信令转发,当前版本不使用
  - 帧序号 `seq` 每连接独立、只用于接收端去重与抖动估计;时钟不跨端对齐
- **心跳保活**:服务端每 20 秒发 ping 帧,超时未回 pong 判定掉线并清理连接。
- **同端口 HTTP 路由**:`GET /` 页面、`GET /health` 健康检查、  
  `GET /update/version.json` 版本清单、`GET /update/<安装包>` 新版客户端。  
  更新包只按清单白名单放行,拒绝路径穿越;聊天、页面、更新复用同一个 TLS 端口。

## 语音通话原理(WSS 透明中继)

早期版本用 WebRTC P2P(UDP/SRTP),但校园网/家庭宽带的对称 NAT 下  
ICE 打洞经常失败,出现"文字能聊、语音听不到"。为保证公网演示稳定,  
最终版改为**服务端中继**,文字与语音共用同一条 TCP/WSS 长连接:

- **采集与编码**:`getUserMedia` 拿麦克风,网页版由 **AudioWorklet** 在音频
  渲染线程按 **8kHz / 16bit / 单声道 / 小端 PCM** 采集,每帧 **160 采样(20ms)**;
  原生 exe 用 sounddevice `RawInputStream` 同样 20ms 一帧。VAD 静音帧不发送,
  既省带宽也让接收端把"停顿"识别为新语音段而不是丢包。
- **上行链路**:客户端入队即由**独立发送线程**唤醒发出,不再等 recv 轮询;
  网页版与 Worklet 之间用 `postMessage` 转移 ArrayBuffer 所有权,避免拷贝。
- **二进制帧 + 双格式兼容**:新客户端在 `join` 里带 `cap:{bin:1}` 协商,
  上行 `[0xA1][seq:2B][PCM]`、下行 `[0xA1][from:4B][seq:2B][PCM]`,
  省掉 JSON 与 base64 的 25~33% 开销。**服务端按每个接收端的能力分别下发**:
  支持二进制的发二进制帧,未升级的旧客户端仍收 `audio` JSON/base64 帧;
  旧客户端发出的 JSON 帧也会被转成二进制帧给新客户端。两条路径长期并存。
- **单连接单发送者**:服务端为每条连接建一个发送 task,文本可靠、音频按
  **音频时长(毫秒)有界**(默认 160ms);慢客户端只丢自己的最旧帧,
  不再拖住同房间其他人。限流同样按"每秒音频毫秒数"计费,
  因此 20ms 与 64ms 帧一视同仁,不会因为换短帧被频控误杀。
- **不做 DSP**:服务端只校验格式、长度与限流后原样转发,
  降噪/回声消除交给浏览器与系统采集链路,服务端保持最轻。
- **播放与抖动缓冲**:网页版**整个页面只有一个 AudioContext**(8kHz),
  不再为每个说话人各开一个;抖动缓冲与播放排程统一放在 Worklet 内,
  用音频 sample clock(`currentFrame`)计时,避免主线程 `Date.now` 与音频
  时钟两套基准打架。原生 exe 用带锁的 `deque` 按播放时钟出队。
  两端都做**自适应抖动缓冲(40~80ms)**、序号去重、短空洞渐弱补偿(PLC),
  补偿长度严格跟帧长绑定,积压按时间有界。
- **成员音量**:网页版在 Worklet 内按说话人乘增益、原生 exe 按 id 乘增益后
  混音,滑块 0~200% 只作用于本机收听;服务端转发的音频帧完全不变。
- **断线自愈**:两端都有指数退避自动重连(1→2→4→8s),重连后自动重新
  `join` + `voice_join`;服务端分配的新连接 id 会触发接收端清空按 id 索引的
  播放状态与音量映射,避免错乱。
- **浏览器限制**:网页版的 `getUserMedia` 只在 HTTPS 或 localhost 下可用,
  Sealos 公网 HTTPS 天然满足;原生 exe 用 sounddevice 直接访问麦克风,
  不受浏览器安全上下文限制。**不要用 http 的局域网 IP 演示网页版语音**。

**工程取舍**:放弃"语音不过服务器",换来不需要 STUN/ICE 打洞、不受 NAT
类型限制、可复用现成 TLS 加密与口令鉴权;代价是占用服务端少量上行带宽。
服务端不做降噪,把处理留给采集端,换取最小服务端开销。文字必须可靠有序,
语音靠 20ms 短帧、单一发送点、有界队列与自适应抖动缓冲压低端到端延迟。

## 客户端在线更新(OTA)

网页版由服务端下发,打开即最新;真正需要更新的是分发出去的原生 exe。  
为了让"上一个版本"能直接升到新版本,服务端在聊天用的同一端口发布清单与安装包:

```
GET /update/version.json  -> {"version","file","size","sha256","notes",...}
GET /update/轻量聊天室.exe -> 新版安装包(只放行清单里声明的那一个文件名)
```

流程(实现见 `updater_core.py`,纯标准库,不增加依赖):

1. **查版本**:客户端启动后静默查一次,也可点"检查更新"。用 HTTPS GET 取清单,  
   语义化版本比较判断是否有新版;服务器没发布清单时友好提示,不影响聊天。
2. **下载校验**:分块 64KB 下载到 `<exe>.new` 临时文件,边下边算 SHA256,  
   完成后比对清单里的大小与摘要,不一致就丢弃,绝不覆盖旧版。
3. **替换重启**:另起一个自身实例执行 `--apply-update <旧pid>`,等旧进程退出后  
   把旧 exe 改名 `.bak` 备份、`os.replace` 原子替换、启动新版本。  
   配置与 `chat_history_*.jsonl` 都在 exe 同目录,全程不动。

**冷启动**:更早的 v1.0 exe 里没有更新逻辑,同目录放一个 `更新器.exe`  
双击运行一次即可完成同样流程(读同目录配置拿服务器地址 → 下载 → 校验 → 替换 → 启动),  
之后客户端自带"检查更新",不再需要更新器。

**单文件 exe 的 Tcl/Tk 自愈**:PyInstaller onefile 会把 tkinter 用的
`_tcl_data`/`_tk_data` 解压到临时 `_MEI` 目录;个别机器上临时目录被安全软件
清理或解压不完整,会报 "Can't find a usable init.tcl"。v1.2.1 起随包内置一份
冗余副本,启动时校验,必要时补齐并把 `TCL_LIBRARY`/`TK_LIBRARY` 指向确实可用
的目录(临时目录失败时回落到 exe 同目录 `.chatroom_runtime/`),再初始化界面。

**发布新版本**(不用重启服务端,清单每次请求重读):

```bash
python make_update.py <新版exe路径> --version 1.3.0 --notes "修复了什么"
```

脚本计算 SHA256 与大小,生成 `部署包/update/version.json` 并放入安装包;  
把整个 `update/` 目录同步到服务器(DevBox 或镜像)即生效,旧版客户端下次检查就能升级。

## 本地皮肤(仅本机, 不上传服务器)

桌面客户端支持**本机自定义皮肤**: 皮肤目录在 `%APPDATA%\LightChatroom\skins\`, 与程序目录分离, 客户端更新/重装只覆盖程序目录, 皮肤不受影响。
皮肤文件只在用户自己电脑上, 不联网、不进 `update/`、不进 `version.json`; 没有皮肤配置时界面与默认完全一致。

```
%APPDATA%\LightChatroom\skins\
  active.txt                 当前启用: 第一行 皮肤名 或 皮肤名:主题, 第二行可选 light/dark
  web\skin.json              皮肤定义(名字即 active.txt 里的皮肤名; 也可放 skins\web.json)
  web\bg.png                 可选壁纸(相对皮肤目录或绝对路径; 支持 png/jpg/bmp)
  README.txt                 说明
```

- `active.txt` 示例: `web`(用 skin.json 的 theme) / `web:light` / `web:dark`; 删除它即恢复默认界面。
- `skin.json` 字段: `font`(字体)、`font_size`(pt)、`radius`(按钮圆角像素)、`wallpaper`(壁纸文件)、
  `light{...}` / `dark{...}` 两套配色。配色键(缺省自动用网页同款默认色):
  `bg` 窗口背景、`panel` 面板、`text` 主文字、`text_muted` 次文字、`accent`/`accent_text`/`accent_press` 主按钮、
  `btn_bg`/`btn_text`/`btn_press` 次要按钮、`input_bg`/`input_text`/`border` 输入框列表、
  `chat_bg`/`chat_text` 聊天消息区、`danger` 挂断/移出等危险文字色。
- 生效范围: 主窗口与各弹窗背景、壁纸(cover 铺满)、标签/输入框/消息区/下拉列表配色、按钮圆角实色(主按钮蓝、悬停/按下、禁用)、
  弹窗(创建/改密码/移出成员/成员音量)与深色标题栏(dark 主题); 无皮肤时按钮仍是系统标准按钮, 逻辑与版本/更新完全不变。
- 测试: `python tests/test_client_skin.py`(独立临时 APPDATA: 无皮肤/无效皮肤回退默认、light/dark 按钮 owner-draw 与背景/主按钮像素校验)。

## 为什么资源占用低

- 服务端单进程、asyncio 事件驱动:一个线程处理所有连接,没有轮询,  
  空闲时 CPU 占用约 0,内存占用几十 MB(实测约 28 MB)。
- 服务端完全无数据库、无磁盘写入,只维护内存中的房间与连接状态。
- 客户端原生 JS/CSS,零框架、零构建,页面只有几十 KB。
- 网页版语音**只用一个 AudioContext**,采集与播放都在 AudioWorklet 音频线程,
  不再为每个说话人各开一条音频图,多线程/多 Context 的开销与主线程阻塞一并消除。
- 另有 `native_client.py`:tkinter + websockets + sounddevice 单进程原生客户端,  
  无浏览器引擎、无本地降噪,口令与聊天记录都留在本机,是长期自用时的最低内存方案。

## 本地运行

```bash
pip install -r requirements.txt
python server.py
```

浏览器打开 <http://localhost:8000> 即可;局域网其他设备打开  
http://<本机IP>:8000 也能进同一房间(连不上多半是 Windows 防火墙  
拦了 Python,放行一下)。

原生轻量客户端(推荐自用):

```bash
pip install -r requirements-client.txt
python native_client.py
```

在登录框填服务器地址(可填公网域名,自动走 wss)、昵称、房间;口令首次进入时  
弹窗输入,验证通过后记在 `%APPDATA%\LightChatroom\native_client_config.json`(旧版 exe 同目录配置首次启动自动复制迁移),以后不用再输。  
聊天记录按房间写在同目录 `chat_history_房间名.jsonl`,进房自动加载,"导出"  
直接从本机文件生成 txt;换一台机器看不到本机记录。  
语音点"加入语音",麦克风与播放器由 sounddevice 直接管理,不经过浏览器。

## 部署到 Sealos(公网访问)

项目已带 `Dockerfile`,单端口 8000,监听 0.0.0.0,满足 Sealos 要求。

**路线 A:DevBox 构建(本机不用装 Docker,推荐)**

1. Sealos 控制台 → DevBox → 新建项目,框架选 Python。
2. 把本项目文件(server.py、index.html、requirements.txt、Dockerfile  
   以及发布客户端更新用的 `update/` 目录)上传/同步进 DevBox。
3. 在 DevBox 里构建并发布镜像(发布版本),平台会自动把镜像填好。

**路线 B:本地构建推仓库(本机装了 Docker)**

```bash
docker build -t <你的镜像仓库>/light-chatroom:v1 .
docker push <你的镜像仓库>/light-chatroom:v1
```

**在应用管理创建应用**

1. Sealos 控制台 → 应用管理 → 创建应用。
2. 镜像名称:路线 A 发布后自动填好;路线 B 填推送的镜像地址。
3. 部署模式选**固定实例**,实例数填 **1**(房间成员与语音中继状态在  
   服务端内存中,多实例会把同一房间的人分开,不要开弹性伸缩)。
4. 资源规格选最小档即可(0.1 核 / 128 MB 都够)。
5. 容器端口填 **8000**,外网访问**开启**,协议选 **https**  
   (平台自动分配域名并签发证书,页面自动走 wss 加密通道)。
6. 部署后等状态 Running,点外网访问地址即可打开聊天室,  
   把链接发给同学就能一起进房演示。

**注意**:服务端不保存任何聊天记录,也没有数据库文件;记录在各客户端本机,  
重新部署/重启服务端不会让客户端记录丢失,换设备则看不到别人的本机记录。  
如需改进入口令,在应用环境变量里加 `CHAT_PASSWORD=你的口令`。

## 演示视频讲稿提纲(约 3 分钟)

1. (0:00-0:30) 介绍选题与架构:多人聊天、本机记录、低资源占用三个目标,  
   展示架构图,点明 WebSocket + asyncio 的选型理由。
2. (0:30-1:20) 现场演示:打开 Sealos 公网链接,输入口令,手机+电脑(或两个窗口)  
   进同一房间群聊,展示实时广播、在线人数、加入/离开提示。
3. (1:20-2:00) 本机记录:刷新页面/重新进房,历史记录从本机加载还在;  
   点"导出记录"下载 txt 并打开展示,说明服务端只转发不存记录。
4. (2:00-2:30) 语音通话:两端点"加入语音"授权麦克风后对话,演示静音/挂断;  
   讲清 WSS 中继相对 WebRTC P2P 的取舍(跨网稳定 vs 少量服务端带宽)。
5. (2:30-3:00) 资源占用与五层结构总结:展示内存/CPU 监控,按应用层→传输层→  
   网络层→数据链路层→物理层串联 WebSocket、TCP、IP、帧与比特。

> 完整逐字稿(精确到秒)见工作区根目录 `演示视频逐字稿.md`。

## 房间权限与安卓语音(1.7.0 迭代说明)

### 创建密码、房间密码与房主流程

1. **创建房间需要服务器密码**: 服务器密码固定存储在服务端, 由环境变量 `CHAT_PASSWORD` 配置, **默认 `<通过环境变量 CHAT_PASSWORD 设置>`**。
   加入已有房间不需要它; 只有创建不存在的房间时校验(失败按 IP 限流, 60 秒 10 次)。
   - 网页端: 登录页「创建房间」「加入房间」双按钮; 点创建弹出服务器密码输入框, 验证通过才发送创建请求。
   - 桌面客户端: 只有一个「进入聊天室」按钮; 服务端返回 `create_password_required`/`create_password_wrong` 时
     客户端弹出服务器密码输入框, 输入后在同一连接重发 `join` 完成创建。
2. **房间密码(4~32 位)**: 创建时设置, 服务端只存 PBKDF2 加盐摘要; 创建成功返回 `owner:true` 与 `owner_token`,
   网页存 `localStorage`(`lightchat_room_owner_<host>_<房间名>`), 客户端存 `native_client_config.json`
   的 `owner_token`/`owner_room`, 界面显示「房主」。加入已有房间只校验房间密码; 错误返回「房间密码错误, 无法进入」。
   - **房间清空即清除密码**: 房间内所有人都退出(最后一个连接断开)后, 服务端同时删除该房间的
     密码摘要与 `owner_token` 记录; 下次进入按新房间处理 —— 加入提示房间不存在, 需重新输入服务器密码创建。
   - 房主进入房间后: 网页语音条出现「🔑 改房间密码」与「👥 成员」; 客户端工具栏出现「改房间密码」「移出成员」。
     服务端仅当 token 与房间 owner 匹配才允许改密/移出, 其他成员调用返回「只有房主可以修改房间密码/移出成员」。
3. **房主移出成员**: 网页成员面板每个成员右侧「移出」按钮; 客户端「移出成员」对话框列出其他成员(不含自己),
   选中后点移出。服务端把目标从房间/语音名单移除, 向目标发送 `kicked` 后断开, 房间广播「X 已被房主移出房间」并推送新名单。
   房主不能移出自己; 目标已不在房间返回对应 `room_error`。被移出者不封禁, 知道房间密码仍可重新加入。
4. **兼容旧客户端**: 旧版 exe(`join` 不带 `room_password`/`create_password`)无法进入带密码房间,
   无服务器密码时也无法创建新房间; 通过客户端内置「检查更新」或网站安装向导可升级到 v1.7.4。
5. 房间密码摘要(PBKDF2-SHA256, 6 万次迭代, 每房间随机盐)与房主 token 只存在服务端内存中,
   与房间列表同生命周期; 服务端重启后房间需重新创建(聊天记录仍只在本机, 不受影响)。
   上限 `MAX_ROOMS`(默认 2000), 超限拒绝创建新房间。

### 安卓网页语音修复

原报错 `Cannot read properties of undefined (reading 'getUserMedia')` 的根因是安卓浏览器在非 HTTPS
或旧 WebView 下 `navigator.mediaDevices` 为 `undefined`。现版本做了四层处理:

- **接口回退**: `requestMic()` 依次尝试 `navigator.mediaDevices.getUserMedia` → 旧前缀接口
  (`webkitGetUserMedia`/`mozGetUserMedia`/`getUserMedia`), 都没有时抛出带中文说明的错误,
  不再出现英文 `TypeError`。
- **错误本地化**: `NotAllowedError`(权限被拒)、`NotFoundError`(无麦克风)、
  `NotReadableError`(被占用)、`OverconstrainedError` 等均转成可操作的中文提示;
  登录页在 HTTP 页面 / 不支持麦克风的浏览器上提前显示警告条 `#envTip`。
- **约束降级与音频上下文**: 安卓机型不支持 `channelCount/sampleRate` 约束时自动用 `{audio:true}`
  重试; 在点击手势内先创建并 `resume()` AudioContext(考虑自动播放策略), 授权返回后再恢复一次;
  `AudioContext` 不支持 48k 或 `AudioWorklet` 时回退 `ScriptProcessor`。
- **8k PCM 回退重采样**: 无 WebCodecs(Opus) 时, 上行把 48k/960 采样降采样为 8k/160 采样(20ms),
  下行把 8k PCM 上采样到 48k 播放, 与服务端 `SR_HZ=8000` 的计费与旧客户端约定一致。

> 说明: 不支持 WebCodecs 的极老浏览器走 PCM 回退路径, 只能与同样走 PCM 的端互通;
> 现代安卓 Chrome/Edge 支持 WebCodecs AudioEncoder, 走 Opus 48k 与桌面端互通。

### Windows 安装向导(纯 C + Win32 + UPX, 离线内嵌客户端, 约 313KB)

- 需求: 「只有安装向导从服务器来, 客户端 exe 不能从服务器来; 关闭服务器也要能安装」→ **离线内嵌客户端**。
- 技术栈: **C 语言**(C11) + Windows Win32 API + MinGW-w64 GCC(`-Os`); 不链接 CRT(`-nostdlib`), 自定义入口 `entry`,
  只导入系统 DLL(bcrypt/ole32/shell32/user32/gdi32/kernel32), **完全不导入 wininet, 没有任何网络调用**; 无 GDI+、无标准库、无解压器。
- 核心思路: 客户端先用 **UPX `--lzma`** 压缩(711,168B → **315,904B**, 44.42%; 1.7.3 起因 `--ultra-brute` 产物会被 Windows Defender 误报 Trojan:Win32/Wacatac.B!ml 而改用 lzma 档), 再把 UPX 后的客户端**原样内嵌**;
  安装时不做任何解压, 直接校验 SHA-256 后原样写出 —— UPX 可执行文件启动时自解压, 无需在安装向导里放 LZMA 解码器。
- 打包: `bash installer/build_installer_native.sh`(加 `--test` 额外产出测试副本; 若 PATH 中有 `upx` 且压缩后更小则采用)。
  1. 客户端用 UPX `--lzma` 压到 **315,904B**; 生成 `RCDATA 101` 原样内嵌; 生成 `meta_gen.h`(客户端大小 + 32 字节 SHA-256);
  2. 主程序 `-Os -flto -fno-builtin -fno-stack-protector` 编译 raw **329,728B** → UPX `--lzma` 仅压 stub → **324,096B(约 316.5KB)**。
- 产物: `installer/dist/轻量聊天室安装向导.exe`(**324,096 字节 / 约 316.5KB**, 安装向导版本 v1.7.4, 客户端 v1.7.4)。
  - 安装链路: 读内嵌 UPX 客户端 → BCrypt SHA-256 比对 → 写 `.installing` → 替换目标 exe → 写初始配置(无解压步骤)。
  - **断开网络/关闭服务器后仍可安装**; 装出的客户端本体也只有 312KB(UPX 启动自解压), 磁盘占用比原始 703KB 小 56%。
  - 界面(无版本副标题): 单页「安装 轻量聊天室」+「安装目录」输入框 + 浏览(`SHBrowseForFolder`)+ 状态文字 + 开始安装/完成。
  - 只保留「正确安装到指定位置」核心功能: 不创建快捷方式、不自动启动、无进度条。
- 体积取舍: 离线安装包无法低于 10KB(客户端本体 703KB, 信息论上不可无损压进 10KB); 7KB 在线版因依赖服务器被放弃。
  当前约 313KB 已是「客户端 UPX 压缩 + 无 CRT 纯 C stub」的接近物理下限(相对最初 12.5MB 缩小约 1/39)。
- 发布: 复制到 `update/轻量聊天室安装向导.exe`, 并在 `update/version.json` 写入:
  `installer`(文件名)、`installer_version`、`installer_size`、`installer_sha256`。
  服务端 `/update/{name}` 白名单同时允许清单里的 `file` 与 `installer`, 浏览器边下边算 SHA-256, 校验不通过不落盘。
  客户端版本变化时需重新构建安装向导(会更新 `meta_gen.h` 里的 SHA-256)。
- 网站入口: 顶部提示条只显示「安装」二字, 点击即下载安装向导(约 313KB, 带进度与 SHA-256 校验); 登录页底部不再放下载区块与免安装版直链。
- 静默安装: `轻量聊天室安装向导.exe --silent --dir <目录>`(兼容忽略 `--no-shortcuts`/`--no-launch`)。
- 安装内容: 校验内嵌 `轻量聊天室.exe` → 原样写入安装目录(覆盖前检查是否被占用) → 首次安装写入
  `native_client_config.json`(预填服务器地址, 已有配置/聊天记录不覆盖) → 点「完成」关闭窗口。

### 下载限流配置(1.7.2)

| 环境变量 | 默认 | 说明 |
|---|---|---|
| `UPDATE_RATE_LIMIT` | `5` | 每个真实客户端 IP 每分钟允许下载 `/update/<安装包>` 的次数(令牌补充速率 = N/60 每秒) |
| `UPDATE_BURST` | 同 `UPDATE_RATE_LIMIT` | 令牌桶容量(短时间可连续下载几次; 默认 5) |

- 只统计 `GET /update/<白名单文件>`(客户端 exe、安装向导), 清单 `/update/version.json` 与首页/健康检查/WebSocket 不限。
- 超限响应: `429` + `Retry-After: <秒>` + `Cache-Control: no-store`, 文本「请求过于频繁，请稍后再试」。
- 真实 IP: 直连时用 TCP peer; 来自内网/回环(Sealos 网关)时优先用 `X-Envoy-External-Address`, 其次 `X-Real-IP`, 再其次 `X-Forwarded-For` 中最右侧公网 IP。
- 同一 IP 下正常访问页面/聊天/更新检查不受影响, 仅连续下载大文件会被限速; 等待 `Retry-After` 秒后可继续下载。

### 原生 C++ 服务端(server_native.cpp)

- 单文件、零第三方依赖、单线程 `poll`/`WSAPoll` 事件循环; HTTP 页面/健康检查/OTA 清单与安装包(支持 Range 断点续传,
  大文件 64KB 分块发送不整包进内存) + WebSocket 聊天/语音中继 + 创建密码/房间密码/房主改密/移出成员, 协议与 `server.py` 完全一致。
- 内置 SHA-1/SHA-256/HMAC/PBKDF2(6 万次迭代)/Base64/JSON 解析, 无 OpenSSL 依赖。
- 构建:
  - Windows(本地测试): `bash build_server.sh win` → `native-server/server_native.exe`(本机已编译)
  - Linux(部署): `bash build_server.sh` → `native-server/server_native_linux`(静态链接, 需 g++)
  - Docker: `docker build -t light-chatroom .`(Dockerfile 已改为多阶段编译 C++ 服务端)
- 自检: `./server_native --selftest`(SHA-256/SHA-1/HMAC/PBKDF2/Base64/JSON 标准向量)。
- 同一套 `tests/` 对 C++ 服务端全部通过: `TEST_SERVER_BIN=<exe路径> python tests/test_server.py`、
  `tests/test_audio_native.py`(0xA2 Opus / 0xA1 PCM / 旧 JSON 音频中继与编码隔离 / Range)、
  `tests/test_browser.py`(Chrome 无头+假麦克风端到端)、`tests/test_server_compare.py`(与 Python 版逐字段对比)。
- 实测常驻内存(Windows 同机同用例): Python 版 WorkingSet ≈ 46MB / Private ≈ 30MB;
  C++ 原生版 WorkingSet ≈ 7.4MB / Private ≈ 1.8MB(Linux 静态版通常更低, 约 2~4MB RSS)。
- 安装向导自身仅在安装过程中运行(实测 WorkingSet ≈ 15.6MB, Private ≈ 2.9MB), 装完进程退出:
  **不参与语音通话, 不会增加任何人语音时的内存占用**; 网页端本次改动只增加少量 JS 函数,
  语音链路仍是单 AudioContext + AudioWorklet, 采集/播放内存与之前一致。

### 语言与运行内存核对表

| 模块 | 语言 | 是否常驻用户电脑 | 说明 |
|---|---|---|---|
| 桌面客户端 `update/轻量聊天室.exe` | C++ | 是(仅打开客户端时) | v1.7.4 + 通话质量设置: 可调 0~48kbps 自适应码率(客户端/网页同步) + NACK/AEC/80Hz 高通/FEC/抖动缓冲/降噪/VAD/AGC + 本地皮肤; 托盘后台/设备热插拔修复同前 |
| 安装向导 `轻量聊天室安装向导.exe` | **C** + Win32 + UPX | 否(安装完即退出) | 离线内嵌 UPX 压缩客户端(1.7.4), 关闭服务器也能装; **324,096B**(v1.7.4, 约 316.5KB) |
| 服务端 `server_native.cpp` | C++ | 否(云服务器) | 由 Python/aiohttp 改写为 C++; Windows 测试 46MB→7.4MB(WS), 线上 Linux 实测 RSS 1.1~1.3MB |
| 网页端 `index.html` | HTML/CSS/JS | 浏览器沙箱内 | 浏览器唯一可执行格式; 改 C++/WASM 反而增大内存, 故保留 |
| 测试/发布脚本 | Python/Bash | 否(仅开发机) | 不随产品运行, 不影响用户内存 |

### 部署到现有 DevBox

```bash
# 1) 上传服务端页面与发布目录到 DevBox 的 /home/devbox/project
scp -i <部署私钥> -P 2233 server.py index.html <部署主机>:/home/devbox/project/
scp -i <部署私钥> -P 2233 update/version.json update/轻量聊天室.exe \
    "update/轻量聊天室安装向导.exe" <部署主机>:/home/devbox/project/update/
# 2) 重启服务(keepalive 会在 5 秒内自动拉起新进程)
ssh -i <部署私钥> -p 2233 <部署主机> "pkill -f 'python3 server.py' || true"
# 3) 校验
curl -fsS https://<你的域名>/health
curl -fsS https://<你的域名>/update/version.json
```

也可直接执行 `bash deploy.sh <部署私钥>` 完成上传与重启。

**部署 C++ 原生服务端(推荐, 省 ~40MB 内存)**:

```bash
# 上传源码并在 DevBox 上用 g++ 编译为静态二进制(不切换)
bash deploy_native.sh <部署私钥>
# 编译成功并确认后, 切换 keepalive 到 ./server_native_linux 并重启(健康检查+清单自检)
bash deploy_native.sh <部署私钥> --switch
```

> 1.7.4 发布产物: 客户端 v1.7.4(**315,904B**, UPX --lzma 压缩, sha256 `39ecd142…`)、离线安装向导 v1.7.4(**324,096B**, 内嵌 1.7.4 客户端, sha256 `e2cf41c6…`)、`version.json`; 上线时同步上传 `client/native_client.cpp`、`client/voice_quality.h`、`update/` 三件并重编/重启服务端(服务端协议未变, 1.7.4 仅客户端变化; 网页端未改)。
> 1.7.4 验证: 新增状态栏提示测试(未入语音选设备不写聊天区、状态栏提示后自动恢复); 四档码率单测全过(48/32/24/16k 降档/回升/防抖/静音忽略, 网页端同步); 客户端真实窗口测试—托盘后台(点×隐藏进程存活语音保持/托盘恢复/托盘退出/关闭=退出切换持久化)、残留设备名回退默认并加入语音正常、设备热切换与 16 次快速切换无卡死; 安装向导静默安装校验 SHA-256 一致。
> 1.7.7 发布产物(2026-12-30 已上线 <线上地址>): 客户端 v1.7.7(**333,312B**, sha256 `c67e870b…`)、离线安装向导 v1.7.7(**342,016B**, sha256 `661fb26a…`, 内嵌 1.7.7 客户端)、`version.json`; 自动抖动缓冲改为与自适应码率一致: 设置里可自定自动抖动上下限(默认 40~80ms, 上下限各 20~200ms), 在范围内按实测抖动连续调节; 手动滑块/输入仍可切为固定值(20~200ms), 桌面与网页端同步并写入本机配置(`jitter_min`/`jitter_max` / `jitMinMs`/`jitMaxMs`)。
> 1.7.7 验证: 客户端设置窗口编辑自动抖动上下限/手动值写盘、网页端上下限交换/越界夹紧/持久化(Chrome 无头)与公网 8 项冒烟全过(含 342,016B 安装向导下载+静默安装校验); 原 1.7.5 客户端/网页/语音质量回归通过。注: 本机当前运行着旧客户端实例, 单实例互斥测试会激活旧窗口导致超时, 需在全部客户端退出后重跑 `tests/test_single_instance_config.py`(本轮已用 `LIGHTCHAT_ALLOW_MULTI=1` 旁路验证配置读写与迁移通过)。
> 1.7.6 发布产物(2026-12-30 已上线 <线上地址>): 客户端 v1.7.6(**333,312B**, sha256 `4497856d…`)、离线安装向导 v1.7.6(**341,504B**, sha256 `752ce197…`, 内嵌 1.7.6 客户端)、`version.json`; 新增单实例互斥(同一登录会话只允许一个客户端, 再启动会激活已有窗口并从托盘恢复后退出)与配置迁移到 `%APPDATA%\LightChatroom\native_client_config.json`(旧版 exe 同目录配置首次启动自动迁移, 更新/替换 exe/换目录均保留设置)。
> 1.7.6 验证: 新增 `tests/test_single_instance_config.py`(旧配置迁移、二次启动退出、托盘隐藏恢复、替换 exe 后设置全保留)通过; 原 1.7.5 全套客户端/网页/服务端/安装向导/公网测试回归通过。
> 1.7.5 发布产物(2026-12-30 已上线 <线上地址>): 客户端 v1.7.5(**332,288B**, sha256 `249d6a75…`)、离线安装向导 v1.7.5(**340,992B**, sha256 `9892e69c…`, 内嵌 1.7.5 客户端)、`version.json`; 同步上传新版 `index.html`、`server.py`、`server_native.cpp` 并在 DevBox 重编 `server_native_linux` 重启(服务端新增 NACK 缓存重传 `{"type":"nack","target","seqs"}` 与 welcome `"nack":true`)。
> 1.7.5 验证: 码率范围/DSP 单测(默认 0~48kbps 自适应、80Hz 高通/频谱降噪/AGC/回声消除)、客户端设置窗口全项与持久化、网页端设置+localStorage+NACK 重排(Chrome 无头)、服务端 Python/原生各 14 组+音频/NACK 各 5 组+parity、客户端真实窗口/设备/托盘/皮肤、浏览器端到端全部通过; 公网 `tests/test_online.py` 8 项全过(含下载 340,992B 安装向导静默安装校验、页面新设置项、WSS NACK 补发)。

> 注意: 1.7.3 起 UPX 压缩档由 `--ultra-brute` 改为 `--lzma`(ultra-brute 产物会被 Windows Defender 误报 Wacatac.B!ml); 构建脚本已用 `env -u UPX` 规避 UPX 程序读取 `UPX` 环境变量报错。
> 之前 1.6.x 的线上记录: 在 DevBox(g++ 14.2) 上静态编译成功, `server_native_linux` 约 953KB;
> 线上实测 RSS ≈ 1.1~1.3MB(原 Python 版约 30MB+), 空闲 CPU 0, 自愈守护可自动拉起;
> 已通过公网 `<线上地址>` 完整冒烟(`tests/test_online.py`: 页面/安装向导下载与
> SHA-256/Range/服务器密码验证建房/房间密码与房主改密/房间清空即清密码/聊天/语音名单/Opus 二进制帧中继)。
> 切换时已将原 `server.py`、`index.html`、`keepalive.sh`、`entrypoint.sh`、`update/` 备份到
> `/home/devbox/project/backup-20261222/`, 并把 `keepalive.sh`/`entrypoint.sh` 替换为原生版本
> (容器重启后仍由 `/usr/start/startup.sh` 启动原生守护)。

### 已知限制

- 房主身份绑定在本机凭据(网页 localStorage / 客户端本机配置的 `owner_token`)；换设备或清数据后只要原房间
  非空就只是成员；房间内所有人都退出后房间密码与房主凭据会被清除, 新设备需重新输入服务器密码创建房间。服务端重启后房间密码与房主关系清空。
- 踢人仅把成员移出当前房间并断开连接, 不封禁；对方知道房间密码仍可重新加入（房主可改密阻止）。
- 服务器密码默认 `<通过环境变量 CHAT_PASSWORD 设置>`(可用 `CHAT_PASSWORD` 覆盖), 网页端会通过弹层提示用户输入, 仅用于创建新房间, 加入已有房间不需要。
- 客户端 v1.7.1 基于本地 1.4.1 源码重建并补齐创建密码弹框/移出成员/改密/清空清密码, 网络接收超时压到 2 秒;
  启动完成/退出语音/退出房间后回收工作集与空闲堆页(不改变功能, 语音期间不调用)。
- 安装向导为单文件未签名 exe 且经 UPX 压缩, 首次运行可能触发 Windows SmartScreen「更多信息 → 仍要运行」或杀软启发式提示;
  如遇拦截请添加信任, 或从 `installer/native_setup.c` 重新编译未压缩版本。
- 安装向导不再显示版本号副标题(按用户要求去掉), 窗口中只保留「安装 轻量聊天室 / 安装目录 / 状态 / 开始安装」。
- 安装向导为**离线安装**: 客户端已用 UPX 压缩内嵌(312KB), 不联网; 代价是安装向导从 7KB 增至约 313KB(客户端压缩后的物理下限附近)。装出的客户端同样经 UPX 压缩, 如遇杀软误报可添加信任。
- 安装向导已按用户要求精简为「只装到指定目录」: 不创建桌面/开始菜单快捷方式, 也不自动启动客户端; 需要快捷方式可手动创建。
- C++ 服务端与 Python 版一样把房间密码/房主 token 放在进程内存中, 重启后清空; 旧桌面客户端兼容策略一致。
- `server.py` 仍保留作对照/回退, 两者协议一致; 线上只需运行其中一个。

## 文件说明

- `server.py` 服务端(单端口,页面+聊天通道一体,纯转发不落库,不做 DSP)
- `index.html` 浏览器聊天页面(原生 JS,无框架)
- `native_client.py` 原生极轻量客户端(tkinter + websockets + sounddevice,含"检查更新")
- `updater_core.py` 在线更新核心(版本比较/分块下载/SHA256 校验/备份替换重启,纯标准库)
- `update_helper.py` 一次性更新器(打包为 `更新器.exe`,给不带更新功能的老版本用)
- `make_update.py` 发布脚本:生成 `update/version.json` 与安装包清单
- `updatetest.py` 在线更新的自动化测试
- `../部署包/update/` 客户端新版本发布目录(version.json + 安装包)
- `requirements.txt` 服务端唯一依赖:aiohttp(HTTP 页面、安装包流式下载与 WebSocket 同端口复用)
- `requirements-client.txt` 原生客户端依赖:websockets + sounddevice
- `server_native.cpp` 原生 C++ 服务端(零第三方依赖, 单线程 poll, 协议与 server.py 一致)
- `build_server.sh` 构建 C++ 服务端(Linux 静态版 / `win` 参数为 Windows 测试版)
- `native-server/server_native.exe` C++ 服务端 Windows 测试构建; `native-server/server_native_linux` 为 Linux 部署构建(由脚本生成)
- `entrypoint_native.sh` / `keepalive_native.sh` 原生服务端的启动与自愈守护脚本
- `installer/native_setup.c` 离线 Windows 安装向导源码(纯 C + Win32 API, 无 CRT, 内嵌 UPX 客户端, 无网络调用, 支持 `--silent`)
- `installer/build_installer_native.sh` 安装向导构建脚本(客户端 UPX `--lzma` + 生成 `meta_gen.h` + MinGW GCC `-Os` 编译 + 安装向导本体 UPX)
- `installer/dist/轻量聊天室安装向导.exe` 离线安装向导成品(324,096B / 约 316.5KB, v1.7.4, 内嵌客户端 v1.7.4, 随 `update/` 发布)
- `client/native_client.cpp` 桌面客户端 v1.7.4 源码(托盘后台运行/8~24kbps 自适应码率+设置窗口手动调节/本地皮肤/设备工作线程打开+超时+IMM 热插拔监听/设备名重定位/设备选择与语音中热切换修复/下载限流配置字段/创建密码弹框/房主改密/移出成员/房间清空清密码/空闲工作集回收), `client/voice_quality.h` 0~48kbps 可调范围自适应码率纯逻辑, `client/voice_dsp.h` 高通/频谱降噪/AGC/回声消除纯逻辑, `client/build.sh` 构建脚本(构建后自动 UPX --lzma 压缩)
- `deploy.sh` 上传 Python 服务端/index.html/update 到 DevBox 并重启(回退方案)
- `deploy_native.sh` 上传并编译 C++ 服务端, `--switch` 切换 keepalive 到原生二进制
- `tests/test_server.py` 服务端集成测试(房间权限/兼容/下载白名单, 可用 TEST_SERVER_BIN 指定 C++ 版)
- `tests/test_audio_native.py` C++ 服务端音频中继(Opus/PCM/JSON 兼容)、NACK 重传缓存与 Range 下载测试
- `tests/test_server_compare.py` Python 版与 C++ 版服务端响应逐字段对比
- `tests/test_online.py` 公网线上一键冒烟(HTTPS/WSS, 默认测 <线上地址>)
- `tests/test_native_installer.py` 离线安装向导测试(内嵌客户端原样写出与 SHA-256/静默安装/覆盖保护/图形流程/完成按钮可点击/无副标题/截图)
- `tests/test_native_client.py` 客户端真实窗口自动化(创建弹服务器密码框/错误被拒/正确建房 + 移出成员 + 清空后重建); `tests/test_client_devices.py` 设备下拉/语音中热切换/快速切换无卡死回归
- `tests/test_client_skin.py` 客户端本地皮肤测试(无皮肤/无效皮肤回退默认、light/dark 皮肤 owner-draw 按钮、背景与主按钮像素校验)
- `tests/test_client_bitrate_ui.py` 客户端「设置」窗口码率控件测试(自动 20.0 起步、输入 12.5/非法 99 回退、自动开关、滑块 15.5、配置持久化)
- `tests/test_client_settings.py` 客户端「设置」窗口全项测试(默认 0~48/各开关默认关、范围 8~32、手动滑块与超界夹紧、NACK/AEC/高通/FEC/抖动/降噪/VAD/AGC 修改并持久化)
- `tests/test_voice_quality.cpp` / `tests/test_voice_dsp.cpp` 码率范围与通话 DSP 单测(80Hz 高通/频谱降噪/AGC/回声消除), 由 `tests/test_voice_quality.py` 编译运行并做源码标记断言
- `tests/test_web_settings.py` 网页端设置弹层 Chrome 无头测试(默认值/码率范围与手动/全部开关滑杆/localStorage 持久化/网页端 NACK 重排与超时)
- `tests/test_mic_helpers.js` 网页麦克风兼容层与 8k 重采样纯函数测试
- `tests/test_browser.py` Chrome 无头端到端测试(房主建密/改密/语音假麦克风加入/下载入口, 支持 TEST_SERVER_BIN)
- `Dockerfile` Sealos/云平台部署用(多阶段构建 C++ 原生服务端)
- `pwtest.py` / `voicetest.py` / `audiotest.py` 自动化测试(口令校验、语音名单与信令兼容、音频帧透明中继)
- `%APPDATA%\LightChatroom\native_client_config.json` 原生客户端本机配置(口令首次验证通过后记住; 旧版 exe 同目录配置首次启动自动迁移, 更新不丢)
- `chat_history_*.jsonl` 原生客户端本机聊天记录(exe 同目录,按房间分文件)
- `../原生客户端exe/dist/轻量聊天室.exe` v1.2.1 桌面客户端("检查更新"+成员音量+Tcl/Tk 自愈)
- `../原生客户端exe/dist/轻量聊天室.exe.bak` 升级前的 v1.2.0 备份,可回滚
- `../原生客户端exe/dist/轻量聊天室.exe.bak-v1.1.0` / `.bak-v1.0` 更早版本备份(版本链)
- `../原生客户端exe/dist/更新器.exe` 给更早的 v1.0 用户用的一次性更新器
- `../原生客户端exe/dist_v1.3/轻量聊天室.exe` 当前 v1.3.0 发布源(与 update/ 内安装包硬链接)
- `../原生客户端exe/dist_v1.2.1/轻量聊天室.exe` 上一版 v1.2.1 发布源
- `../原生客户端exe/dist_v1.2/轻量聊天室.exe` / `dist_v1.1/` 更早版本发布源
- `../前端exe/` 旧 pywebview 桌面客户端(内存较高,本轮整理已删除)

## 运行参数与安全建议

- `CHAT_PASSWORD`:已取消校验, 可省略(仅保留变量兼容旧启动脚本)
- `PORT`:监听端口(默认 8000)
- `MAX_CLIENTS`:最大同时在线连接数(默认 300)
- `AUDIO_QUEUE_MS`:单连接音频发送队列上限,按音频时长计(默认 160ms)
- `ALLOWED_ORIGINS`:额外允许的跨源 Origin,逗号分隔(浏览器同源默认放行,桌面端无 Origin 放行)
- 房间密码失败按 IP 限流(60 秒 10 次),聊天与音频帧按连接令牌桶限流
  (音频按"每秒音频毫秒数"计费,与帧长无关);空房间自动回收并清除该房间密码与房主凭据
- 安装包通过流式响应下发并支持 `Range` 断点续传,下载时不再整包读入内存,
  128MB 小规格实例也可稳定提供 29MB 客户端下载
