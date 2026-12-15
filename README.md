<div align="center">

# 🐱 ESP32-S31 喵伴 · AI 桌面萌宠伙伴 (`esp32-s31-vocat-guoke`)

**喵伴是一只带 1.85 英寸圆形触屏的桌面宠物。可以喊小智拍照、扫码听网易云歌单，也能从手机给它打视频电话。**

[GitHub 4.3.3 更新说明](docs/RELEASE_4.3.3.md) · [云端固件中心](https://vocat.yqreal.top/console?tab=firmware) · [选择刷机包](#选择刷机包)

GitHub 的 4.3.3 源码和安装包提供「2048」，不含新版「游戏盒」和「信箱」。云端 4.3.7 固件提供这两项，安装前请先核对设备上的版本和分区。旧分区设备先安装 **4.3.1 扩容版**。

[![Chip](https://img.shields.io/badge/Chip-ESP32--S31-E7352C?style=flat-square&logo=espressif&logoColor=white)](https://www.espressif.com/)
[![Firmware](https://img.shields.io/badge/VoCat-固件中心-0071E3?style=flat-square)](https://vocat.yqreal.top/console?tab=firmware)
[![Display](https://img.shields.io/badge/Display-360%C3%97360%20Round%20Touch-21C65A?style=flat-square)](#-硬件规格与分区布局)
[![Cloud](https://img.shields.io/badge/Cloud%20Console-vocat.yqreal.top-0D9488?style=flat-square)](https://vocat.yqreal.top)
[![License](https://img.shields.io/badge/License-PolyForm%20Noncommercial%201.0.0-FF5500?style=flat-square)](LICENSE)

[官网图文教程](https://vocat.yqreal.top/guide) · [功能总览](#功能总览) · [首次使用](#-新手开荒全教程从空白主板到完整体验) · [远程查看和通话](#-云端总控远程监控与无线-ota) · [源码编译](#-源码编译开发者进阶)

</div>

---

## ✨ 界面与主题展示

以下三张图是按 360 × 360 圆屏布局渲染的配网、音乐和控制中心示意图，并非设备实拍。不同固件的界面会有变化。[打开圆屏模拟器](docs/ui_simulator_v4.html)

| 首次联网 | 音乐播放 | 控制中心 |
|---|---|---|
| ![首次开机配网示意](docs/images/vocat-setup.png) | ![音乐播放器示意](docs/images/vocat-music.png) | ![对称控制中心示意](docs/images/vocat-control.png) |

### 三套可热切换视觉主题

在喵伴的「设置 → 主题风格」、局域网管理页或云端控制台，可切换玄黑精密、星夜萌宠和瑞士极简。设置保存在设备上。

---

## 功能总览

从表情首页**左滑**打开应用桌面。用手机管理时，登录 [VoCat 控制台](https://vocat.yqreal.top/console)，打开「控制台菜单」。绑定了多台喵伴时，先点「切换设备」选好要操作的那台。

| 想做什么 | 在喵伴上 | 在手机或电脑上 |
| :--- | :--- | :--- |
| 和小智聊天 | 唤醒小智，打开应用、调节音量或让它拍照识图。播报时可用唤醒词或在表情页长按头顶触摸区打断。 | [设备总览](https://vocat.yqreal.top/console?tab=overview)查看小智绑定状态；[唤醒词](https://vocat.yqreal.top/console?tab=wakeword)管理唤醒词。 |
| 听自己的歌单 | 打开「网易云」，选「我喜欢」「每日推荐」「我的歌单」或「已下载」。 | [网易云音乐](https://vocat.yqreal.top/console?tab=netease)管理账号和歌单。建议使用 4.3.1 及以上固件。 |
| 播本地音乐或给手机当音箱 | 打开「音乐」播放 SD 卡歌曲或在线搜歌。蓝牙播放时，可在喵伴上暂停、切歌，在手机上拖动进度。 | [音乐与闹钟](https://vocat.yqreal.top/console?tab=music)控制播放；[外观与密钥](https://vocat.yqreal.top/console?tab=theme)设置在线音源和默认播放器。 |
| 看天气、设提醒 | 点天气页的城市名切换城市；也可让小智查天气、设闹钟或启动倒计时。 | [天气与城市](https://vocat.yqreal.top/console?tab=weather)管理城市；[通知推送](https://vocat.yqreal.top/console?tab=notify)给喵伴发提醒。 |
| 拍照、录像、取文件 | 打开「相机」拍摄，在「相册」回看，在「文件」查看 SD 卡。录像需要插卡。 | [云端相册](https://vocat.yqreal.top/console?tab=album)浏览照片和录像；[文件管理](https://vocat.yqreal.top/console?tab=files)整理 SD 卡文件。原文件保存在设备上。 |
| 远程查看或打电话 | 在「设置 → 远程监控」管理查看权限；独立来电需在喵伴上接听。 | [实时监控](https://vocat.yqreal.top/console?tab=camera)可查看画面、听现场声音或对讲；[语音与视频通话](https://vocat.yqreal.top/console?tab=call)会让喵伴响铃。 |
| 玩游戏 | 打开「游戏盒」选游戏，在「游戏记录」看成绩。 | [游戏盒](https://vocat.yqreal.top/console?tab=gamebox)查看战绩、设置幸运转盘。完整游戏盒需要 4.3.6 或支持该功能的更新固件。 |
| 互寄手绘信 | 在「信箱」打开来信，看笔迹一笔一笔重现，也可以画一封回信。 | [涂鸦信](https://vocat.yqreal.top/console?tab=doodle)预览、发送和回放。需要 4.3.7 或支持该功能的更新固件。 |
| 同一 Wi-Fi 下管理 | 「设置 → 局域网管理」显示访问地址和一次性配对码。 | 在可信网络内打开该地址，可预览相机、传文件、改设置。无需走云端传输。 |
| 更新或反馈 | 「设置 → 系统更新」检查更新；无线 OTA 需要 SD 卡。 | [更新与刷机](https://vocat.yqreal.top/console?tab=firmware)选择固件。先[核对分区布局](#选择刷机包)。在「使用反馈」提交问题和截图，到「消息」查收回复。 |

### 怎么听网易云歌单

1. [绑定喵伴](#第四步绑定到云端控制台手表实体确认)并保持联网。在喵伴的「网易云」里点「扫码登录网易云」，用手机网易云音乐 App 扫码并确认。
2. 打开「我喜欢」或「我的歌单」点歌。有 SD 卡时，可把支持下载的歌曲存到卡里，之后从「已下载」播放。能否播放或下载、可选音质取决于账号和曲目授权。
3. 「网易云」和「音乐」是两个应用。扫码同步歌单无需填写下文的普通音乐 API Key；在「音乐」里把音源切成 `wy` 也不会登录网易云账号。

### 游戏盒和手绘信

- **游戏盒**：左右滑动选择 2048、见缝插针、贪吃蛇、极速反应、舒尔特或幸运转盘。舒尔特可选 3×3 和 4×4。在网页改好转盘选项，下一轮就能用。支持全网最佳记录的版本还可比较前五款游戏的成绩，转盘不参与排名。
- **网页发给喵伴**：在「涂鸦信」画好后点「预览过程」，再点「发送到手表」。在喵伴上打开信封即可逐笔回放。
- **喵伴回信**：打开「信箱 → 画一封涂鸦」，选颜色和笔粗，画好后点「发送云端」。在网页的「往来涂鸦信箱」里点「立即回放」。无卡时，本机信件只暂存在内存中，重启后可能丢失。

网页有入口但设备提示不支持？先在「设置 → 关于本机」核对固件，再看「更新与刷机」为这台设备提供的版本。**GitHub 发布包与云端固件可能不同**，请以对应版本说明和设备实际显示为准。

[查看固件和安装包](https://vocat.yqreal.top/console?tab=firmware) · [嘉立创硬件复刻](https://oshwhub.com/esp-college/project_fqjutmff)

### 通过电脑 USB 管理 SD 卡（Python 命令行）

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

准备一根支持数据传输的 Type-C 数据线、装有桌面版 Chrome 或 Edge 的电脑，以及一部能连接 Wi-Fi 的手机。已有系统的设备请先看[选择刷机包](#选择刷机包)，不要直接按空板流程刷写。

### 第一步：准备硬件与 MicroSD 卡（强烈建议）
1. **Type-C 数据线**：务必使用能传数据的线（纯充电线电脑无法识别串口）。
2. **MicroSD（TF）卡**：格式化为 **FAT32** 插入手表卡槽。
   - 用途：保存照片、录像、歌曲和涂鸦信，暂存无线 OTA 安装包。
   - 新板安装完整出厂包后，无卡也能开机和配网。无线 OTA、录像、SD 卡歌曲与文件管理需要插卡。已扩容设备无卡时可通过 USB 更新主程序。

### 选择刷机包

| 设备状态 | 安装方式 |
| :--- | :--- |
| 空白主板 | 从 `0x0` 写入匹配的 `full.bin`。仅写入主程序不能启动空板。 |
| [旧分区布局](brookesia-s31/examples/agent/chatbot/partitions_16m.csv) | 先安装 **4.3.1 扩容版**。保持 USB 数据线连接电脑，等设备重启、联网并确认扩容后再更新。不要直接刷更高版本的整包或主程序。 |
| [已扩容](brookesia-s31/examples/agent/chatbot/partitions_16m_expanded.csv) | 日常升级用插卡 OTA，或用 USB 写入匹配的 `app.bin`。只有已备份且需要完整恢复时才用 `full.bin`，整包会覆盖本地设置。 |

两种布局的主程序起点都是 `0x70000`，容量不同（11 MiB 和 11.75 MiB）。**不能只看起点或版本号判断兼容性。** 不确定实板分区、找不到匹配的扩容包时请先停止写入。

### 第二步：浏览器烧录出厂固件（仅空板或已扩容设备的完整恢复）

**旧分区设备先按上表扩容。**

1. 打开官方云端平台 👉 **[https://vocat.yqreal.top](https://vocat.yqreal.top)**，点击「**进入云端控制台**」。
2. 切换至「**快速注册**」（无需邮箱或手机号，完成滑块验证即可注册并登录）。
3. 在控制台左侧点击「**更新与刷机**」。
4. 用数据线连接喵伴，选择与分区匹配的稳定版完整出厂包（`full.bin`，写入地址 `0x0`），记下所选版本。
5. 点「**连接 USB 并开始刷写**」，在浏览器中选择对应串口。进度到 `100%` 只表示写入完成。保持供电，等设备重启并进入系统，再确认「关于本机」显示的版本正确。

> [!TIP]
> **如果浏览器一直提示连接串口失败？**
> 按住主板上的 `BOOT` 按键不放 → 短按一下 `RST` 复位键 → 松开 `BOOT` 键，让芯片手动进入下载模式后重新点击「连接 USB 并开始刷写」。

### 第三步 · 连接 Wi-Fi

开机动画结束后，未保存 Wi-Fi 的手表会显示「连接 Wi-Fi」。

1. **用手机扫码**。点「二维码配网」，等热点开启后，用手机扫描圆屏的 Wi-Fi 二维码。v4.0.11 起使用 **ESP-VoCat-S31**，v4.0.10 使用 **ESP32-S31 喵伴-guok0324**。v4.0.16 也可在手机的 Wi-Fi 列表手动加入，点设备上的「密码」可查看热点密码 `88888888`。手机提示无互联网时选保留连接。在配网页选家庭 Wi-Fi 并输入密码。若网页未弹出，用浏览器访问 `http://192.168.4.1/`。连接成功或手动退出配网时，热点会关闭。
2. **在手表上输入密码**。点「输入 Wi-Fi 密码」，选家里 Wi-Fi，输入密码并点「连接」。等到弹出「Wi-Fi 已连接」。密码输入错误时可以重新输入。

以后换网可从「设置 → Wi-Fi」或「二维码配网」进入。要保留设置，请先[核对分区](#选择刷机包)，不要重刷整包。擦除本地设置不会解除原账号的云端绑定。

同一 VoCat 账号重新绑定时，云端会恢复已保存的服务密钥。设备转给其他账号时，可由原账号在网页解绑确认中选择是否交接这些密钥。

### 第四步：绑定到云端控制台（手表实体确认）
1. 表上显示「绑定云端总控」和设备号。用手机或电脑打开控制台，登录后点「＋绑定」。也可以选择「暂不绑定」，之后从 **设置 → 云端绑定** 继续。[VoCat 控制台](https://vocat.yqreal.top/console)
2. 输入手表屏幕上显示的**设备号**（如 `VC-XXXX-XXXX-XXXX`）与自定义备注名（如“书桌小猫”），点击「**向手表发送绑定确认请求**」。
3. 此时网页与手表屏幕会同步显示一组 **4 位核对码**，核对一致后在手表屏幕点击「**确认绑定**」，即完成安全绑定。

### 第五步 · 绑定小智并开始对话

1. 云端绑定成功后，喵伴提示「小智绑定」。打开小智控制台，在「智能体 → 添加设备」输入圆屏上的 **6 位绑定码**，包括前导零。[小智控制台](https://xiaozhi.me/console/agents)
2. 等表上显示「小智已绑定」，回表盘唤醒小智并说一句话。中途离开可从 **设置 → 小智绑定** 或下拉通知中心继续。设备主人也可从 VoCat 的「设备总览」查看当前状态和有效码。

| 屏幕上的信息 | 用在哪里 |
|---|---|
| `VC-XXXX-XXXX-XXXX` | VoCat 控制台「＋绑定」中的设备号 |
| VoCat 4 位核对码 | 对照手表和网页后，在手表确认账号 |
| 小智 6 位绑定码 | 小智控制台「智能体 → 添加设备」 |
| 局域网配对码 | 手机与手表在同一网络时，用于局域网管理登录 |

手表还会在连上云端后自动检查更新，随后每 6 小时检查。发现可用版本时，从通知中心点更新提示可进入系统更新，或点「忽略此版本」。在 VoCat 控制台 **更新与刷机** 可切换该设备的稳定版或测试版订阅。

公开源码与安装包以 [GitHub Releases](https://github.com/guok0324/esp32-s31-vocat-guoke/releases/latest) 实际发布的版本和附件为准。下载时请核实版本、包型和 SHA-256，先[选择刷机包](#选择刷机包)。

### 用 USB 管理 SD 卡（浏览器）

从 4.1.2 起，使用 USB 数据线连接喵伴，在桌面版 Chrome 或 Edge 打开 [VoCat 控制台](https://vocat.yqreal.top/console?tab=usb_files) 的「USB 文件传输」，再选择设备串口。插有 SD 卡时可浏览目录、上传和下载文件，并查看进度。文件在浏览器和喵伴之间通过 USB 传输。关闭该页面或断开后，串口可继续用于调试或刷机。

### 什么时候需要 API Key

查彩云天气和用「音乐」在线搜歌需要分别配置对应密钥。蓝牙和本地播放无需密钥。固件不内置个人密钥。在控制台保存时，密钥会保存在云端并同步到喵伴。请勿把密钥、绑定码或含有它们的截图发到公开问题区。

---

## 🔑 API Key 获取与配置指南（天气 + 在线音乐）

### 1. 彩云天气 API Token（实况、逐小时及多天预报）
1. 访问彩云科技开放平台：👉 **[https://platform.caiyunapp.com/](https://platform.caiyunapp.com/)**
2. 注册并登录开发者账号，创建支持天气 API v2.6 的应用。额度和费用以服务方页面为准。
3. 复制生成的 **`API Token`**。
4. 在云端「外观与密钥 → 服务 API 密钥」或局域网「设备设置」中填入「彩云天气 API Token」并保存。然后到云端「天气与城市」添加所在城市。

### 2. 在线音乐 API Key（在线搜歌、点歌与流媒体播放）
1. 访问接口平台：👉 **[https://jkapi.com](https://jkapi.com)**
2. 注册并登录账号，在站内找到音乐搜索/解析接口（对应默认接口地址 `https://jkapi.com/api/music`）并获取你的专属 **`API Key`**。
3. 在云端「外观与密钥」或局域网「设备设置」填入「在线音乐 API Key」。云端可在「普通音乐的在线来源」选择 `wy`（网易云音乐）或 `qq`（QQ 音乐），然后点「保存配置」。

> [!IMPORTANT]
> **升级会覆盖设置吗？**
> Wi-Fi、密钥等设置保存在 `nvs` 分区（`0x9000`）。按[对应布局](#选择刷机包)正常 OTA 或仅更新匹配的主程序不会覆盖这个分区。整片擦除或写入 `full.bin` 会覆盖设置。

---

## 🌐 云端总控、远程监控与无线 OTA

| 使用场景 | 推荐入口 | 主要能力 |
| :--- | :--- | :--- |
| **跨网远程管理** | **[远程控制台](https://vocat.yqreal.top/console)** | 实时状态查看、主题切换、天气与音乐配置、城市和闹钟管理、云端通知、远程视频、相册、文件管理和无线 OTA |
| **局域网高速管理** | `http://<手表局域网IP>` | 高帧率局域网相机预览、照片与录像相册原图下载、MicroSD 卡文件上传/整理 |

在喵伴打开「设置 → 局域网管理」。手机或电脑连入同一网络，用浏览器打开圆屏上的地址，输入六位一次性配对码。**局域网入口使用 HTTP，只在可信网络内使用。** 上传遇到同名文件时，先为新文件改名。录像或批量文件建议用局域网的「SD 卡文件」传输。

### 📹 远程查看和对讲（仅限已绑定的设备主人）

1. 在喵伴打开「设置 → 远程监控 → 允许远程监控」，在圆屏上确认授权。每次开始查看，喵伴都会提醒。
2. 在网页选中已绑定且在线的喵伴，打开「实时监控 → 开启实时监控」。可以抓拍、大窗查看、切换 1× / 1.5× / 2× 缩放。网络不稳时可调低帧率，页面提供 5、10、15 和 18 FPS 档位。
3. 要听现场声音，点「听现场声音」。要讲话，点「开启双向对讲」或「开启对讲」，按浏览器提示授权麦克风。
4. 用完点「停止监控」。切换标签页或关闭页面会停止拉流并释放摄像头。喵伴上也可下滑进入通知中心，点「暂停监控」；不再使用时，到「设置 → 远程监控」关闭权限。

**隐私提醒**：只允许当前绑定的设备主人访问画面和现场声音。其他账号和站点管理员不能通过控制台查看你的监控画面或改动你的设备设置。使用前请先征得现场人员同意。

### 语音和视频通话（需要接听）

在网页的「语音与视频通话」里点「发起语音通话」或「发起视频通话」。按需授权浏览器使用麦克风，视频通话还需摄像头权限。喵伴会响铃，在圆屏点「接听」后才接通，也可以拒接或挂断。**开启远程监控不等于接听来电。**

### 📲 无线 OTA：下载、校验和重启安装
- 先按[设备布局](#选择刷机包)选择升级路径。旧分区设备先安装 **4.3.1 扩容版**，扩容期间用 USB 连接电脑，保持供电。不要在旧布局上直接写入后续版本的主程序。
- 在手表端进入 **设置 → 系统更新**（或在 **关于本机** 点击「前往系统更新」），即可查看最新版本号、安装包大小（MB）及更新内容。
- 插好 MicroSD 卡并保持供电，点「下载并更新」。退出页面后可以继续下载。等 SHA-256 校验通过，再在喵伴上确认重启安装。Recovery 刷写时会熄屏，**不要断电或拔卡**。重新进入系统后，到「设置 → 关于本机」核对版本。

---

## 🧭 圆屏手势交互矩阵

| 起点页面 | 手势方向 | 触发动作 |
| :--- | :---: | :--- |
| **表情首页（Emote）** | `↑` 上滑 | 拉出 **控制中心**（电量环 / Wi-Fi / 蓝牙 / 静音 / 天气 / 设置 / 亮度音量） |
| **表情首页（Emote）** | `↓` 下滑 | 拉出 **通知中心**（音乐进度控制卡 + 实时通知列表） |
| **表情首页（Emote）** | `→` 右滑 | 进入 **负一屏**（彩云天气头卡 + 闹钟/音乐/系统三层堆叠卡片） |
| **表情首页（Emote）** | `←` 左滑 | 进入**应用桌面**，上下滚动选择应用。 |
| **音乐播放器** | `←` 左滑 | 打开「音量 / 搜歌 / 歌单」。右滑回到播放页。 |
| **天气实况** | `↑` 上滑 | 查看逐小时预报，继续上滑可看逐天预报和空气与生活指数。点顶部城市名可切换城市。 |
| **天气预报** | `↑` 上滑、`↓` 下滑、`→` 右滑 | 上滑看下一页，下滑回上一页。右滑回到实况，再右滑退出天气。若已打开城市列表，右滑先关闭列表。 |
| **多数子页面** | `→` 从左边缘右滑 | 回到上一级；画板和游戏等会自行处理手势，请使用页面上的返回按钮。 |

---

## ⚠️ 开荒注意事项与常见问题

1. **首次刷机必须刷 `full.bin`（地址 `0x0`）**：
   - `full.bin` 打包了引导程序（bootloader）、16 MB 两段式 OTA 分区表、WakeNet9 离线唤醒词模型、Recovery OTA 升级器、内置提示音、360×360 动态表情资产与主程序。
   - **切勿**对空白主板只刷 `app.bin`（`0x70000`），否则缺少分区表与表情资产无法正常启动。
2. **无线 OTA 必须插入 MicroSD 卡**：
   - 扩容后的 16 MB Flash 使用 11.75 MiB 主程序区和 512 KiB 恢复区。OTA 包暂存于 MicroSD 卡的 `/sdcard/.ota/update.bin`。无卡时，已扩容设备可通过 USB 更新 `app.bin`。
3. **升级期间请保持供电**：
   - Recovery 刷写时屏幕会熄灭。若意外断电，保持 SD 卡插入，恢复稳定供电后再启动。若仍无法启动或 SD 卡、Flash 持续报错，先排查存储与供电，再按[设备布局](#选择刷机包)选择恢复方式。
4. **天气显示“未配置 Key”或无法在线搜歌**：
   - 先确认喵伴可以联网。查看天气需填彩云天气 Token；「音乐」在线搜歌需填在线音乐 API Key。如果是「网易云」歌单加载失败，请检查 VoCat 绑定和网易云扫码登录状态。
5. **忘记设备号或想换绑其他账号**：
   - 设备号格式为 `VC-XXXX-XXXX-XXXX`，在喵伴「设置 → 云端绑定」或「关于本机」中查看。换账号前请由原账号在控制台解绑。支持本机解绑的版本也可在「设置 → 云端绑定」发起操作，等云端确认后再交接。
6. **关于账号与隐私**：
   - 注册无需邮箱或手机号，请保管好用户名和密码。在「我的账号」查看「登录设备」和「账号日志」，移除不再使用的登录设备。转交喵伴前，请确认已解绑、关闭远程监控并取出个人 SD 卡。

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
| `nvs` | `data/nvs` | `0x9000` | `24 KiB` | 保存 Wi-Fi、API Key、主题等配置；完整出厂包会覆盖此区 |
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
        ├── ota_loader/                        # 熄屏 Recovery OTA 升级器
        └── chatbot/                           # Watch OS 主固件工程
            ├── partitions_16m.csv              # 迁移前的旧布局
            ├── partitions_16m_expanded.csv     # 扩容布局
            └── main/modules/
                ├── cloud/                     # 云端 WSS 客户端、绑定弹窗、OTA 后台下载与视频监控推流
                ├── display/                   # 零花屏开机动画、Watch OS 全页面、三主题引擎与字库
                ├── media/                     # 音乐播放、下载和网易云缓存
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
```

构建成功后，核对本次输出的 `app.bin` 或 `full.bin` 的版本、用途和 SHA-256。刷写是单独的操作，请先[选择刷机包](#选择刷机包)，不要把写入整包作为编译后的自动步骤。

---

## 📜 许可协议与非商用声明

- **本项目原创代码、UI 设计、模拟器与文档**：采用 **[PolyForm Noncommercial License 1.0.0](LICENSE)** 协议开源。
  - ✅ **允许**：个人学习、DIY 制作、非商业研究、个人非盈利二次开发与分享（须保留原作者署名与本协议）。
  - ❌ **禁止**：任何形式的商业用途，包括但不限于预装销售硬件、付费固件/付费课程打包、商业产品集成、企业内部商业部署或商业服务提供。如有商业合作或授权需求，请联系仓库作者获取书面授权。
- **上游与第三方组件声明**：本仓库基于 Espressif Systems 的 `ESP-Brookesia`（**Apache License 2.0**，详见 [`brookesia-s31/license.txt`](brookesia-s31/license.txt)）及 ESP-IDF 生态组件开发，完整版权与许可归属请查阅 [`NOTICE`](NOTICE)。
