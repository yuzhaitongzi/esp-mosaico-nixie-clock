# ESP-Mosaico 辉光管时钟 (Nixie Clock)

一款专为 **ESP32-S31 ESP-Mosaico**（`480 × 480` 2.16 英寸 QSPI CO5300 AMOLED 屏幕、BMI270 IMU、硬币式振动马达、Wi-Fi）打造的写实风程序化辉光管时钟。

所有辉光管、阴极灯丝堆叠层、六边形阳极金属网、HDR 等离子体泛光、硼硅酸盐玻璃反光以及桌面镜面反射，均在纯 `#000000` AMOLED 黑底上通过 C 语言 + PSRAM 精灵缓存程序化实时渲染而成。

<p align="center">
  <img src="docs/images/clock_r1999.png" width="220" alt="辉光管时钟" />
  <img src="docs/images/menu_pomo.png" width="220" alt="番茄专注" />
  <img src="docs/images/menu_style.png" width="220" alt="风格定制" />
</p>
<p align="center">
  <img src="docs/images/menu_time.png" width="220" alt="时间与亮度" />
  <img src="docs/images/menu_wifi.png" width="220" alt="无线校时" />
</p>

## 功能特性

- **写实程序化辉光管渲染器** ([nixie_renderer.c](components/app_nixie/nixie_renderer.c))
  - 纯净 `#000000` AMOLED 黑底背景（采用 Bayer 抖动 RGB565 处理，精准保留 `0x0000` 纯黑像素）。
  - 10 层未点亮阴极灯丝堆叠、六边形阳极金属网、HDR 可分离高斯等离子体泛光、可选汞蒸气蓝紫色底座微光、细腻的氖气微弱闪烁，以及复古微拱形硼硅酸盐玻璃管身。
  - **2 种布局**：带桌面镜面反射的对称 4 管横列台式布局（`横列倒影`）与 2×2 矩阵布局（`2×2 矩阵`）。
  - **3 套主题与 3 种阴极字体**：`重返 1999`（`1999 纤丝`）、`命运石之门`（`IN-14`，还原经典的上下翻转数字 `2` 作为 `5` 及直杆 `1` 造型）以及 `极简纯粹`（`IN-18`）。
- **番茄专注计时器（`番茄专注`）**
  - 内置 `5 / 25 / 45 分钟` 预设，直接在辉光管上以 `MM:SS` 实时倒计时，并配有琥珀色细线进度条。
  - 点击表盘即可暂停/继续；计时结束时触发 4 次强力全功率触觉振动提醒（`260 ms × 4`）。
- **摇一摇世界线跃迁（`摇一摇世界线跃迁`）**
  - 基于 BMI270 IMU 的晃动检测（[app_imu_shake.c](components/app_nixie/app_imu_shake.c)），摇晃即可触发自左向右错峰跳动的《命运石之门》世界线变动率探测仪动画（`1.048`、`0.571`、`1.130`、`0.409`、`0.337`、`0.523`、`0.000`），并配有独立发光的小数点玻璃泡。
- **设备端 Wi-Fi 配网与 SNTP 自动校时（`无线校时`）**
  - 直接在 Mosaico 触摸屏上扫描附近的 2.4 GHz 网络，使用内置的无边框深色全键盘/符号键盘输入密码，凭据保存至 NVS，并通过 SNTP 自动校时（`ntp.aliyun.com`、`ntp.tencent.com`、`pool.ntp.org`）。
- **无边框纯黑 AMOLED 菜单**
  - 5 页横向滑动切换（`时钟` → `番茄专注` → `风格定制` → `时间与亮度` → `无线校时`），支持 3 档硬件级 OLED 亮度调节（`35% / 75% / 100%`），所有设置均完整持久化至 NVS。

## 项目结构

```text
nixie_clock/
├── main/                   # ESP-IDF 入口文件、ESP-Iris OTA 与调试 RPC
├── components/
│   ├── app_nixie/          # 可移植 C 语言 UI 控制器、程序化辉光管渲染器
│   │   ├── ui/main.json    #   GSP 场景定义（5 个页面 + 密码键盘）
│   │   ├── host/           #   macOS/PC 端 GSP 模拟器适配器
│   │   └── assets/         #   Noto Sans SC 字体 (SIL OFL 1.1) 与画布占位符
│   ├── app_config/         # 共享的 Vibe Mode Wi-Fi 凭据读取器
│   └── app_display/        # ESP-Mosaico CO5300 QSPI AMOLED 显示适配器
├── partitions.csv          # 16 MB Flash 分区表（兼容 Vibe Mode）
├── sdkconfig.defaults      # 基础 ESP32-S31 / ESP-Iris / PSRAM 默认配置
└── sdkconfig.nixie.defaults# Bootloader 大小、SNTP 服务器及 Iris RPC 槽位配置
