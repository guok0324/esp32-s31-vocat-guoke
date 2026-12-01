<div align="center">

# 🐱 ESP32-S31 VoCat Watch OS (`esp32-s31-vocat-guoke`)

**基于 ESP32-S31 + ESP-IDF 6.3 + ESP-Brookesia + LVGL 9.5 的 1.85 寸 360×360 圆屏 AI 语音伴侣固件**

[![Chip](https://img.shields.io/badge/Chip-ESP32--S31-E7352C?style=flat-square&logo=espressif&logoColor=white)](https://www.espressif.com/)
[![ESP-IDF](https://img.shields.io/badge/ESP--IDF-v6.3-007ACC?style=flat-square)](https://github.com/espressif/esp-idf)
[![LVGL](https://img.shields.io/badge/LVGL-v9.5-39BEF7?style=flat-square)](https://lvgl.io/)
[![Display](https://img.shields.io/badge/Display-360%C3%97360%20QSPI%20Round-21C65A?style=flat-square)](#硬件规格与分区布局)
[![License](https://img.shields.io/badge/License-PolyForm%20Noncommercial%201.0.0-FF5500?style=flat-square)](LICENSE)

[核心界面展示](#-界面与主题展示) · [功能亮点](#-核心功能亮点) · [仓库源码架构](#-仓库源码与组件架构) · [编译与烧录](#-编译与烧录指南) · [Web 总控与 Key 配置](#-web-总控与-api-key-配置) · [非商用许可](#-许可协议与非商用声明)

</div>

---

## ✨ 界面与主题展示

> 本项目内置 1:1 像素级 HTML 圆屏交互模拟器（[`docs/ui_simulator.html`](docs/ui_simulator.html)），浏览器双击即可直接体验全套页面、手势跟手过渡与 RGB565 主题切换；下方展示图均由模拟器直接渲染。

### 1. 三套可热切换 RGB565 视觉主题

可在手表 **设置 → 主题风格** 或 **局域网 Web 总控台** 中一键实时切换，并持久化保存至 NVS 分区：

![三套可热切换 RGB565 视觉主题](docs/images/themes-showcase.png)

### 2. 核心功能界面全览

![ESP32-S31 VoCat Watch OS 核心界面全览](docs/images/screens-overview.png)

---

## 🚀 核心功能亮点

### 🎨 圆屏原生 Watch OS v3.2 UI 系统
- **零花屏专属开机动画**：启动时先向 ST77916 GRAM 刷入纯黑画面再开启背光（Recovery OTA Loader 同样全程熄屏静默升级），彻底告别上电花屏；随后以 60 FPS 呈现双轨光环与 VoCat 猫耳徽章动画，最终定格 **`ESP32-S31 VoCat`** 与 **`by guok0324`** 品牌签名。
- **三套 RGB565 精准色板主题**：`玄黑精密表盘` / `星夜萌宠拟物` / `瑞士极简几何`，全站纯色层级对齐 5-6-5 格点，杜绝圆屏渐变色带。
- **圆盘跟手过渡 + 表情视差**：拖动切换页面时，面板保持完整圆形边框与主题光环，底部 AI 表情层同步产生 1/4 视差滑动；关闭全屏 `clip_corner` 离屏层避免 ARGB8888 合成瓶颈，保证流畅帧率。
- **防误触滚动拦截**：针对 125 Hz 电容触控实现惯性刹停拦截、累计位移判据与滚后冷却期，彻底解决相册/列表滑动时误点问题。
- **负一屏三层堆叠牌组**：顶部为彩云实时天气头卡，下方提供闹钟 / 音乐 / 系统状态三层可滚动堆叠卡片，无闹钟时自动显示友好空态。
- **通知中心媒体卡片**：实心音符盘 + 可拖动进度条切点 + 播放/暂停/切歌控制，暂停后保留常驻控制便于随时续播。

### 📷 统一时间序相册 & 摄像头视觉
- **照片 + MJPEG 录像统一混排**：按拍摄时间倒序呈现，支持全部 / 照片 / 录像筛选。
- **高性能缩略图流水线**：128 项完整槽位 + 64 槽视口优先 LRU 后台解码 + 烘焙 14px 圆角，支持最高 `2560×1920` 软件 JPEG 兼容与硬件 JPEG 加速。
- **交互增强**：照片支持全屏 `1.0× ↔ 1.8×` 缩放平移；录像支持内置播放进度控制；删除具备居中确认弹窗、单图无闪烁局部移除并自动顺延下一张。

### 🎵 零卡顿音频与双源播放
- **SD 音频零内部 SRAM 预读**：通过 [`patches/asp-file-prefetch.patch`](patches/asp-file-prefetch.patch) 实现 PSRAM 128 KB 环形预读缓冲 + Core 0 独立读取任务，配合 40 MHz SDMMC 总线协商，解决播放本地 SD 音乐偶发掉帧卡顿。
- **多音源与蓝牙音箱**：支持 SD 卡本地 MP3/WAV、在线点歌流媒体（带 HTTP 预缓冲）、蓝牙音频连接，以及基于 XiaoZhi 的语音对话与唤醒词（WakeNet9）。

### 🌦 彩云天气 v2.6 与多城市管理
- 完整接入彩云天气 v2.6 实况、未来 48 小时逐小时、未来 3 天逐天预报及生活指数。
- 支持手表端左上角快速切换城市，及 Web 总控台可视化增删与排序城市列表。
- **完全解耦开源**：代码仓库不含任何个人 API Key，所有 Key 均通过 Web 总控台写入板载 NVS。

### 🌐 局域网 + 云端双通道总控与手机级无线 OTA（v3.2.2）
- **局域网 Web 总控台**：设备联网后自动启动 `http://<设备IP>`（适合相机实时流、相册下载、SD 大文件管理）。
- **官方云端总控平台**：👉 **[https://xiaozhi.yqreal.top](https://xiaozhi.yqreal.top)**（浅色旗舰级产品展示 + 零内部 SRAM 栈占用 WSS 长连接），支持芯片熔丝永久设备号（`VC-XXXX-XXXX-XXXX`）、手表端 4 位核对码弹窗确认绑定、跨网切换主题/天气/音乐/音量/通知与管理员后台发布/编辑固件日志；首次启动提供非强制绑定向导，可随时在「设置 → 云端绑定」中管理。
- **手机级无线 OTA + 后台下载 + 全局重启弹窗 + 控制台登录刷机**：手表内置「设置 → 系统更新」独立页面，清晰展示新版本号、安装包大小（MB）与可滚动更新日志；下载支持退出页面后在后台继续运行，SHA-256 校验完成后自动在全局顶层弹出「系统更新就绪 — 稍后 / 立即重启」确认框；16 MB Flash 采用 `ota_0 (11 MB)` + 极简 `factory` Recovery OTA Loader (`287 KB`) 两段式防变砖架构（未插 MicroSD 卡时三端均拦截提示），升级完成后自动清理 `/sdcard/.ota` 安装源文件并完整保留 NVS 配置；固件下载与 Chrome/Edge 浏览器 USB 一键刷机均收纳于登录后的云端控制台内。

---

## 🧭 圆屏手势交互矩阵

| 起点页面 | 手势方向 | 触发动作 |
| :--- | :---: | :--- |
| **表情首页（Emote）** | `↑` 上滑 | 拉出 **控制中心**（电量环 / Wi-Fi / 蓝牙 / 静音 / 天气 / 设置 / 亮度音量） |
| **表情首页（Emote）** | `↓` 下滑 | 拉出 **通知中心**（音乐进度控制卡 + 实时通知列表） |
| **表情首页（Emote）** | `→` 右滑 | 进入 **负一屏**（彩云天气头卡 + 三层堆叠卡片） |
| **表情首页（Emote）** | `←` 左滑 | 进入 **应用桌面**（对话 / 相机 / 相册 / 音乐 / 闹钟 / 天气 / 计时 / 2048 / 设置 / 关于） |
| **子应用页面** | `→` 左边缘右滑 | 平滑返回上级页面（桌面或表情首页） |

---

## 🗂 仓库源码与组件架构

本仓库包含**全部经修改的应用层、HAL 板级驱动、GUI、系统/媒体服务与表情桥接源码**，具体分层如下：

```text
esp32-s31-vocat-guoke/
├── README.md                                  # 项目说明与快速上手指南
├── LICENSE                                    # PolyForm Noncommercial 1.0.0（禁止商用）
├── NOTICE                                     # 上游 Espressif Apache-2.0 版权归属声明
├── gen_fonts.py                               # 中文字库生成脚本（lv_font_conv）
├── docs/
│   ├── UI_DESIGN.md                           # 360×360 圆屏设计规范与 RGB565 色板文档
│   ├── ui_simulator.html                      # 1:1 像素级圆屏交互模拟器（单文件可本地打开）
│   └── images/                                # README 展示图
├── patches/                                   # 针对 ESP-IDF / managed_components 的可复现补丁
│   ├── asp-file-prefetch.patch                # SD 音频 128 KB PSRAM 预读环形缓冲（消除掉帧）
│   ├── av-processor-feeder-48k.patch          # 48 kHz 音频喂流适配
│   ├── av-processor-seek.patch                # 音频进度条 Seek 支持
│   ├── esp-codec-audio-fixes.patch            # 音频编解码修复
│   ├── esp-idf-s31.patch                      # ESP-IDF 6.3 针对 ESP32-S31 的适配补丁
│   ├── esp8389-vocat-clock.patch              # VoCat ES8389 音频时钟修复
│   ├── http-prebuffer.patch                   # 在线音频 HTTP 预缓冲
│   └── managed-s31.patch                      # managed_components 针对 S31 的适配补丁
└── brookesia-s31/                             # 基于 ESP-Brookesia 的完整定制源码
    ├── hal/                                   # 板级 HAL 适配（含 VoCat S31 屏幕/触控/音频/相机）
    ├── gui/                                   # brookesia_gui_lvgl 图形封装
    ├── service/                               # 系统/网络/音频/视频/蓝牙/Agent/表情服务
    │   └── expression/brookesia_expression_emote/  # 表情动画桥接与定时器层源码
    └── examples/agent/chatbot/                # 主固件工程
        ├── partitions_16m.csv                 # 16 MB Flash 分区表
        ├── littlefs/                          # 提示音等内置只读资源
        └── main/
            ├── modules/display/               # Watch OS 全部页面、过渡动画、主题引擎与字库
            ├── modules/media/                 # 统一相册缩略图、SW/HW JPEG 与 MJPEG 解码
            ├── modules/weather/               # 彩云天气 v2.6 客户端与缓存服务
            ├── modules/web/                   # 双端口局域网 Web 总控台（前后端内嵌）
            ├── modules/config/                # NVS 持久化配置中心
            └── modules/storage/               # 40 MHz SDMMC 与文件系统封装
```

> **关于动态表情资产（`.eaf`）与第三方依赖**：
> 仓库已完整包含 `brookesia_expression_emote` 表情服务桥接源码；而底层的 `espressif2022/esp_emote_expression` 表情动画引擎与 `360_360` 表情资源包、`lvgl` 9.5、`esp-sr`（WakeNet9 唤醒模型）、`esp_gmf_*` 等上游托管组件，均在 `idf.py build` 时由 **ESP-IDF Component Manager** 自动下载，并由 `main/CMakeLists.txt` 中的 `build_speaker_assets_bin()` 自动打包生成 `anim_icon.bin` 烧录到 `anim_icon` 分区，无需手动整理或上传大体积二进制包。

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

### 16 MB Flash 分区表（`partitions_16m.csv` · 两段式防变砖 OTA 布局）
| 分区名 | 类型 | 偏移 | 大小 | 用途说明 |
| :--- | :--- | :--- | ---: | :--- |
| `nvs` | `data/nvs` | `0x9000` | `24 KB` | **独立配置分区**：保存 Wi-Fi、API Key、主题、城市与闹钟，**刷机/OTA 永不丢失** |
| `phy_init` | `data/phy` | `0xf000` | `4 KB` | RF 校准参数 |
| `otadata` | `data/ota` | `0x10000` | `8 KB` | OTA 启动槽位切换数据 |
| `model` | `data/littlefs` | `0x12000` | `376 KB` | WakeNet9 离线语音唤醒模型 |
| `ota_0` | `app/ota_0` | `0x70000` | `11 MB` | 主程序固件区（Watch OS） |
| `factory` | `app/factory` | `0xB70000` | `1.25 MB` | 极简 Recovery OTA 升级器（286 KB，防断电变砖） |
| `littlefs_data` | `data/littlefs` | `0xCB0000` | `500 KB` | 内置提示音资源 |
| `anim_icon` | `data/littlefs` | `0xD2D000` | `2880 KB` | 自动打包的 360×360 动态表情资产 |

---

## 📦 编译与烧录指南

### 1. 环境准备
- **ESP-IDF**：`v6.3`（需支持 `esp32s31` 目标芯片）
- 克隆本仓库：
  ```bash
  git clone https://github.com/guok0324/esp32-s31-vocat-guoke.git
  cd esp32-s31-vocat-guoke
  ```

### 2. 首次拉取组件并应用补丁
首次进入工程目录执行 `reconfigure` 拉取托管组件，然后按需应用 `patches/` 目录中的补丁：

```bash
cd brookesia-s31/examples/agent/chatbot
idf.py set-target esp32s31
idf.py reconfigure
```

> **重要补丁说明（推荐全部应用以获得完整无卡顿体验）**：
> - `patches/esp-idf-s31.patch` → 应用至 `$IDF_PATH`
> - `patches/asp-file-prefetch.patch`、`patches/av-processor-feeder-48k.patch`、`patches/av-processor-seek.patch`、`patches/esp-codec-audio-fixes.patch`、`patches/esp8389-vocat-clock.patch`、`patches/http-prebuffer.patch`、`patches/managed-s31.patch` → 应用至 `brookesia-s31/examples/agent/chatbot/managed_components/` 对应组件目录

### 3. 编译与烧录
```bash
# 完整编译并烧录全部所需分区（首次烧录推荐，含 bootloader / 分区表 / 表情资产 / 主固件）
idf.py -p COM20 build flash monitor
```

日常仅修改应用代码迭代时，可只刷写 `factory` 应用分区，**速度更快且保留全部 NVS 配置**：
```bash
idf.py -p COM20 app-flash
```

---

## 🔑 Web 总控与 API Key 配置

为了开源安全，本仓库**不包含任何硬编码 API Key**。天气与在线音乐均通过局域网 Web 总控台统一配置：

1. **连接设备 Wi-Fi**：在手表 **设置 → Wi-Fi 网络** 配网（或连接设备热点配网），连接成功后在 **设置 → 关于本机** 查看设备局域网 IP。
2. **打开 Web 总控台**：同一局域网下的手机或电脑浏览器访问 `http://<设备IP>`（或 `http://<设备IP>:8080`）。
3. **申请并填写彩云天气免费 API Key**：
   - 打开彩云科技开发者平台：👉 **[https://platform.caiyunapp.com/](https://platform.caiyunapp.com/)**（Web 总控台「系统配置」页内亦提供直达按钮与分步引导）
   - 注册/登录后进入控制台 → 创建应用（个人免费额度即可满足手表实时刷新需求）
   - 复制生成的 `Token` 粘贴到 Web 总控台 **系统配置 → 彩云天气 API Key** 并点击保存，手表将立即刷新天气数据。

> [!TIP]
> **重新烧录固件需要重填 Key 吗？—— 不需要！**
> Web 总控台保存的所有 API Key、城市列表、主题选择、闹钟及 Wi-Fi 凭据均存储在独立的 `nvs` 分区（`0x9000`）。日常执行 `idf.py flash` / `app-flash` / `esptool write-flash 0xb0000` 均**不会擦除 `nvs` 分区**，一次配置即可在后续固件升级中永久保留（仅在主动执行 `idf.py erase-flash` 清空整片 Flash 时才需重新填写）。

---

## 📜 许可协议与非商用声明

- **本项目原创代码、UI 设计、模拟器与文档**：采用 **[PolyForm Noncommercial License 1.0.0](LICENSE)** 协议开源。
  - ✅ **允许**：个人学习、DIY 制作、非商业研究、个人非盈利二次开发与分享（须保留原作者署名与本协议）。
  - ❌ **禁止**：任何形式的商业用途，包括但不限于预装销售硬件、付费固件/付费课程打包、商业产品集成、企业内部商业部署或商业服务提供。如有商业合作或授权需求，请联系仓库作者获取书面授权。
- **上游与第三方组件声明**：本仓库基于 Espressif Systems 的 `ESP-Brookesia`（**Apache License 2.0**，详见 [`brookesia-s31/license.txt`](brookesia-s31/license.txt)）及 ESP-IDF 生态组件开发，完整版权与许可归属请查阅 [`NOTICE`](NOTICE)。
