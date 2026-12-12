<div align="center">

# 🐱 ESP32-S31 喵伴 · AI 桌面萌宠伙伴 (`esp32-s31-vocat-guoke`)

**基于 ESP32-S31 的 1.85 寸 360×360 圆屏 AI 桌面萌宠伙伴开源固件与云端协同平台**

[4.3.3 Stable 更新说明](docs/RELEASE_4.3.3.md) · 旧分区设备请先安装 4.3.1 扩容版。

[![Chip](https://img.shields.io/badge/Chip-ESP32--S31-E7352C?style=flat-square&logo=espressif&logoColor=white)](https://www.espressif.com/)
[![Firmware](https://img.shields.io/badge/VoCat-固件中心-0071E3?style=flat-square)](https://vocat.yqreal.top/console?tab=firmware)
[![Display](https://img.shields.io/badge/Display-360%C3%97360%20Round%20Touch-21C65A?style=flat-square)](#-硬件规格与分区布局)
[![Cloud](https://img.shields.io/badge/Cloud%20Console-vocat.yqreal.top-0D9488?style=flat-square)](https://vocat.yqreal.top)
[![License](https://img.shields.io/badge/License-PolyForm%20Noncommercial%201.0.0-FF5500?style=flat-square)](LICENSE)

[官网图文教程](https://vocat.yqreal.top/guide) · [界面展示](#-界面与主题展示) · [快速开荒](#-新手开荒全教程从空白主板到完整体验) · [云端监控与无线 OTA](#-云端总控远程监控与无线-ota) · [源码编译](#-源码编译开发者进阶)

</div>

---

## ✨ 界面与主题展示

桌面宠物的圆屏可以显示表情、音乐、天气和控制中心。以下是以喵伴实拍为模板的产品图，屏幕按 360 × 360 固件布局在模拟器中渲染。[圆屏模拟器](docs/ui_simulator_v4.html)

| 首次联网 | 音乐播放 | 控制中心 |
|---|---|---|
| ![首次开机配网示意](docs/images/vocat-setup.png) | ![音乐播放器示意](docs/images/vocat-music.png) | ![对称控制中心示意](docs/images/vocat-control.png) |

### 三套可热切换视觉主题

在喵伴的「设置 → 主题风格」、局域网管理页或云端控制台，可切换玄黑精密、星夜萌宠和瑞士极简。设置保存在设备上。

---

## 功能总览

| 功能 | 可以做什么 |
| :--- | :--- |
| **AI 语音与表情** | 用小智打开应用、调音量和亮度、切换蓝牙、查询设备与绑定状态。小智播报时可以用唤醒词打断，也可以在表情页长按头顶触摸区打断。平时的触摸会触发表情。 |
| **音乐** | 播放 MicroSD 歌曲、作为手机蓝牙音箱，或配置音乐服务后在线搜歌。语音点歌优先查找本地歌曲，确认播报结束后再播放。蓝牙播歌可在设备上暂停和切歌，手机负责拖动进度。 |
| **天气与提醒** | 查看彩云天气、切换预报城市，可用语音查询天气、设置闹钟或启动倒计时。云端通知支持离线投递。 |
| **相机、相册与文件** | 可让小智实拍或识图，完成后自动回到表情页继续对话。设备主人可浏览相册和实时画面。相册在云端按需缓存小图，原文件存于设备。 |
| **实时监控与通话** | 监控可开启双向对讲。独立语音或视频通话由喵伴上的接听界面确认。 |
| **局域网管理** | 同一网络下可通过浏览器管理设备。入口地址和配对码在「设置 → 局域网管理」。 |
| **云端管理** | 在浏览器绑定多台设备，使用「切换设备」查看所选设备的状态、控制主题与媒体。操作日志显示结果和详情，包括实时查看首帧、Wi-Fi 连接与固件启动。控制台切页和回到窗口后会刷新状态及固件列表。 |
| **固件更新** | 从手表或控制台发起无线 OTA，也可用浏览器通过 USB 刷写。空板使用出厂整包，已有系统可单独写入主程序。 |
| **使用反馈** | 登录官网控制台后可提交问题和截图，在「消息」查收管理员回复及处理结果。 |

固件中心显示稳定版和测试版当前可下载的固件。首次安装可以跟随图文教程完成联网和绑定。 [固件中心](https://vocat.yqreal.top/console?tab=firmware) · [嘉立创硬件复刻](https://oshwhub.com/esp-college/project_fqjutmff)

### 通过电脑 USB 管理 SD 卡

支持此功能的固件可使用原来的 Type‑C 数据口。插入 SD 卡并用数据线连接电脑，然后运行下列任一命令。工具会自动开启文件会话，退出或拔掉数据线后恢复串口日志。先关闭占用同一端口的串口监视器或网页刷机。用 Windows 时将 `COM20` 换成设备管理器显示的端口。

```powershell
python -m pip install pyserial
python tools/vocat_usb_files.py --port COM20 list /sdcard/music
python tools/vocat_usb_files.py --port COM20 put /sdcard/music 'D:\Music\01.mp3' 'D:\Music\02.mp3'
python tools/vocat_usb_files.py --port COM20 get /sdcard/music/01.mp3
```

USB 工具会校验完整文件，目标存在时保留原文件。局域网控制台的「SD 卡文件」同样支持多文件上传，并会在每个文件确认写入后刷新目录。

---

## 🧭 新手开荒全教程（从空白主板到完整体验）

也可以直接打开分步的[官网图文教程](https://vocat.yqreal.top/guide)。

如果你刚拿到一块全新的 **VoCat ESP32-S31** 开发板，准备一根支持数据传输的 Type-C 数据线、Chrome 或 Edge 浏览器，以及一部能连接 Wi-Fi 的手机。以下流程适用于 v4.0.10 起的固件。

### 第一步：准备硬件与 MicroSD 卡（强烈建议）
1. **Type-C 数据线**：务必使用能传数据的线（纯充电线电脑无法识别串口）。
2. **MicroSD（TF）卡**：格式化为 **FAT32** 插入手表卡槽。
   - 作用：存放照片/录像、本地 MP3 音乐，以及作为**无线 OTA 升级**的固件缓存盘。
   - 从 **v4.0.16** 起，新板刷入完整出厂包后可在无卡状态下开机和配网。无线 OTA、本地音乐和 SD 卡文件管理需要插卡。无卡时请用电脑 USB 更新主程序。

### 第二步：浏览器一键烧录出厂固件（免装环境）
1. 打开官方云端平台 👉 **[https://vocat.yqreal.top](https://vocat.yqreal.top)**，点击「**进入云端控制台**」。
2. 切换至「**快速注册**」（无需邮箱或手机号，完成滑块验证即可注册并登录）。
3. 在控制台左侧点击「**更新与刷机**」。
4. 将 **ESP32-S31 喵伴** 通过 USB 连接到电脑，固件选择最新的 **`Stable 稳定版 · 完整出厂包 (full.bin)`**（写入地址 `0x0`）。
5. 点击「**连接 USB 并开始刷写**」，在浏览器弹窗中选择对应串口（Windows 通常显示为 `USB JTAG/serial debug unit (COMx)`），等待进度条走到 `100%` 自动重启即可。

> [!TIP]
> **如果浏览器一直提示连接串口失败？**
> 按住主板上的 `BOOT` 按键不放 → 短按一下 `RST` 复位键 → 松开 `BOOT` 键，让芯片手动进入下载模式后重新点击「连接 USB 并开始刷写」。

### 第三步 · 连接 Wi-Fi

开机动画结束后，未保存 Wi-Fi 的手表会显示「连接 Wi-Fi」。

1. **用手机扫码**。点「二维码配网」，等热点开启后，用手机扫描圆屏的 Wi-Fi 二维码。v4.0.11 起使用 **ESP-VoCat-S31**，v4.0.10 使用 **ESP32-S31 喵伴-guok0324**。v4.0.16 也可在手机的 Wi-Fi 列表手动加入，点设备上的「密码」可查看热点密码 `88888888`。手机提示无互联网时选保留连接。在配网页选家庭 Wi-Fi 并输入密码。若网页未弹出，用浏览器访问 `http://192.168.4.1/`。连接成功或手动退出配网时，热点会关闭。
2. **在手表上输入密码**。点「输入 Wi-Fi 密码」，选家里 Wi-Fi，输入密码并点「连接」。等到弹出「Wi-Fi 已连接」。密码输入错误时可以重新输入。

以后换网可用 **设置 → Wi-Fi** 或它下一行的 **二维码配网**。刷空板使用 `full.bin @ 0x0`。已有完整系统且要保留设置时，使用网页中的主程序包或无线 OTA。擦除手表会清掉本地设定，原账号的云端归属需从相应平台解绑。

同一 VoCat 账号重新绑定时，云端会恢复已保存的服务密钥。设备转给其他账号时，可由原账号在网页解绑确认中选择是否交接这些密钥。

### 第四步：绑定到云端控制台（手表实体确认）
1. 表上显示「绑定云端总控」和设备号。用手机或电脑打开控制台，登录后点「＋绑定」。也可以选择「暂不绑定」，之后从 **设置 → 云端绑定** 继续。[VoCat 控制台](https://vocat.yqreal.top/console)
2. 输入手表屏幕上显示的**设备号**（如 `VC-XXXX-XXXX-XXXX`）与自定义备注名（如“书桌小猫”），点击「**向手表发送绑定确认请求**」。
3. 此时网页与手表屏幕会同步显示一组 **4 位核对码**，核对一致后在手表屏幕点击「**确认绑定**」，即完成安全绑定。

### 第五步 · 绑定小智并开始对话

1. 云端绑定成功后，喵伴提示「小智绑定」。打开小智控制台，在「智能体 → 添加设备」输入圆屏上的 **6 位绑定码**，包括前导零。[小智控制台](https://xiaozhi.me/console/agents)
2. 等表上显示「小智已绑定」，回表盘唤醒小智并说一句话。中途离开可从 **设置 → 小智绑定** 或下拉通知中心继续。设备主人也可从 VoCat 的设备概览查看当前状态和有效码。

| 屏幕上的信息 | 用在哪里 |
|---|---|
| `VC-XXXX-XXXX-XXXX` | VoCat 控制台「＋绑定」中的设备号 |
| VoCat 4 位核对码 | 对照手表和网页后，在手表确认账号 |
| 小智 6 位绑定码 | 小智控制台「智能体 → 添加设备」 |
| 局域网配对码 | 手机与手表在同一网络时，用于局域网管理登录 |

手表还会在连上云端后自动检查更新，随后每 6 小时检查。发现可用版本时，从通知中心点更新提示可进入系统更新，或点「忽略此版本」。在 VoCat 控制台 **更新与刷机** 可切换该设备的稳定版或测试版订阅。

稳定版源码和两种刷机包同步发布在 [GitHub Releases](https://github.com/guok0324/esp32-s31-vocat-guoke/releases/latest)。空白板使用 `full.bin`，已有安装的设备可使用 `app.bin` 更新主程序。

### 用 USB 管理 SD 卡

从 4.1.2 起，使用 USB 数据线连接喵伴，在桌面版 Chrome 或 Edge 打开 [VoCat 控制台](https://vocat.yqreal.top/console?tab=usb_files) 的「USB 文件传输」，再选择设备串口。插有 SD 卡时可浏览目录、上传和下载文件，并查看进度。文件在浏览器和喵伴之间通过 USB 传输。关闭该页面或断开后，串口可继续用于调试或刷机。

### 一次配置天气与音乐
- 本开源固件**不含任何硬编码个人 Key**，请按下方指南分别获取免费/个人 Key，在**云端控制台 → 主题与密钥**或**局域网总控台（`http://<手表IP>`）**填入保存即可解锁完整天气与在线听歌功能！

---

## 🔑 API Key 获取与配置指南（天气 + 在线音乐）

### 1. 彩云天气 API Token（实时天气、48 小时预报与多天预报）
1. 访问彩云科技开放平台：👉 **[https://platform.caiyunapp.com/](https://platform.caiyunapp.com/)**
2. 注册并登录个人开发者账号，进入控制台 → **创建应用**（选择天气 API v2.6，个人免费额度完全够用）。
3. 复制生成的 **`API Token`**。
4. 打开云端控制台（**主题与密钥**）或局域网总控台（`http://<手表IP>` → **系统配置**），将 Token 粘贴到「**彩云天气 API Token**」并点击保存；随后在「**天气与城市**」中添加你所在的城市及经纬度即可立即生效。

### 2. 在线音乐 API Key（在线搜歌、点歌与流媒体播放）
1. 访问接口平台：👉 **[https://jkapi.com](https://jkapi.com)**
2. 注册并登录账号，在站内找到音乐搜索/解析接口（对应默认接口地址 `https://jkapi.com/api/music`）并获取你的专属 **`API Key`**。
3. 打开云端控制台（**主题与密钥**）或局域网总控台（`http://<手表IP>` → **系统配置**），粘贴到「**在线音乐 API Key**」，选择偏好音源平台（`wy` 网易云 / `qq` QQ 音乐）并点击保存即可解锁手表在线点歌。

> [!IMPORTANT]
> **重新刷写主程序或无线 OTA 升级后需要重填 Key 吗？—— 不需要！**
> 所有 API Key、Wi-Fi 密码、主题选择、天气城市与闹钟均保存在独立 `nvs` 分区（`0x9000`）。无线 OTA 或仅刷写 `app.bin`（`0x70000`）均**不会擦除 `nvs` 分区**。只有在你主动擦除整片 Flash 或刷写完整出厂包覆盖 `nvs` 时才需重新填写。

---

## 🌐 云端总控、远程监控与无线 OTA

| 使用场景 | 推荐入口 | 主要能力 |
| :--- | :--- | :--- |
| **跨网远程管理** | **[远程控制台](https://vocat.yqreal.top/console)** | 实时状态查看、主题切换、天气与音乐配置、城市和闹钟管理、云端通知、远程视频、相册、文件管理和无线 OTA |
| **局域网高速管理** | `http://<手表局域网IP>` | 高帧率局域网相机预览、照片与录像相册原图下载、MicroSD 卡文件上传/整理 |

进入手表「设置 → LAN」，在同一局域网的浏览器打开屏幕显示的地址，并输入六位一次性配对码。局域网入口使用 HTTP，请在可信网络内使用。上传遇到同名文件时，请先为新文件改名。

### 📹 云端远程实时视频监控（仅设备主人可用）
- 先在喵伴本机设置中确认允许远程监控。监控开始时设备会提醒，通知中心可以查看监控状态、暂停监控或进入设置关闭权限。
- 在云端控制台选中你已绑定的手表，切换到「**实时监控**」标签页，选择流畅度（省流 5 FPS / 均衡 10 FPS / 流畅 15 FPS / 极速 18 FPS），支持 **`1× / 1.5× / 2×`** 画面缩放、全屏放大看护与一键抓拍保存。
- 远程查看支持现场声音与全双工对讲。查看时可听到手表周围的声音，点「开启对讲」授权电脑麦克风即可讲话。右滑查看页可回到原应用，下滑可从通知中心结束查看。独立电话需要在手表上接听。
- **隐私与安全保证**：服务端严格校验设备归属，**仅当前绑定的设备主人本人**可拉取画面（其他账号与站点管理员均无权查看或修改他人设备设置）；切换标签页或关闭浏览器后，手表会自动释放摄像头，防止发热与耗电。

### 📲 手机级无线 OTA 升级（两段式防变砖）
- 旧分区的设备先安装 **4.3.1 扩容版**。扩容期间请用 USB 数据线连接电脑，等设备重启并联网后再检查更新。请勿将 4.3.3 的主程序直接写入旧分区。
- 在手表端进入 **设置 → 系统更新**（或在 **关于本机** 点击「前往系统更新」），即可查看最新版本号、安装包大小（MB）及更新内容。
- 点击「**下载并更新**」后，可直接退出该页面继续使用手表，下载会在后台静默进行；校验 SHA-256 完成后，屏幕顶层会自动弹出「**系统更新就绪**」提示框，点击「**立即重启**」即自动进入熄屏 Recovery Loader 完成刷写并清理 `/sdcard/.ota` 安装源文件。

---

## 🧭 圆屏手势交互矩阵

| 起点页面 | 手势方向 | 触发动作 |
| :--- | :---: | :--- |
| **表情首页（Emote）** | `↑` 上滑 | 拉出 **控制中心**（电量环 / Wi-Fi / 蓝牙 / 静音 / 天气 / 设置 / 亮度音量） |
| **表情首页（Emote）** | `↓` 下滑 | 拉出 **通知中心**（音乐进度控制卡 + 实时通知列表） |
| **表情首页（Emote）** | `→` 右滑 | 进入 **负一屏**（彩云天气头卡 + 闹钟/音乐/系统三层堆叠卡片） |
| **表情首页（Emote）** | `←` 左滑 | 进入 **应用桌面**（保留经典滚轮胶囊布局 + 旋转星环光轨） |
| **音乐 / 天气页** | `←` 左滑 | 音乐页切入 **音量/搜歌/实心歌单扩展页**；天气页循环切换 4 页预报 |
| **子应用页面** | `→` 左边缘右滑 | 平滑返回上级页面（应用桌面或表情首页） |

---

## ⚠️ 开荒注意事项与常见问题

1. **首次刷机必须刷 `full.bin`（地址 `0x0`）**：
   - `full.bin` 打包了引导程序（bootloader）、16 MB 两段式 OTA 分区表、WakeNet9 离线唤醒词模型、Recovery OTA 升级器、内置提示音、360×360 动态表情资产与主程序。
   - **切勿**对空白主板只刷 `app.bin`（`0x70000`），否则缺少分区表与表情资产无法正常启动。
2. **无线 OTA 必须插入 MicroSD 卡**：
   - 扩容后的 16 MB Flash 使用 11.75 MiB 主程序区和 512 KiB 恢复区。OTA 包暂存于 MicroSD 卡的 `/sdcard/.ota/update.bin`。无卡时，已扩容设备可通过 USB 更新 `app.bin`。
3. **升级期间请保持供电**：
   - Recovery 刷写期间屏幕保持熄灭。若意外断电，保持 SD 卡插入并重新上电，Recovery 会重新校验暂存包。如果 SD 卡或 Flash 持续报错，排除故障后再重启。
4. **天气显示“未配置 Key”或无法在线搜歌**：
   - 请确认已在控制台正确填入并保存了**彩云天气 API Token**（`platform.caiyunapp.com`）或**在线音乐 API Key**（`https://jkapi.com`），并确保手表已连上可访问外网的 Wi-Fi。
5. **忘记设备号或想换绑其他账号**：
   - 设备号由芯片出厂只读 MAC 生成（格式 `VC-XXXX-XXXX-XXXX`），随时可在手表 **设置 → 云端绑定** 或 **关于本机** 中查看；如需更换绑定账号，可在原账号控制台解绑，或直接在手表 **设置 → 云端绑定** 点击「**解除绑定**」。
6. **关于账号与隐私**：
   - 云端注册无需邮箱/手机号，请妥善记住自己的用户名和密码；站点管理员仅可查看设备运行总览与发布固件包，无法远程修改你的手表设置或查看你的监控画面。

---

## 🛠 硬件规格与分区布局

### 目标硬件（VoCat ESP32-S31）
| 模块 | 规格与主要引脚 |
| :--- | :--- |
| **主控 SoC** | ESP32-S31（RISC-V，16 MB Flash + 200 MHz 外置 PSRAM） |
| **显示屏** | 1.85 寸 360×360 圆形 QSPI LCD（ST77916，RGB565，SPI2 60 MHz：CLK 39 / D0–D3 38,44,37,45 / CS 43 / DC 40 / RST 60 / PWR 9；背光 PWM GPIO46） |
| **触控 & 电量计** | I²C0（SDA GPIO1 / SCL GPIO0）：CST816S 触控（`0x15`，INT GPIO42，125 Hz）+ BQ27220 电量计（`0x55`） |
| **音频链路** | ES8389 Codec（`0x10`，I²S0 BCLK 16 / WS 18 / DOUT 35 / DIN 19，PWR 17）+ NS4150 功放（GPIO2）+ 蓝牙 A2DP 音箱 |
| **摄像头** | SC101IOT DVP 摄像头（XCLK 52 / PCLK 51 / VSYNC 8 / DE 53 / D0–D7 57,49,50,48,56,55,54,47 / PWR 10） |
| **外部存储** | MicroSD 卡槽（SDMMC 1-bit，最高 40 MHz：CLK 24 / CMD 25 / DAT0 20，挂载 `/sdcard`） |

### 16 MB Flash 分区表（`partitions_16m_expanded.csv`）
| 分区名 | 类型 | 偏移 | 大小 | 用途说明 |
| :--- | :--- | :--- | ---: | :--- |
| `nvs` | `data/nvs` | `0x9000` | `24 KB` | **独立配置分区**：保存 Wi-Fi、API Key、主题、城市与闹钟，**OTA/单独刷 app 永不丢失** |
| `phy_init` | `data/phy` | `0xf000` | `4 KB` | RF 校准参数 |
| `otadata` | `data/ota` | `0x10000` | `8 KB` | OTA 启动槽位切换数据 |
| `model` | `data/littlefs` | `0x12000` | `376 KB` | WakeNet9 离线语音唤醒模型 |
| `ota_0` | `app/ota_0` | `0x70000` | `11.75 MiB` | 主程序固件区（Watch OS） |
| `factory` | `app/factory` | `0xC30000` | `512 KiB` | Recovery OTA 升级器 |
| `littlefs_data` | `data/littlefs` | `0xCB0000` | `500 KB` | 内置提示音资源 |
| `anim_icon` | `data/littlefs` | `0xD2D000` | `2880 KB` | 自动打包的 360×360 动态表情资产 |

---

## 💻 源码编译（开发者进阶）

### 仓库架构
```text
esp32-s31-vocat-guoke/
├── README.md                                  # 项目说明与开荒全指南
├── LICENSE / NOTICE                           # PolyForm Noncommercial 1.0.0 与上游声明
├── gen_fonts.py                               # 中文字库生成脚本（lv_font_conv）
├── tools/build_release_bins.py                # 一键打包 app.bin 与 16MB 合并 full.bin
├── docs/                                      # 圆屏设计规范、1:1 HTML 模拟器与展示图
├── patches/                                   # 针对 ESP-IDF / managed_components 的可复现补丁
└── brookesia-s31/                             # 基于 ESP-Brookesia 的完整定制源码
    ├── hal/ / gui/ / service/                 # 板级 HAL、LVGL 桥接、音频/视频/蓝牙/表情服务
    └── examples/agent/
        ├── ota_loader/                        # 287 KB 熄屏 Recovery OTA 升级器
        └── chatbot/                           # Watch OS 主固件工程
            ├── partitions_16m.csv
            └── main/modules/
                ├── cloud/                     # 云端 WSS 客户端、绑定弹窗、OTA 后台下载与视频监控推流
                ├── display/                   # 零花屏开机动画、Watch OS 全页面、三主题引擎与字库
                ├── media/                     # 统一相册缩略图、SW/HW JPEG 与 MJPEG 解码
                ├── weather/                   # 彩云天气 v2.6 客户端与缓存服务
                ├── web/                       # 双端口局域网 Web 总控台
                ├── config/                    # NVS 持久化配置中心
                └── storage/                   # 40 MHz SDMMC 与文件系统封装
```

> **关于动态表情资产与第三方组件**：底层 `esp_emote_expression` 表情动画引擎、`360_360` 表情资产包、`lvgl 9.5`、`esp-sr`（WakeNet9）等托管组件均会在 `idf.py build` 时由 ESP-IDF Component Manager 自动拉取并打包生成 `anim_icon.bin`。

### 编译命令

使用支持 `esp32s31` 的 ESP-IDF 6.1 预览版。已验证的 SDK 基线为 `fff9895c82d7`，并应用了 [S31 SDK 补丁](patches/esp-idf-s31.patch)。在 SDK 目录中用 `git apply --check` 核对补丁后应用，再激活开发环境。工程已包含 VoCat 的目标配置。

```bash
git clone https://github.com/guok0324/esp32-s31-vocat-guoke.git
cd esp32-s31-vocat-guoke

# 解析依赖后按顺序应用补丁，音频跳转补丁是主固件构建所需的。
(
    set -e
    project=brookesia-s31/examples/agent/chatbot
    (cd "$project" && idf.py --preview reconfigure)
    for patch in managed-s31 esp-codec-audio-fixes esp8389-vocat-clock http-prebuffer \
        av-processor-feeder-48k av-processor-seek asp-file-prefetch; do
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

# 首次刷机使用全量包，换成实际的串口号。
esptool --chip esp32s31 -p COM20 -b 460800 write-flash 0x0 release/vocat-s31-v4.3.3-full.bin
# 已扩容设备仅更新主程序时使用下面这条命令，跳过上面的全量刷写。
# esptool --chip esp32s31 -p COM20 -b 460800 write-flash 0x70000 release/vocat-s31-v4.3.3-app.bin
```

---

## 📜 许可协议与非商用声明

- **本项目原创代码、UI 设计、模拟器与文档**：采用 **[PolyForm Noncommercial License 1.0.0](LICENSE)** 协议开源。
  - ✅ **允许**：个人学习、DIY 制作、非商业研究、个人非盈利二次开发与分享（须保留原作者署名与本协议）。
  - ❌ **禁止**：任何形式的商业用途，包括但不限于预装销售硬件、付费固件/付费课程打包、商业产品集成、企业内部商业部署或商业服务提供。如有商业合作或授权需求，请联系仓库作者获取书面授权。
- **上游与第三方组件声明**：本仓库基于 Espressif Systems 的 `ESP-Brookesia`（**Apache License 2.0**，详见 [`brookesia-s31/license.txt`](brookesia-s31/license.txt)）及 ESP-IDF 生态组件开发，完整版权与许可归属请查阅 [`NOTICE`](NOTICE)。
