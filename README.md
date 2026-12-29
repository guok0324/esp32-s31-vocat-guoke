<div align="center">

# 🐱 ESP32-S31 喵伴 · AI 桌面萌宠伙伴 (`esp32-s31-vocat-guoke`)

**一只拥有 1.85 英寸 360×360 圆形触屏的 ESP32-S31 AI 桌面萌宠。**<br>
**语音对话小智 · 扫码听网易云 · 实时监控与视频通话 · 6 款圆屏游戏盒 · 跨端手绘涂鸦信。**

<p>
  <a href="https://vocat.yqreal.top/console?tab=firmware"><img src="https://img.shields.io/badge/🔥_网页_USB_一键刷机-vocat.yqreal.top-0071E3?style=for-the-badge" alt="网页 USB 一键刷机" /></a>
  <a href="https://github.com/guok0324/esp32-s31-vocat-guoke/releases/latest"><img src="https://img.shields.io/badge/Latest_Firmware-v4.5.3_Stable-16A34A?style=for-the-badge" alt="最新固件 v4.5.3 Stable" /></a>
</p>

[![Chip](https://img.shields.io/badge/Chip-ESP32--S31-E7352C?style=flat-square&logo=espressif&logoColor=white)](https://www.espressif.com/)
[![Display](https://img.shields.io/badge/Display-360%C3%97360%20Round%20Touch-21C65A?style=flat-square)](#-硬件规格与分区布局)
[![Cloud](https://img.shields.io/badge/Cloud%20Console-vocat.yqreal.top-0D9488?style=flat-square)](https://vocat.yqreal.top)
[![License](https://img.shields.io/badge/License-PolyForm%20Noncommercial%201.0.0-FF5500?style=flat-square)](LICENSE)

[**🚀 固件安装（网页 USB 刷机）**](#-固件安装推荐网页-usb-一键刷机) · [✨ 界面与新特性](#-v453-新特性与圆屏界面展示) · [🎯 功能总览](#-功能总览) · [🧭 首次配网与绑定](#-首次开机配网云端绑定与小智接入) · [💻 源码编译](#-源码编译开发者进阶) · [📜 4.5.3 更新日志](docs/RELEASE_4.5.3.md)

<br>
<img src="docs/images/vocat-hero.jpg" width="340" alt="ESP32-S31 喵伴实物展示：白色猫耳机身、顶部摄像头与 1.85 寸圆形触屏" />

</div>

---

## 🚀 固件安装（推荐：网页 USB 一键刷机）

> [!TIP]
> **最简单、最安全的安装方式 —— 直接用浏览器 USB 烧录！**
> 无需安装 Python、esptool 或串口驱动，插上 Type-C 数据线即可在电脑浏览器（Chrome / Edge）一键刷入最新 **VoCat OS v4.5.3 Stable**，网页会自动识别 ESP32-S31 芯片、校验分区布局并核对 SHA-256。
>
> 👉 **立即前往网页 USB 刷机：[https://vocat.yqreal.top/console?tab=firmware](https://vocat.yqreal.top/console?tab=firmware)**（也可先看[分步图文指南](https://vocat.yqreal.top/guide)）

![VoCat 网页 USB 一键刷机界面示意](docs/images/vocat-web-flash.png)

### 四步完成网页 USB 刷机

1. **连接硬件**：用支持**数据传输**的 Type-C 数据线将 ESP32-S31 喵伴接入电脑（纯充电线无法识别串口）。建议提前插入格式化为 **FAT32** 的 MicroSD 卡。
2. **打开刷机页**：用桌面版 **Chrome** 或 **Edge** 访问 👉 **[https://vocat.yqreal.top](https://vocat.yqreal.top)**，点击「进入云端控制台」并完成快速注册/登录（无需邮箱与手机号），在左侧菜单进入 **「更新与刷机」**。
3. **选好刷机包**：对照下表选择 **`v4.5.3 Stable`** 的 `full.bin`（新板开荒 / 完整恢复）或 `app.bin`（已扩容设备保留配置升级），也可拖入从 GitHub Releases 下载的本地 `.bin` 文件。
4. **一键写入**：点击 **「连接 USB 并开始刷写」**，在浏览器弹窗选择对应串口（Windows 通常为 `USB JTAG/serial debug unit (COMx)`）。进度到 `100%` 并显示校验通过后，保持供电等待设备自动重启即可。

> [!NOTE]
> **浏览器提示连接串口失败？**
> 按住主板上的 `BOOT` 按键不放 → 短按一下 `RST` 复位键 → 松开 `BOOT` 键手动进入下载模式，再重新点击「连接 USB 并开始刷写」。

### 选择刷机包（重要：先核对分区布局）

| 设备状态 | 推荐刷机包 | 写入地址 | 说明 |
| :--- | :--- | :---: | :--- |
| **全新空白主板**，或已扩容且需要完整恢复出厂的设备 | **`v4.5.3 full.bin`**（完整出厂包，15.79 MB） | `0x0` | 包含 Bootloader、扩容分区表、WakeNet9 唤醒词、Recovery、动态表情与主程序；**会清空 NVS 设置**。 |
| **已安装 4.3.1 及以上扩容布局**的设备（日常升级） | **`v4.5.3 app.bin`**（主程序包，11.60 MB）或**插卡无线 OTA** | `0x70000` | 仅更新主程序，**完整保留 Wi-Fi、云端绑定、API Key 与个人设置**。 |
| **4.3.1 之前的旧分区布局**（11 MiB 旧槽） | 先安装 **`v4.3.1` 扩容桥接版**，再升 `v4.5.3` | 网页自动引导 | 全程保持 USB 连接，重启联网确认扩容完成后再升级 v4.5.3，**切勿跳过 4.3.1 直接写高版本**。 |

<details>
<summary><strong>进阶：从 GitHub Releases 下载并用命令行 esptool 离线刷写</strong></summary>

若不方便使用在线刷机，可从本仓库 [GitHub Releases (`v4.5.3`)](https://github.com/guok0324/esp32-s31-vocat-guoke/releases/latest) 下载固件包后使用 `esptool` 刷写（将 `COM20` 替换为实际串口号）：

- **空白主板 / 完整恢复（`full.bin` @ `0x0`，SHA-256 `1c8c72dc74e0…1b1007056de`）**：
  ```bash
  python -m esptool --chip esp32s31 -p COM20 -b 460800 --before default-reset --after hard-reset --no-stub write-flash --flash-mode dio --flash-size 16MB --flash-freq 80m 0x0 vocat-s31-v4.5.3-full.bin
  ```
- **已扩容设备升级主程序（`app.bin` @ `0x70000`，保留设置，SHA-256 `1dd14ad88676…0ffa9e66d80ed086`）**：
  ```bash
  python -m esptool --chip esp32s31 -p COM20 -b 460800 --before default-reset --after hard-reset --no-stub write-flash --flash-mode dio --flash-size 16MB --flash-freq 80m 0x70000 vocat-s31-v4.5.3-app.bin
  ```

</details>

---

## ✨ v4.5.3 新特性与圆屏界面展示

### 本版核心亮点（VoCat OS 4.5.3 Stable）
- **唤醒词无线更换零崩溃**：重写 `model` 分区尾扇区优先原子写入 + 开机完整性校验，彻底修复更换自定义唤醒词时的异常重启。
- **二级分级设置 & 专属矢量图标**：主设置页整合为「配网与局域网 / 声音与音乐 / 语音与唤醒 / 显示与外观」四大分组，全面替换重复图标。
- **三档唤醒灵敏度 + 防破音 DSP**：支持标准（`0.63`，默认）/ 高（`0.58`）/ 超高（`0.55`）灵敏度；内置 180 Hz 高通 + 柔拐点限幅防破音算法，并支持播歌时双击摸头快速唤醒小智。
- **智能自动息屏省电**：支持常亮 / 30 秒 / 1 分钟 / 3 分钟 / 5 分钟与「充电时常亮」，后台播歌可息屏，触屏 / 语音 / 闹钟即时亮屏。
- **全能桌面伙伴体验**：集成网易云扫码听歌、语音拍照录像（说“拍照/录像”3 秒倒计时）、实时监控与双向音视频通话、6 款圆屏小游戏 + 全网最佳榜、双向手绘涂鸦信箱。

![VoCat OS v4.5.3 360x360 圆屏全套核心界面一览](docs/images/vocat-screens-v453.png)

### 三套可热切换视觉主题

可在喵伴 **「设置 → 显示与外观 → 主题风格」**、局域网控制台或云端网页随时热切换，立即生效并持久保存。[打开交互圆屏模拟器](docs/ui_simulator_v4.html)

![三套 RGB565 原生星环主题展示](docs/images/vocat-themes-v453.png)

---

## 🎯 功能总览

从表情首页 **左滑** 打开应用桌面；使用手机或电脑管理时，登录 [VoCat 云端控制台](https://vocat.yqreal.top/console) 即可一站式操作。

| 想做什么 | 在喵伴圆屏上 | 在手机 / 电脑控制台上 |
| :--- | :--- | :--- |
| **和小智 AI 对话** | 语音唤醒（3 档灵敏度可选）对话、查天气、点歌、设闹钟、拍照识图、控制设置；顶部绿灯实时指示聆听状态。 | [设备总览](https://vocat.yqreal.top/console?tab=overview)查看绑定状态；[唤醒词](https://vocat.yqreal.top/console?tab=wakeword)无线更换离线唤醒词。 |
| **听网易云歌单** | 打开「网易云」扫码登录，畅听「我喜欢」「每日推荐」「我的歌单」，支持下载到 SD 卡离线播。 | [网易云音乐](https://vocat.yqreal.top/console?tab=netease)管理登录状态与歌单同步。 |
| **本地 / 在线 / 蓝牙音箱** | 打开「音乐」播 SD 卡歌曲或在线搜歌；蓝牙音箱模式支持播控；开启「喇叭防破音」与双击摸头唤醒。 | [音乐与闹钟](https://vocat.yqreal.top/console?tab=music)远程播控；[外观与密钥](https://vocat.yqreal.top/console?tab=theme)配置音源与默认音乐播放器。 |
| **看天气 & 定时提醒** | 「天气」上滑切换实况 / 逐小时 / 逐天 / 空气指数，点城市名切换；闹钟、秒表、计时器、番茄钟独立入口。 | [天气与城市](https://vocat.yqreal.top/console?tab=weather)管理多城市；[通知推送](https://vocat.yqreal.top/console?tab=notify)发送提醒到手表。 |
| **拍照、录像与语音快门** | 打开「相机」滑动变焦拍摄，可开启语音快门（说“拍照/录像”3 秒倒计时）；无卡可暂存 3 张照片，录像需插 FAT32 SD 卡。 | [云端相册](https://vocat.yqreal.top/console?tab=album)远程浏览与导出原片/兼容版视频；[文件管理](https://vocat.yqreal.top/console?tab=files)整理 SD 卡。 |
| **远程监控 & 音视频通话** | 在「设置 → 远程监控」授权后方可查看；语音/视频来电需在手表端手动接听，支持通话中滑条调音量。 | [实时监控](https://vocat.yqreal.top/console?tab=camera)支持 5–18 FPS / 缩放 / 双向对讲；[语音与视频通话](https://vocat.yqreal.top/console?tab=call)一键呼叫。 |
| **玩圆屏游戏盒** | 「游戏盒」内置 2048、见缝插针、贪吃蛇、极速反应、舒尔特（3×3 / 4×4）、幸运转盘，含本机与全网最佳记录。 | [游戏盒](https://vocat.yqreal.top/console?tab=gamebox)查看全网榜单、自定义幸运转盘选项（亦可用小智语音生成）。 |
| **跨端手绘涂鸦信** | 打开「信箱」逐笔重现云端手绘涂鸦，也能亲手画一封霓虹涂鸦回信发送到网页端。 | [涂鸦信](https://vocat.yqreal.top/console?tab=doodle)绘制预览、发送到手表、实时弹窗提醒与回放。 |
| **局域网高速管理** | 「设置 → 配网与局域网 → 局域网管理」查看局域网地址与一次性 6 位配对码。 | 同 Wi-Fi 下高速预览相机、批量上传歌曲、导出原片录像，无需经由云端中转。 |
| **系统更新 & USB 传文件** | 「设置 → 系统更新」一键无线 OTA（需插 SD 卡）；开机自动检查更新并支持云端实时推送检测。 | [更新与刷机](https://vocat.yqreal.top/console?tab=firmware)浏览器 USB 刷机 / 切换渠道；[USB 文件传输](https://vocat.yqreal.top/console?tab=usb_files)浏览器直传 SD 卡。 |

[嘉立创开源硬件复刻](https://oshwhub.com/esp-college/project_fqjutmff) · [VoCat 云端总控台](https://vocat.yqreal.top/console)

---

## 🧭 首次开机配网、云端绑定与小智接入

### 第一步：连接 Wi-Fi
开机动画结束后，未配网的喵伴会进入「连接 Wi-Fi」引导页：
1. **手机扫码配网（推荐）**：点击「二维码配网」，用手机扫描圆屏二维码加入热点 **`ESP-VoCat-S31`**（密码 `88888888`），在弹出的配网页选择家庭 2.4 GHz Wi-Fi 并输入密码；若未自动弹出，用浏览器打开 `http://192.168.4.1/`。
2. **手表端直连**：点击「输入 Wi-Fi 密码」，在圆屏直接选择家庭 Wi-Fi 并输入密码。

后续换网请前往 **设置 → 配网与局域网 → Wi-Fi / 二维码配网**。

### 第二步：绑定到 VoCat 云端控制台（实体确认）
1. 圆屏显示「绑定云端总控」与设备号（格式 `VC-XXXX-XXXX-XXXX`）。
2. 登录 [VoCat 控制台](https://vocat.yqreal.top/console)，点击 **「＋绑定」**，输入设备号与自定义昵称并发送绑定请求。
3. 核对网页与圆屏同步显示的 **4 位核对码** 一致后，在圆屏点击 **「确认绑定」** 即可完成安全绑定（也可先点「暂不绑定」，后续从「设置 → 云端绑定」补绑）。

### 第三步：绑定小智 AI 并开始语音对话
1. 云端绑定完成后，圆屏展示 **6 位小智绑定码**（含前导零）。
2. 打开 [小智控制台](https://xiaozhi.me/console/agents) →「智能体 → 添加设备」，输入 6 位绑定码。
3. 等待圆屏提示「小智已绑定」后回到表情首页，直接呼唤唤醒词即可对话！

### 附：通过 USB 传输 SD 卡文件（浏览器或 Python CLI）
- **浏览器直传（推荐）**：Type-C 连接电脑后打开 [USB 文件传输](https://vocat.yqreal.top/console?tab=usb_files)，选择串口即可直接浏览、上传、下载 SD 卡文件。
- **Python 命令行**：
  ```powershell
  python -m pip install pyserial
  python tools/vocat_usb_files.py --port COM20 list /sdcard/music
  python tools/vocat_usb_files.py --port COM20 put /sdcard/music 'D:\Music\01.mp3' 'D:\Music\02.mp3'
  python tools/vocat_usb_files.py --port COM20 get /sdcard/music/01.mp3
  ```

---

## 🔑 API Key 配置指南（彩云天气 + 普通在线音乐）

> 蓝牙音箱、SD 卡本地音乐与**网易云扫码听歌**均**无需**填写下方密钥。固件不内置个人密钥，在云端或局域网页面保存后会自动加密同步至设备。

1. **彩云天气 API Token（天气实况、逐小时与多天预报）**
   - 前往 [彩云科技开放平台](https://platform.caiyunapp.com/) 创建支持天气 API v2.6 的应用并复制 `API Token`。
   - 在云端 **「外观与密钥 → 服务 API 密钥」** 填入保存，再到 **「天气与城市」** 添加所在城市。
2. **在线音乐 API Key（普通「音乐」应用在线搜歌）**
   - 前往 [jkapi.com](https://jkapi.com) 获取音乐搜索解析接口（默认 `https://jkapi.com/api/music`）的 `API Key`。
   - 在云端 **「外观与密钥」** 填入并选择在线来源 `wy` / `qq` 后保存。

---

## 🌐 云端总控、远程监控、局域网管理与无线 OTA

| 入口 | 访问方式 | 核心优势 |
| :--- | :--- | :--- |
| **云端远程控制台** | **[https://vocat.yqreal.top/console](https://vocat.yqreal.top/console)** | 跨网控制、实时状态、主题/密钥同步、网易云、涂鸦信、游戏盒、实时监控、双向音视频通话、相册与 OTA |
| **局域网高速控制台** | `http://<手表局域网IP>`（见「设置 → 配网与局域网」） | 同 Wi-Fi 下高帧率相机预览、快速上传音乐/文件、下载原片录像，纯内网直连 |

- **隐私与权限**：远程监控须在手表「设置 → 远程监控」手动授权，仅当前绑定主人可查看，查看时手表实时提示并可随时下拉暂停；语音/视频来电需在圆屏手动接听。
- **无线 OTA 升级**：插好 FAT32 MicroSD 卡并保持供电，在手表「设置 → 系统更新」点击「下载并更新」，支持后台下载与断点续传，SHA-256 校验通过后由用户手动确认重启进入 Recovery 刷写（刷写时熄屏，切勿断电或拔卡）。

---

## 🧭 圆屏手势交互矩阵

| 起点页面 | 手势方向 | 触发动作 |
| :--- | :---: | :--- |
| **表情首页（Emote）** | `↑` 上滑 | 打开 **控制中心**（电量环 / Wi-Fi / 蓝牙 / 静音 / 天气 / 设置 / 亮度音量） |
| **表情首页（Emote）** | `↓` 下滑 | 打开 **通知中心**（音乐控制卡 + 系统更新 / 提醒通知列表） |
| **表情首页（Emote）** | `→` 右滑 | 进入 **负一屏**（彩云天气卡 + 闹钟 / 音乐 / 系统信息卡片） |
| **表情首页（Emote）** | `←` 左滑 | 打开 **应用桌面**（上下滑动选择全部应用） |
| **播放音乐时** | 双击头顶触摸区 | 立即暂停音乐并唤醒小智对话（可在「设置 → 语音与唤醒」开关） |
| **音乐播放器** | `←` 左滑 | 打开「音量 / 搜歌 / 歌单」面板，右滑返回 |
| **天气页面** | `↑` 上滑 / `↓` 下滑 / `→` 右滑 | 上下滑切换实况 / 逐小时 / 逐天 / 空气指数；右滑返回实况，再右滑退出 |
| **多数子页面** | `→` 左边缘右滑 | 返回上一级（画板与部分游戏请使用屏幕左上角返回按钮） |

---

## ⚠️ 常见问题与注意事项

1. **首次开荒必须刷 `full.bin`（`0x0`）**：空白主板不可只刷 `app.bin`，否则缺少分区表与动态表情资产无法开机。
2. **MicroSD 卡请格式化为 FAT32**：无线 OTA、相机录像、本地音乐与网易云缓存均依赖 FAT32 格式 MicroSD 卡；无卡时仍可正常开机、配网、对话、蓝牙、在线听歌及暂存最多 3 张照片。
3. **升级不会清空个人设置**：已扩容设备通过无线 OTA 或网页 USB 仅刷写 `app.bin`（`0x70000`）不会擦除 `nvs` 分区；仅整片擦除或重刷 `full.bin` 会清空本地配置。
4. **换绑 / 转让设备**：原账号在控制台解绑或在手表「设置 → 云端绑定」发起解绑，关闭远程监控并取出个人 SD 卡后再交接。

---

## 🛠 硬件规格与分区布局

### 目标硬件（VoCat ESP32-S31）
| 模块 | 规格与主要引脚 |
| :--- | :--- |
| **主控 SoC** | ESP32-S31（双核 RISC-V，16 MB Flash + 200 MHz 外置 PSRAM） |
| **显示屏** | 1.85 寸 360×360 圆形 QSPI LCD（ST77916，RGB565，SPI2 48 MHz：CLK 39 / D0–D3 38,44,37,45 / CS 43 / DC 40 / RST 60 / PWR 9；背光 PWM GPIO46） |
| **触控 & 电量计** | I²C0（SDA GPIO1 / SCL GPIO0）：CST816S 触控（`0x15`，INT GPIO42）+ BQ27220 电量计（`0x55`） |
| **音频与指示灯** | ES8389 Codec（`0x10`，I²S0 BCLK 16 / WS 18 / DOUT 35 / DIN 19，PWR 17）+ NS4150 功放（GPIO2）+ 顶部绿色状态 LED + 蓝牙 A2DP |
| **摄像头** | SC101IOT DVP 摄像头（XCLK 52 / PCLK 51 / VSYNC 8 / DE 53 / D0–D7 57,49,50,48,56,55,54,47 / PWR 10） |
| **外部存储** | MicroSD 卡槽（SDMMC 1-bit，最高 40 MHz：CLK 24 / CMD 25 / DAT0 20，挂载 `/sdcard`） |

### 16 MB 扩容分区表（`partitions_16m_expanded.csv`）
| 分区名 | 类型 | 偏移 | 大小 | 用途说明 |
| :--- | :--- | :---: | ---: | :--- |
| `nvs` | `data/nvs` | `0x9000` | `24 KiB` | Wi-Fi、API Key、主题与设置（`app.bin` 升级不覆盖） |
| `phy_init` | `data/phy` | `0xf000` | `4 KB` | RF 校准参数 |
| `otadata` | `data/ota` | `0x10000` | `8 KB` | OTA 启动槽位状态 |
| `model` | `data/littlefs` | `0x12000` | `376 KB` | WakeNet9 离线唤醒词模型 |
| `ota_0` | `app/ota_0` | `0x70000` | `11.75 MiB` | Watch OS 主程序固件区 |
| `factory` | `app/factory` | `0xC30000` | `512 KiB` | Recovery 熄屏 OTA 升级器 |
| `littlefs_data` | `data/littlefs` | `0xCB0000` | `500 KB` | 内置提示音与基础资源 |
| `anim_icon` | `data/littlefs` | `0xD2D000` | `2880 KB` | 360×360 动态表情资产 |

---

## 💻 源码编译（开发者进阶）

### 仓库结构
```text
esp32-s31-vocat-guoke/
├── README.md                                  # 项目说明、网页 USB 安装与开发指南
├── LICENSE / NOTICE                           # PolyForm Noncommercial 1.0.0 与上游声明
├── gen_fonts.py                               # 中文字库扫描与生成脚本（lv_font_conv）
├── tools/build_release_bins.py                # 打包 app.bin 与 16MB 合并 full.bin 并校验 SHA-256
├── docs/                                      # v4.5.3 更新说明、设计规范、1:1 HTML 模拟器与配图
├── patches/                                   # ESP-IDF 与 managed_components 可复现补丁
└── brookesia-s31/                             # 基于 ESP-Brookesia 的定制固件源码
    ├── hal/ / gui/ / service/                 # 板级 HAL、LVGL 桥接、音频/视频/蓝牙/表情服务
    └── examples/agent/
        ├── ota_loader/                        # 熄屏 Recovery OTA 升级器
        └── chatbot/                           # Watch OS v4.5.3 主固件工程
```

### 编译命令

使用支持 `esp32s31` 的 **ESP-IDF 6.1**（已验证基线 `fff9895c82d7` 并应用 [patches/esp-idf-s31.patch](patches/esp-idf-s31.patch)），激活 ESP-IDF 环境后运行：

```bash
git clone https://github.com/guok0324/esp32-s31-vocat-guoke.git
cd esp32-s31-vocat-guoke

(
    set -e
    project=brookesia-s31/examples/agent/chatbot
    (cd "$project" && idf.py --preview reconfigure)
    for patch in managed-s31 esp-codec-audio-fixes esp8389-vocat-clock http-prebuffer \
        av-processor-feeder-48k av-processor-seek asp-file-prefetch vocat-453-wake-audio-mcp; do
        file="patches/$patch.patch"
        if git apply --reverse --check --ignore-space-change --directory="$project" "$file" 2>/dev/null; then
            continue
        fi
        git apply --ignore-space-change --directory="$project" "$file"
    done
    (cd "$project" && idf.py --preview build)
    (cd brookesia-s31/examples/agent/ota_loader && idf.py --preview build)
    python tools/build_release_bins.py
)
```

打包完成后可在 `release/` 目录取得 `vocat-s31-v<版本>-app.bin` 与 `vocat-s31-v<版本>-full.bin`，核对 SHA-256 后按上文[选择刷机包](#选择刷机包重要先核对分区布局)进行刷写。

---

## 📜 许可协议与非商用声明

- **本项目原创代码、UI 设计、模拟器与文档**：采用 **[PolyForm Noncommercial License 1.0.0](LICENSE)** 协议开源。
  - ✅ **允许**：个人学习、DIY 制作、非商业研究、个人非盈利二次开发与分享（须保留原作者署名与本协议）。
  - ❌ **禁止**：任何形式的商业用途，包括但不限于预装销售硬件、付费固件/付费课程打包、商业产品集成、企业内部商业部署或商业服务提供。如有商业合作或授权需求，请联系仓库作者获取书面授权。
- **上游与第三方组件声明**：本仓库基于 Espressif Systems 的 `ESP-Brookesia`（**Apache License 2.0**，详见 [`brookesia-s31/license.txt`](brookesia-s31/license.txt)）及 ESP-IDF 生态组件开发，完整版权与许可归属请查阅 [`NOTICE`](NOTICE)。
