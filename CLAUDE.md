# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project

M5Stack Tab5 (ESP32-P4, 720x1280 portrait touch panel, 32 MB PSRAM) firmware:
Japanese station search via the TrainLCD GraphQL API, plus an E531-style
two-row LED guidance display simulator with a real-time auto-run mode.
Code comments are written in Japanese — keep that style.

## Commands

`pio` may not be on PATH; use `~/.platformio/penv/bin/pio`.

```sh
# One-time setup (include/app_config.h is gitignored — WiFi credentials)
cp include/app_config.h.example include/app_config.h

# Build
pio run

# Build + flash (device appears as /dev/ttyACM0)
pio run -t upload --upload-port /dev/ttyACM0
```

There are no automated tests; verification is build + flash + serial log +
looking at the screen.

Flashing/serial quirks (USB-CDC on boot):
- The first upload attempt often fails with a transient port error; waiting
  ~8 s and retrying almost always succeeds.
- Opening the port (`stty`/`cat`) can toggle DTR/RTS and reset the device,
  and the port disappears/reappears across resets. Capture logs with a
  reopen-retry loop, and stop any capture process before uploading.
- Crash backtraces show flash-mapped addresses (0x4000xxxx); resolve them with
  `~/.platformio/packages/toolchain-riscv32-esp/bin/riscv32-esp-elf-addr2line
  -e .pio/build/esp32p4_pioarduino/firmware.elf -f -C <addr>`.

## Architecture

One screen = one file under `src/`, coordinated through `src/app.h`:

- `app.h` declares shared constants, the `Screen` enum, `extern` globals, and
  every screen's public API. All cross-module globals are *defined* in
  `app_common.cpp`; module-private state stays `static` inside its own .cpp.
- `main.cpp` only owns `setup()`/`loop()` and dispatches touch events to the
  active screen's `xxxHandleTouch()` based on `currentScreen`.
- Screen flow: search → detail → line stops → direction picker → LED display.
  Each transition function (`openStationDetail`, `openLineStations`,
  `openLedDisplay(lineName, lineRoman, destEnd)`) fetches into a shared
  PSRAM-backed `JsonDocument` cache (`groupedDoc`, `detailDoc`, `lineDoc`,
  `estDoc`/`estDocRev`) that later screens read without re-fetching. The LED
  screen remembers `ledReturnScreen` to restore the right screen on close.
- All large JSON uses `psramAlloc` (custom ArduinoJson allocator).

### TrainLCD API (`gql-stg.trainlcd.app`)

GraphQL query strings live next to the screen that uses them. The staging API
supports introspection — verify field/arg names with `curl` before use (e.g.
the arg is `transportType: RailAndBus`, not `transportationType`). Queries
pass `transportType: RailAndBus`; bus lines are filtered out again for the
LED transfer announcements via `line.transportType == "Bus"`.

### LED screen (`led_screen.cpp`, the biggest module)

- Rotates to landscape; two 32-dot rows fill the whole screen (dot pitch
  derived from screen height). Text is drawn at 1 px = 1 dot into a 4-bit
  canvas whose pixel *values are color indices* (`LED_IDX_*`), expanded to
  circles through `LED_PALETTE` at render time — this is how one row mixes
  green labels and orange station names.
- Upper row is static (never scrolls): fixed-width prefix block (次は/まもなく
  diagonal or 2x2 quarter-size chars; none while stopped), station name
  centered in the remaining width, horizontally condensed only when too wide
  (numbering row exempt from condensation). Cycles kanji→katakana→English.
- Lower row always scrolls: each message is pre-rendered once into a wide
  PSRAM "strip" sprite (`ledBuildStrip`), so a frame is a single clipped
  `pushSprite`; scroll position catches up to real time by whole dots
  (`ledScrollAdvance`). Never render per-dot per-frame — that was the
  original jerky implementation.
- Auto-run (`ledAutoUpdate`): `estimateArrivalTimes` cumulative minutes vs
  `millis()` elapsed decides the target stop and state
  (0=次は, 1=まもなく ≤40 s before arrival, 2=ただいま until departure, with a
  20 s minimum dwell). At the terminus it swaps to the pre-fetched reverse
  route (`estDocRev`) and ping-pongs forever. Station info and transfer
  strings are re-derived from `lineDoc` on each leg change.

## Hard-won constraints (do not regress)

- **Never call `fillSprite`/wide `fillRect` on a wide PSRAM sprite.**
  LovyanGFX `alloca`s one row (width × bytes) on the stack for non-DMA
  sprites; a 10k-px-wide strip overflows the 16 KB loop stack instantly
  (hardware "Stack protection fault"). `createSprite` already zero-fills.
  Narrow draws like `fillCircle` are fine.
- `SET_LOOP_TASK_STACK_SIZE(16 * 1024)` in `main.cpp` is required; deep
  GFX+JSON call chains overflow the default 8 KB. Don't put `M5Canvas`
  objects on the stack in those paths either.
- Colors passed as `uint32_t` are RGB888 to LovyanGFX — returning RGB565
  constants like `TFT_WHITE` (0xFFFF) from color helpers renders cyan.
- Fonts lack macron glyphs (Ō, ū); every roman string from the API must go
  through `stripMacrons` before display. Kana are always 3 UTF-8 bytes —
  the flick keyboard and LED prefix code rely on that.
- Tab5 WiFi goes through the ESP32-C6 over SDIO (`WiFi.setPins` in
  `connectWiFi`); `postGraphQL` may reconnect and disable the keyboard, so
  callers re-enable it with `setKeyboardEnabled(true)` afterwards.
