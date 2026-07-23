# ESP32-S3-Touch-LCD-1.46B MP3 Player -- Fixes & Commands

Everything I changed to get this board playing music with a stable display,
plus the exact commands to build/flash/debug. Written so it can all be
reproduced from scratch.

---

## TL;DR -- the one thing that matters most

The board works **only** on **Arduino core 3.1.1 / ESP-IDF 5.3**. This single
line in `platformio.ini` is load-bearing:

```ini
platform = https://github.com/pioarduino/platform-espressif32/releases/download/53.03.11/platform-espressif32.zip
```

- `55.03.39` (core 3.3 / IDF 5.5) -> display **shimmers**
- `53.03.13` (core 3.1.3) -> display OK but **audio (I2S) broken**
- `53.03.11` (core 3.1.1) -> **both work**for  (top of Waveshare's supported range)

The C++ code is identical across all three -- only the toolchain version differs.

---

## Everyday commands

This project uses an **isolated PlatformIO on Python 3.12** (see "Toolchain
setup" below), so always drive it through the wrapper `./pio.sh`:

```bash
cd ~/Documents/Projects/mp3

./pio.sh run                                          # build
./pio.sh run -t upload --upload-port /dev/cu.usbmodem1101   # build + flash
./pio.sh device monitor                               # serial monitor (115200)
```

`pio.sh` just sets `DYLD_LIBRARY_PATH` (for the expat fix) and calls the
Python-3.12 PlatformIO at `~/.pio-py312/bin/pio`.

Serial port for this board: **`/dev/cu.usbmodem1101`** (USB-Serial/JTAG).

---

## Hardware (all onboard, pins verified vs Waveshare schematic)

- **MCU:** ESP32-S3R8 - 8 MB PSRAM - 16 MB flash
- **Display:** SPD2010, 412x412 round IPS, **QSPI** -- CS21 SCK40 D0=46 D1=45 D2=42 D3=41, TE18, backlight GPIO5
- **Audio:** PCM5101 I2S DAC -> amp -> speaker -- DOUT47 BCLK48 LRC38
- **microSD:** SD_MMC 1-bit -- CLK14 CMD17 D0=16, **mode line via I/O expander**
- **I2C bus** (SCL10 SDA11): touch, IMU, RTC, **TCA9554 expander @ 0x20**

### TCA9554 expander pins (1.46**B** board)
| Pin | Function |
|-----|----------|
| EXIO2 | LCD reset |
| **EXIO3** | **SD "D3/mode" line** (B board -- non-B code uses EXIO4!) |
| EXIO4 | IMU_INT2 |

---

## The problems we hit, and the fixes

### 1. Display shimmer / flicker
- **Cause:** ESP-IDF 5.5's `esp_lcd`/GDMA path drives the SPD2010 with a subtle
  shimmer. Not the code -- identical code is stable on IDF 5.3.
- **Fix:** pin toolchain to IDF 5.3 (`53.03.11`). Also: the panel must be
  **re-pushed continuously** or it shimmers even on 5.3 (see #5).

### 2. No audio (I2S DMA fails)
- **Symptom:** `gdma: user context not in internal RAM` -> `i2s_init_dma_intr:
  Register tx callback failed` -> `i2s_channel_write: channel is not enabled`.
- **Cause:** a regression **introduced in Arduino core 3.1.2** -- with PSRAM on
  and `CONFIG_I2S_ISR_IRAM_SAFE` off, the I2S channel handle lands in PSRAM and
  GDMA rejects it. Works on core **<= 3.1.1**.
- **Fix:** core **3.1.1** (`53.03.11`) + Waveshare's bundled **ESP32-audioI2S
  v2.0.0** (in `lib/`; git-master needs a newer core and won't compile here).

### 3. SD card never detected (`0x107` timeout)
- **Cause A:** wrong expander pin. Waveshare's code enables SD via **EXIO4**,
  but the **1.46B** schematic puts SD on **EXIO3** (EXIO4 is IMU_INT2).
- **Cause B:** the card simply wasn't seated in the board's slot.
- **Fix:** use **EXIO3** (code auto-tries EXIO3 then EXIO4), and physically
  click the microSD into the board. Also `format_if_mount_failed = false` so a
  bad mount never wipes the card, and release the expander line on failure so a
  missing card doesn't disturb the display.

### 4. Scratchy audio
- **Cause:** the display refresh (~15 ms full-frame push) ran in `loop()` and
  starved `audioPlayer.loop()` -> I2S buffer underruns.
- **Fix:** see #5.

### 5. Display needs refresh AND audio needs the CPU -- dual-core split
- The SPD2010 shimmers if not re-pushed continuously, but continuous refresh in
  the main loop starves audio.
- **Fix:** refresh the panel in a **task pinned to core 0**; keep
  `audioPlayer.loop()` on core 1. Different peripherals (SPI2 vs I2S) -> no
  contention. Clean audio + stable display.

---

## Toolchain setup (one-time, already done)

The stock PlatformIO on my Mac ran on **Python 3.9**, too old for the ESP32
core-3.x tooling (needs 3.10+). Homebrew's Python 3.12 was also broken (its
`pyexpat` linked against a stale system `libexpat`). Fixes:

```bash
# 1. Repair Homebrew's expat (Python 3.12 needs its newer symbols)
brew install expat

# 2. Create an isolated PlatformIO on Python 3.12 (leaves ~/.platformio alone)
python3.12 -m venv --without-pip ~/.pio-py312
DYLD_LIBRARY_PATH=/opt/homebrew/opt/expat/lib ~/.pio-py312/bin/python -m ensurepip
~/.pio-py312/bin/python -m pip install platformio
```

`DYLD_LIBRARY_PATH=/opt/homebrew/opt/expat/lib` points that Python at the fixed
expat; `pio.sh` sets it automatically.

> Note: mid-session, macOS TCC briefly locked reads of `~/Documents`, so the
> project was rebuilt in `~/mp3` and later copied back here once access
> returned. If reads ever fail with "Operation not permitted", grant your
> terminal Full Disk Access (System Settings > Privacy & Security).

---

## Identify / low-level flashing (bundled esptool)

```bash
# Detect chip / MAC
~/.platformio/packages/tool-esptoolpy/esptool.py --port /dev/cu.usbmodem1101 chip_id
```
