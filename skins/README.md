# 本地皮肤 `skins/`（Tidewater · 暮潮 / 晨潮）

这里放**随仓库分发的皮肤母本**。皮肤只在本机生效、不联网、不上传；客户端只读
`%APPDATA%\LightChatroom\skins\`，所以仓库里的这两份是"源"，装机时要复制过去。

```
skins/
  README.md
  tidewater/        暮潮 · 深色（默认）   skin.json + dusk.jpg
  tidewater-dawn/   晨潮 · 浅色           skin.json + dawn.jpg
```

## 两套皮肤

| 目录名 | 中文名 | `theme` | 壁纸 | 说明 |
|---|---|---|---|---|
| `tidewater` | 暮潮 | `dark` | `dusk.jpg` | 深青水面 + 两盏暖灯（主按钮金） |
| `tidewater-dawn` | 晨潮 | `light` | `dawn.jpg` | 浅青纸面 + 青铜主按钮 |

两份 `skin.json` 的 `light{}` / `dark{}` 配色**逐字相同**（各 16 键），只差
`name` / `theme` / `wallpaper` 三处——所以 `active.txt` 里写哪个名字都不会串色。

字体 `Microsoft YaHei UI` / 字号 `10` / 圆角 `radius 19`
（38–40px 高按钮正好成胶囊，51px 通栏按钮为 19px 圆角；不要 ≥24，GDI 圆角超半径不稳）。

## 安装与切换

1. 复制到本机皮肤目录（已存在则覆盖同名文件夹）：

   ```bat
   xcopy /E /I /Y skins\tidewater      "%APPDATA%\LightChatroom\skins\tidewater"
   xcopy /E /I /Y skins\tidewater-dawn "%APPDATA%\LightChatroom\skins\tidewater-dawn"
   ```

2. 编辑 `%APPDATA%\LightChatroom\skins\active.txt`，**第一行**写皮肤目录名，保存后重启客户端：

   ```
   tidewater          ← 暮潮（深色，默认）
   tidewater-dawn     ← 晨潮（浅色）
   ```

## 防误用（重要，必读）

**Tidewater 两套皮肤只有一种切换写法：改 `active.txt` 第一行的目录名
（`tidewater` ↔ `tidewater-dawn`）。**

- ❌ **不要**写 `tidewater:light`、`tidewater-dawn:dark` 这类**冒号后缀**；
- ❌ **不要**用第二行写主题（`tidewater` + 第二行 `light`）；
- ❌ **不要**写 `tidewater:dusk` / `tidewater:day` 这类想当然的名字——引擎不认识，
  主题会被静默按 `light` 处理。

原因：`wallpaper` 是 `skin.json` 的**顶层单字段**，引擎只读一次顶层
（`json_find_field` 不递归），**一张皮肤只能配一张壁纸，不能按 light/dark 各给一张**。
而 `active.txt` 里的冒号后缀**只切换配色（light/dark 配色对象），不会切换皮肤目录、也不会换壁纸**。
所以 `tidewater:light` 会得到：

> 浅色配色 + `dusk.jpg`（深色壁纸）+ 系统白色标题栏 → 界面上一块块「亮补丁」错配。

这就是这套皮肤要拆成两个目录（`tidewater` 带 `dusk.jpg`、`tidewater-dawn` 带 `dawn.jpg`）的原因；
两份 `skin.json` 的 `light{}` / `dark{}` 配色逐字相同，所以按目录名切换永远不会串色。

> 引擎的 `名字:主题` 语法本身没取消，仓库里原有的 `web` 皮肤仍可用 `web:dark` 这类写法
> （`web` 没有壁纸，换主题不会错配）；只是 **Tidewater 不要用冒号写法**。

其它必须知道的引擎事实：

- 颜色字段只能写在 `light{}` / `dark{}` 里面：引擎在应用完主题对象后还会对**顶层**再扫
  一遍同名色键并覆盖，顶层写死的色会同时污染两套主题。
- 16 个色键两个主题都要写全；所有色值必须是 6 位**大写** `#RRGGBB`
  （引擎对 8 位色会丢前两位 alpha）。
- `border` 只作用于次按钮描边（输入框边框是系统画的，不吃这个值）；
  `text_muted` 实际只落在**禁用按钮**的文字上（所有标签走 `text`）；
  `danger` 只出现在「挂断」与弹窗里的「移出」确认键上（「退出房间」「移出成员」走 `btn_text`）。

## 无壁纸模式（纯色 / 省内存）

三种等效做法，任选其一，**都不需要第二份 json**：

- 删掉 `skin.json` 顶层的 `"wallpaper": "dusk.jpg",` 这一行（或把值改成 `""`）；
- 或删掉皮肤目录里的 `dusk.jpg` / `dawn.jpg`（`skin_load_wallpaper` 双失败 →
  `wallBmp` 为空，`skin_fill_bg` 只填 `bg`，无报错）；
- 或把 `wallpaper` 指向一个不存在的文件名（同上，静默退化）。

壁纸解码后常驻一张 960×720×4 ≈ **2.76 MB** 的位图（JPEG 文件本身约 52 KB）。
无壁纸时若想让消息区层次更明确，可把 `chat_bg` 微调一档
（深色 `#0C2126 → #0D2228`、浅色 `#F5F9F7 → #F4F8F6`），其余 14 个色值保持不变。

## 壁纸是怎么来的

`dusk.jpg` / `dawn.jpg` 由纯 Pillow（无 numpy）脚本确定性生成（固定随机种子，0.7–0.8 秒/张，
960×720，JPEG quality=92, subsampling=0, optimize=True）。配方（基底线性渐变 + 三层径向微光 +
±2 阶抖动）见设计文档 `E:/workbudy/语音/.workbuddy/design/skin-spec.md` §4.3 与
`.workbuddy/design/skin-preview/make_wall.py`。若要重新生成，改脚本里的 `S`（各层强度）即可，
**不要动半径/换色**；每次改完都要重新采样 6 个点确认标签区与 `bg` 的色差仍在阈值内（§4.4）。

## 文件

| 文件 | 大小 | sha256 |
|---|---|---|
| `tidewater/skin.json` | 1,018 B | `56a2bfaa7632a31507534962c320e986dedcd1fea0ba86b013e2c378e032b1e4` |
| `tidewater/dusk.jpg` | 53,248 B | `d817a3f043aa982fcb045a6281fb96eee5f516c307471753a38420806c4331fc` |
| `tidewater-dawn/skin.json` | 1,024 B | `a2f47123a8816c21c85e0a7ae881e8a8b3a27eb7c6c5aeaa7194fa6e12163af9` |
| `tidewater-dawn/dawn.jpg` | 52,367 B | `fb7e6bb298f9dd4f410b043014370e6c2c76d6e6cb8f23d5530159bfdd02f007` |

合计 107,657 B（限 400 KB）。
