# TAB5Firmware

A station search and train LED sign simulator firmware for the M5Stack Tab5
(ESP32-P4). Search Japanese railway stations with an on-screen flick keyboard,
browse lines and stops, and turn the tablet into a JR E531-style two-row LED
guidance display that "drives" the line in real time.

Station data is provided by the [TrainLCD](https://trainlcd.app) GraphQL API.

## Features

- **Station search** — Hiragana flick keyboard (dakuten/handakuten/small-kana
  cycling), searches stations via the TrainLCD API and groups results by
  station group. Rail and bus lines are shown as colored badges.
- **Station detail** — Address, coordinates, three-letter code, and all
  serving lines with station numbering chips.
- **Line stops** — Ordered stop list of a selected line with numbering chips
  and drag scrolling.
- **E531-style LED display** — Tap "Play" to rotate into landscape and render
  a full-screen two-row LED dot-matrix panel:
  - Upper row: "次は" (Next) + station name, cycling kanji → katakana →
    English with numbering, using a Mincho font for an authentic look.
  - Lower row: continuously scrolling destination and transfer announcements
    in Japanese and English.
  - Long names are horizontally condensed instead of scrolled, like real
    displays.
- **Auto-run simulation** — Using `estimateArrivalTimes`, the display advances
  through stations in real time: "次は" (next) → "まもなく" (soon, 40 s before
  arrival) → "ただいま" (now stopping), with a minimum dwell per station, and
  turns back at the terminus to run the opposite direction forever.
- **Direction picker** — Choose which end of the line to head for before the
  LED display starts.

## Hardware

- [M5Stack Tab5](https://docs.m5stack.com/en/core/Tab5) (ESP32-P4, 720x1280
  IPS touch display, 32 MB PSRAM, ESP32-C6 Wi-Fi co-processor)

## Building

This is a [PlatformIO](https://platformio.org/) project using the
[pioarduino](https://github.com/pioarduino/platform-espressif32) Arduino core
for ESP32-P4.

1. Copy the config template and fill in your credentials:

   ```sh
   cp include/app_config.h.example include/app_config.h
   ```

   Edit `include/app_config.h` to set your Wi-Fi SSID/password and the
   TrainLCD API endpoint.

2. Build and upload:

   ```sh
   pio run -t upload
   ```

3. (Optional) Monitor serial output at 115200 baud:

   ```sh
   pio device monitor
   ```

## Source layout

| File | Role |
| --- | --- |
| `src/app.h` | Shared types, constants, global state, and screen APIs |
| `src/app_common.cpp` | Shared globals, status bar, text/color utilities, Wi-Fi and GraphQL client |
| `src/search_screen.cpp` | Flick keyboard, station search, and result list |
| `src/detail_screen.cpp` | Station detail screen |
| `src/line_screen.cpp` | Line stop list and direction picker |
| `src/led_screen.cpp` | LED sign rendering and the auto-run simulation |
| `src/main.cpp` | Entry point and per-screen touch dispatch |

## Implementation notes

- Large JSON responses are stored in PSRAM via a custom ArduinoJson allocator.
- Scrolling text is pre-rendered into a wide PSRAM sprite ("strip") once per
  message, so each animation frame is a single clipped `pushSprite`.
- Avoid full-width `fillSprite`/`fillRect` on wide PSRAM sprites: LovyanGFX
  internally `alloca`s one row (width × 2 bytes) on the stack, which overflows
  the loop task stack. `createSprite` already zero-fills the buffer.

## License

MIT — see [LICENSE](LICENSE).
