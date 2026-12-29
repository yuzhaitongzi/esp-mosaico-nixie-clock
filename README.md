# ESP-Mosaico Nixie Clock (辉光管时钟)

A photorealistic procedural Nixie tube clock designed for the **ESP32-S31 ESP-Mosaico** (`480 × 480` 2.16" QSPI CO5300 AMOLED, BMI270 IMU, coin-motor haptics, Wi-Fi).

All Nixie tubes, cathode filament stacks, hexagonal anode mesh, HDR plasma bloom, borosilicate glass reflections, and desktop mirror reflections are rendered procedurally in C + PSRAM sprite caches on pure `#000000` AMOLED black.

<p align="center">
  <img src="docs/images/clock_r1999.png" width="220" alt="Nixie Clock" />
  <img src="docs/images/menu_pomo.png" width="220" alt="Pomodoro Focus" />
  <img src="docs/images/menu_style.png" width="220" alt="Style Customizer" />
</p>
<p align="center">
  <img src="docs/images/menu_time.png" width="220" alt="Time & Brightness" />
  <img src="docs/images/menu_wifi.png" width="220" alt="Wi-Fi NTP Sync" />
</p>

## Features

- **Photorealistic Procedural Nixie Renderer** ([nixie_renderer.c](components/app_nixie/nixie_renderer.c))
  - Pure `#000000` AMOLED black background (Bayer-dithered RGB565 preserving exact `0x0000` pixels).
  - 10-layer unlit cathode stack, hexagonal anode wire mesh, HDR separable Gaussian plasma bloom, optional mercury blue-violet base glow, subtle neon gas flicker, and vintage soft-arched borosilicate glass tubes.
  - **2 Layouts**: Symmetrical 4-tube horizontal console with desktop mirror reflection (`横列倒影`) & 2×2 matrix (`2×2 矩阵`).
  - **3 Themes & 3 Cathode Fonts**: `重返 1999` (`1999 纤丝`), `命运石之门` (`IN-14`, including the authentic vertically-flipped `2` as `5` and stem `1`), and `极简纯粹` (`IN-18`).
- **Pomodoro Focus Timer (`番茄专注`)**
  - `5 / 25 / 45 min` presets rendered live as `MM:SS` directly on the Nixie tubes with an amber progress hairline.
  - Tap the clock face to pause/resume; triggers a strong 4-pulse full-strength haptic alarm (`260 ms × 4`) upon completion.
- **Shake-to-Divergence Meter (`摇一摇世界线跃迁`)**
  - BMI270 IMU shake detection ([app_imu_shake.c](components/app_nixie/app_imu_shake.c)) triggers a staggered left-to-right Steins;Gate Divergence Meter jump (`1.048`, `0.571`, `1.130`, `0.409`, `0.337`, `0.523`, `0.000`) with a dedicated glowing decimal bulb.
- **On-Device Wi-Fi Provisioning & SNTP Auto Time Sync (`无线校时`)**
  - Scan nearby 2.4 GHz networks directly on the Mosaico touchscreen, enter passwords with the built-in frameless dark QWERTY/symbol keyboard, save credentials to NVS, and automatically sync time via SNTP (`ntp.aliyun.com`, `ntp.tencent.com`, `pool.ntp.org`).
- **Frameless Pure-Black AMOLED Menus**
  - 5-page horizontal swipe (`时钟` → `番茄专注` → `风格定制` → `时间与亮度` → `无线校时`), 3-level hardware OLED brightness (`35% / 75% / 100%`), and full NVS persistence.

## Project Structure

```text
nixie_clock/
├── main/                   # ESP-IDF entry point, ESP-Iris OTA & debug RPCs
├── components/
│   ├── app_nixie/          # Portable C UI controller, procedural Nixie renderer,
│   │   ├── ui/main.json    #   GSP scene definition (5 pages + password keyboard)
│   │   ├── host/           #   macOS/PC GSP simulator adapter
│   │   └── assets/         #   Noto Sans SC (SIL OFL 1.1) & canvas placeholder
│   ├── app_config/         # Shared Vibe Mode Wi-Fi credential reader
│   └── app_display/        # ESP-Mosaico CO5300 QSPI AMOLED display adapter
├── partitions.csv          # 16 MB Flash partition table (Vibe Mode compatible)
├── sdkconfig.defaults      # Base ESP32-S31 / ESP-Iris / PSRAM defaults
└── sdkconfig.nixie.defaults# Bootloader size, SNTP servers, and Iris RPC slots
```

## Build & Run

This application is built inside the **ESP-Mosaico** workspace (`esp-mosaico-vibe`) with ESP-IDF (`esp32s31` target) and `mosaico.py`.

### 1. Place inside `esp-mosaico-vibe/projects/`

```bash
git clone https://github.com/yuzhaitongzi/esp-mosaico-nixie-clock.git esp-mosaico-vibe/projects/nixie_clock
```

### 2. Preview in macOS / PC GSP Simulator

```bash
cd esp-mosaico-vibe
python mosaico.py project sim --project projects/nixie_clock --interactive
```

### 3. Build & Deploy to ESP-Mosaico

```bash
cd esp-mosaico-vibe
python mosaico.py iris system-update --project projects/nixie_clock
```

## Disclaimer & Licenses

- **Source Code**: Licensed under the [Apache License 2.0](LICENSE).
- **Font**: Uses [Noto Sans SC](components/app_nixie/assets/fonts/OFL.txt) under the SIL Open Font License 1.1.
- **Fan Tribute Notice**: Theme names and Divergence Meter Easter eggs inspired by *Reverse: 1999* and *Steins;Gate* are unofficial fan tributes; no copyrighted artwork, audio, or third-party game assets are included in this repository.
