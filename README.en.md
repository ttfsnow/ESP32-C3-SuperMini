[简体中文](README.md) | English

# ESP32-C3-EPD · ESP-IDF v6.1 Firmware

An ESP-IDF v6.1 e-paper project built on the **ESP32-C3 Super Mini** dev board plus an
**e-paper driver board** (supports 24/26/34P FPC, CS1/CS2). One firmware image provides
WiFi / Web Bluetooth host pages, on-device calendar and weather, and a battery task loop.

## 1. Overview

| Item                | Description                                                                                                                                                                                                                                                                    |
| ------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| Framework           | **ESP-IDF v6.1 (C)**, verified locally with `D:\ProgramFiles\esp\v6.1\esp-idf`                                                                                                                                                                                                |
| Hardware            | **ESP32-C3 Super Mini** + e-paper driver board (4 MB Flash, native USB Serial/JTAG)                                                                                                                                                                                            |
| Supported panels    | 12 panel configurations: 4.2" 400×300 tri-color (SSD1619 / UC8176 / SSD1683 / Hanshu), 2.13" 104×212 / 128×250, 2.66" 152×296, 2.9" 128×296, 4.37" 368×512, etc.                                                                                                              |
| Single firmware     | **WiFi and BLE run simultaneously** (inside the provisioning window)                                                                                                                                                                                                           |
| WiFi host page      | Built-in web UI: image upload, scale/rotate/dither/tri-color detection, text, QR codes, templates, settings, provisioning; auto-adapts size and tri-color rendering to the device panel                                                                                        |
| BLE host page       | **Web Bluetooth web app**: images (with dither strength), text, QR codes, templates, drawing board, provisioning, clear, sleep, reboot                                                                                                                                         |
| On-device calendar  | 4.2" 400×300 uses the J-Calendar layout, other sizes use adaptive layouts; supports lunar calendar, solar terms/festivals, QWeather, class schedule, countdown                                                                                                                |
| Battery operation   | **v2.4.0 battery task loop**: power-on/RST opens a 5-minute provisioning window (AP + BLE); afterwards daytime light sleep (BLE online during the "daytime BLE window", default 8:00–23:00), deep sleep at night, wake at 3:00 to refresh calendar and weather (skipped when the screen holds a user-uploaded image, see section 5) |
| Screen storage      | 8 flash slots for image slideshow, auto-advancing on an interval during the daytime BLE window                                                                                                                                                                                 |

> Color polarity can be toggled. If red/black come out inverted or nothing renders at all, switch panel/polarity on the web page "Settings" and reboot.

## 2. Directory Layout

```
ESP32-C3-EPD/
├── CMakeLists.txt
├── sdkconfig.defaults
├── partitions.csv
├── main/                       # application entry point
├── components/
│   ├── epd/                    # e-paper drivers (UC8176 / SSD1619 / SSD1683 / UC8151 / SSD1680 / UC1675)
│   ├── app_core/               # NVS config, shared refresh buffer, refresh task
│   ├── power_manager/          # battery task loop: provisioning window / daytime light sleep / night deep sleep / 3:00 calendar refresh
│   ├── wifi_portal/            # AP + STA + HTTP API + built-in web page (AP/STA can be started/stopped separately)
│   ├── ble_link/               # NimBLE NUS service + binary transfer protocol
│   ├── calendar/               # on-device calendar rendering (u8g2 bitmap fonts + lunar calendar + weather)
│   │                           #  calendar_42.c = 4.2" 400x300 J-Calendar replica layout
│   ├── calendar_service/       # SNTP time sync + QWeather HTTPS + auto refresh task
│   ├── json/                   # bundled cJSON (no component manager dependency)
│   └── web_assets/             # copies host/ble pages into the firmware (HTTP mode), see its CMakeLists
├── host/ble/                   # Bluetooth web host page (Web Bluetooth)
└── docs/                       # documentation images / host page screenshots
```

## 3. Hardware and Pins

Currently supported hardware: **ESP32-C3 Super Mini** dev board (4 MB Flash, single USB-C, native USB Serial/JTAG console)
+ **e-paper driver board** (pin header silkscreen: `GND / 3V3 / SCK / SDA / RST / DC / CS1 / BUSY / CS2`).

![ESP32-C3 Super Mini dev board](docs/screenshots/board.jpg)

*ESP32-C3 Super Mini dev board (front / back).*

![ESP32-C3 Super Mini pinout](docs/screenshots/board-pinout.jpg)

*ESP32-C3 Super Mini pinout: left side holds power, ADC and GPIO0–GPIO4; right side holds SPI (GPIO6/7), I2C (GPIO8/9) and UART (GPIO20/21).*

| Driver board silkscreen | Super Mini label | ESP32-C3 GPIO | Notes                             |
| ----------------------- | ---------------- | ------------- | --------------------------------- |
| GND                     | G                | —             | Common ground, required           |
| 3V3                     | 3V3              | —             | Powers the driver board; do NOT use 5V |
| SCK                     | 4 (SCK)          | GPIO4         | SPI clock                         |
| SDA (DIN)               | 6 (MOSI)         | GPIO6         | SPI data out (MOSI)               |
| CS / CS1                | 7 (SS)           | GPIO7         | SPI chip select                   |
| RST                     | 10               | GPIO10        | Hardware reset                    |
| DC                      | 3                | GPIO3         | Data/command select               |
| BUSY                    | 1                | GPIO1         | Busy status input                 |

Wiring notes:

- The driver board uses **CS1** by default; `CS2` is the second chip select for dual-IC panels. Single-IC panels leave it unconnected; dual-IC panels either bridge CS1/CS2 or drive them separately.
- These pins avoid the C3 strapping pins (GPIO2/8/9), the USB pins (GPIO18/19) and the UART0 pins (GPIO20/21).
  The Super Mini's onboard LED is on GPIO8 (unused).
- The Super Mini has no dedicated RST button: unplugging and replugging USB (power cycle) is equivalent to RST and reopens the 5-minute provisioning window.
- The console is configured as USB Serial/JTAG (`CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y`), so the same USB-C cable handles both flashing and logs;
  it enumerates as `USB Serial Device (COM11)` on this machine.

![Driver board and e-paper FPC connection](docs/screenshots/epaper-fpc-connection.jpg)

*E-paper driver board and FPC ribbon connection: the component side is the driver board front, the display side is the panel front. Insert the ribbon and close the black latch; orient the gold fingers as shown in the image — do not insert it reversed or the panel may be damaged.*

Pins can be changed in `idf.py menuconfig → EPD application`; defaults match `sdkconfig.defaults`.

### Supported Panel Configurations

| ID | Panel                                    | Resolution | Colors     | Controller      |
| -- | ---------------------------------------- | ---------- | ---------- | --------------- |
| 0  | 4.2" Hanshu tri-color                    | 400×300    | B/W/Red    | UC8176 compatible |
| 1  | 4.2" tri-color                           | 400×300    | B/W/Red    | SSD1683 compatible |
| 2  | 2.13" tri-color (old EPD213R variant)    | 104×212    | B/W/Red    | UC8176          |
| 3  | 2.66" tri-color                          | 152×296    | B/W/Red    | UC8176          |
| 4  | 2.13" B/W                                | 128×250    | B/W        | SSD1680         |
| 5  | 2.9" B/W                                 | 128×296    | B/W        | SSD1680         |
| 6  | 4.37" tri-color (experimental)           | 368×512    | B/W/Red    | UC8176          |
| 7  | 2.13" tri-color (another variant)        | 128×250    | B/W/Red    | UC8151 / SE2213 |
| 8  | **2.13" tri-color (factory default)**    | 104×212    | B/W/Red    | UC8151          |
| 9  | 2.13" tri-color                          | 128×250    | B/W/Red    | UC1675 / SSD1675B |
| 10 | 4.2" tri-color (SSD1619)                 | 400×300    | B/W/Red    | SSD1619         |
| 11 | 4.2" tri-color (UC8176 / GDEW042Z15)     | 400×300    | B/W/Red    | UC8176          |

The default lives in `main/Kconfig.projbuild → EPD_DEFAULT_PANEL_ID` (factory default ID 8, 2.13" 104×212 UC8151),
and can also be changed on the WiFi/BLE settings page; rebooting is required after switching panels.
The BLE host settings page lists all 12 panels and reads the device's current panel on connect, so it does not only show 4.2".

The tested device currently uses **ID 1 (4.2" 400×300 SSD1683)**; configuration is kept in NVS.
For 4.2" tri-color panels pick by silkscreen/part number: **SSD1619 → ID 10** (BUSY high = busy),
**UC8176 / GDEW042Z15 → ID 11** (BUSY low = busy); Hanshu panels still use ID 0.
If colors are inverted, switch "color polarity" on the settings page.

## 4. Build and Flash

```powershell
# Use the ESP-IDF v6.1 environment (already installed locally)
. C:\Espressif\tools\Microsoft.v6.1.PowerShell_profile.ps1

cd C:\Users\Administrator\Desktop\python\ESP32-C3-EPD
idf.py set-target esp32c3
idf.py build
idf.py -p COMx flash monitor
```

### 4.1 Building a Full Device Image

`build/esp32c3_epd.bin` is **only the application firmware**, flashed at `0x10000`. A new device needs
the bootloader (`0x0`), partition table (`0x8000`) and application firmware together.

Build the default merged image:

```powershell
idf.py merge-bin
```

Output:

```text
build/merged-binary.bin
```

Build a fixed 4 MB full-device image suitable for new devices / mass programming:

```powershell
# merge-bin's -o is relative to the build/ directory; the file lands under build/
idf.py merge-bin -o esp32c3_epd_full_4mb.bin --pad-to-size 4MB
```

Result:

```text
build/esp32c3_epd_full_4mb.bin
```

### 4.2 Flashing a New Device

Recommended: erase the chip with `erase-flash` first, then flash the full image:

```powershell
idf.py -p COM11 erase-flash

esptool.py --chip esp32c3 -p COM11 -b 460800 write_flash `
  --flash_mode dio --flash_freq 80m --flash_size 4MB `
  0x0 build/esp32c3_epd_full_4mb.bin
```

Where:

- `esp32c3_epd_full_4mb.bin` already contains bootloader, partition table and application firmware;
- the flash address must be **`0x0`**;
- replace `COM11` with your actual serial port.

> **Upgrading an existing device**: the full image writes from `0x0`, so the NVS area is filled with `0xFF`
> and WiFi settings, panel type, color polarity etc. are wiped.
> To upgrade only the application while keeping configuration, use:
>
> ```powershell
> idf.py -p COM11 flash
> ```
>
> or flash the app only:
>
> ```powershell
> esptool.py --chip esp32c3 -p COM11 -b 460800 write_flash 0x10000 build/esp32c3_epd.bin
> ```

This project does not depend on the ESP-IDF component manager; cJSON is bundled, so it builds offline.

> If CMake is blocked by the IDF git submodule check in a restricted environment (sandbox/CI), set:
> `IDF_SKIP_CHECK_SUBMODULES=1` and `IDF_COMPONENT_MANAGER=0`, then run `idf.py build`.
> If the ccache directory is not writable, also set `IDF_CCACHE_ENABLE=0` and `CCACHE_DISABLE=1`.

Verified on ESP-IDF v6.1 locally (v2.4.0 battery build):

- `idf.py build` passes and produces `build/esp32c3_epd.bin`;
- application image is about **1.94 MB**, leaving about **35%** free in the `factory` partition (the calendar bitmap fonts account for most of it);
- DRAM usage is about **43.5%** (140 KB / 321 KB), roughly 177 KB still available.

Battery-build related settings in `sdkconfig.defaults`: `CONFIG_PM_ENABLE` + tickless idle (automatic light sleep),
CPU fixed at 80 MHz, BLE controller modem sleep; mbedTLS SHA/AES/MPI hardware acceleration is disabled
(concurrent WiFi/BT interrupts occasionally trigger `PSA_ERROR_INVALID_SIGNATURE` in the hardware accelerators;
weather is fetched only once or twice a day, so the CPU cost of pure-software TLS is negligible).

Partition table for 4 MB Flash: `nvs` 24 KB, `phy_init` 4 KB, `factory` 3 MB, `slideshow` 960 KB
(frame storage for the 8 slideshow slots).

## 5. WiFi Usage

### 5.1 Battery Task Loop (power_manager, since v2.3.0)

The device **no longer keeps an AP open permanently**; it runs the following task loop (local time, timezone configurable):

| Phase                          | Behavior                                                                                                                                        |
| ------------------------------ | ----------------------------------------------------------------------------------------------------------------------------------------------- |
| Power-on / press RST           | Opens a **5-minute provisioning window**: AP `iDevice_XXXX` + BLE available simultaneously for provisioning, image upload, settings changes      |
| Window ends (8:00–23:00)       | Daytime mode: Wi-Fi **off**, BLE online per configured window (default 8:00–23:00, 1 s advertising, accepts images), CPU 80 MHz with automatic light sleep |
| 23:00                          | Waits for any refresh in progress, then enters **deep sleep**; if the screen holds user content it sleeps straight to 8:00, skipping the 3:00 wake |
| 3:00                           | Auto wake: connect home WiFi → SNTP → fetch QWeather → **refresh the full calendar screen** → back to deep sleep until 8:00                      |
| 8:00                           | Auto wake: sync time then enter daytime mode                                                                                                    |

- Uploads/refreshes in progress extend the provisioning window (up to 1 minute each time, at most 3 times); if no home WiFi is configured yet the window never closes.
- Before deep sleep the current time is written to RTC; after waking, the clock is restored first and then corrected by SNTP (the C3 has no 32.768 kHz crystal, so the RTC timer drifts).
- If WiFi cannot connect during the 3:00 refresh (waits 30 s), the calendar renders using cached clock and weather.
- **User image priority**: uploading an image, clearing the screen or showing a test pattern inside the provisioning window marks the screen as user content; the 3:00 refresh is then skipped
  (23:00 goes straight to deep sleep until 8:00, saving one wake-up per day). **The same applies when the image slideshow is enabled**: no slideshow at night,
  3:00 skipped, and the next day at 8:00 the BLE window opens and continues from the previous slot. Rendering the calendar again (clicking "Calendar" in the window, or changing config which triggers a redraw),
  pressing RST or a power cycle restores the daily 3:00 refresh.
- **Daytime BLE window is configurable** (since v2.4.0): during daytime mode BLE is online 8:00–23:00 by default, so you can upload images and change settings without opening the case or pressing RST during working hours.
  In the host "Settings" page you can shorten the window to save power (e.g. 9:00–19:00); if start equals end (e.g. both 0) BLE is off during daytime and only the 5-minute window after pressing RST is available.
  While BLE is enabled the main crystal stays powered during light sleep (`CONFIG_BT_CTRL_MAIN_XTAL_PU_DURING_LIGHT_SLEEP`), so BLE coexists with automatic light sleep,
  at the cost of slightly higher light-sleep current than with BLE completely off. Window changes take effect at the next window boundary or after a reboot.
- **To reprovision or upload an image: press RST once** to reopen the 5-minute window.
- If time never syncs, the device stays awake (it will not deep sleep on a wrong clock); press RST to re-enter the provisioning window.

### 5.2 Operations Inside the Provisioning Window

1. After power-on (within the 5-minute window) connect to the hotspot `iDevice_XXXX` (XXXX = last four MAC digits), default password `12345678`.
2. Open [http://192.168.4.1](http://192.168.4.1) in a browser.
3. Pick an image → choose scale/rotate/dither/tri-color detection → preview → "Sync to screen".
4. "Test" at the top right shows a black/white/red three-bar test pattern for quickly verifying panel type and color polarity.
5. "Settings" at the top right edits the AP name/password, home WiFi, panel type and color polarity.
6. The device runs AP + STA together: the AP stays up after home WiFi is configured, so you can always re-enter the settings page.
7. **Up to 3 home WiFi networks** can be stored (primary + 2 backups): when the current one fails it is retried once,
   then the device automatically switches to the next one (e.g. home / office / phone hotspot) and stays on it once connected.
8. **Weather comes from the device**: a web page on the device hotspot usually has no internet, so "Refresh weather" on the WiFi page
   reads the weather the device already fetched (the `weather` field of `/api/info`) rather than calling QWeather directly from the browser.

The WiFi page and the Bluetooth host page are **the same page** (the sources in `host/ble/` are copied at build time by the `web_assets` component and switched to HTTP transport by
`mode.js`), so images/text/QR codes/templates (including calendar and class schedule)/settings all work; only Web Bluetooth is replaced by `fetch('/api/...')`, which also keeps the UI consistent.
The device itself also renders the calendar and fetches weather, enabled on the settings page (see section 6.5).

> **2.4 GHz only**: the ESP32-C3 has a 2.4 GHz radio only. Hotspots with `_5G` in the name (5 GHz band) cannot be scanned or joined;
> the serial log reports `reason=201` + "AP not found … only supports 2.4 GHz". Enter the 2.4 GHz SSID of the same router
> (usually the one without the `_5G` suffix), or set the 2.4 G SSID to match the 5 G SSID in the router admin page (band steering).
> After saving, the **WiFi status** line at the bottom of the "Settings" page shows the result: on success it lists SSID/signal/IP,
> on failure it shows the reason (AP not found / wrong password / weak signal …).

### HTTP API

| Method | Path            | Description                                                                                                                                                                                                                                                                                                                                                              |
| ------ | --------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| GET    | `/api/info`     | Device, panel, WiFi and configuration information                                                                                                                                                                                                                                                                                                                        |
| GET    | `/api/status`   | Whether a screen refresh is in progress                                                                                                                                                                                                                                                                                                                                  |
| GET    | `/api/config`   | Current configuration                                                                                                                                                                                                                                                                                                                                                    |
| POST   | `/api/config`   | JSON config (`panel_id`, `color_invert`, `ap_ssid`, `ap_password`, `sta_list` (up to 3 `{ssid,password}` entries) or legacy `sta_ssid`/`sta_password`, `calendar_boot`, `week_start`, `cal_rotate`, `tz_hours`, `ble_day_start`/`ble_day_end` (daytime BLE window 0–23, start ≥ end = off in daytime), `weather_key`, `weather_city`, `weather_host`, `si_type`, `weather_type`, `countdown_label`, `countdown_date`, `study_schedule`) |
| POST   | `/api/image`    | Raw bitmap, length = 1 or 2 planes                                                                                                                                                                                                                                                                                                                                       |
| POST   | `/api/calendar` | Immediately refresh the on-device calendar (requires network and time sync)                                                                                                                                                                                                                                                                                               |
| POST   | `/api/clear`    | Clear the screen                                                                                                                                                                                                                                                                                                                                                         |
| POST   | `/api/sleep`    | Put the e-paper panel to sleep                                                                                                                                                                                                                                                                                                                                           |
| POST   | `/api/reboot`   | Reboot                                                                                                                                                                                                                                                                                                                                                                   |

Image format (two planes, row-major, MSB first):

- plane 0: `1 = white`, `0 = black`
- plane 1: `1 = red`, `0 = not red`
- When uploading a single plane, the firmware fills the second plane with 0.

## 6. Bluetooth Web Host Page

`host/ble/` is a pure static web app that connects to the device over **Web Bluetooth**.

> **Battery build note**: BLE is available inside the **provisioning window** (5 minutes after power-on/RST) and inside the
> **daytime BLE window** (default 8:00–23:00, adjustable or disableable on the settings page, see 5.1). Outside those windows the
> whole BLE stack is shut down to save power, so the device not appearing in scans is expected. Press RST to reopen the window at any time.

![Bluetooth web host page](docs/screenshots/ble-host.png)

*Bluetooth web host page: the image tab supports dither strength 0–200%; the device panel type and resolution are read automatically on connect.*

![Calendar template tab](docs/screenshots/ble-host-calendar.png)

*The first template type is "Calendar": previous/current/next month, week start, lunar calendar and weather toggles; the preview on the right renders at the device's actual resolution (when disconnected, pick a panel type on the "Settings" page to preview).*

### How to Open

Web Bluetooth requires a secure context; use either option:

```powershell
# Option 1: local HTTP server (localhost is a secure context)
cd host\ble
python -m http.server 8000
# open http://localhost:8000 in Chrome / Edge
```

Option 2: deploy `host/ble/` to any **HTTPS** static host (GitHub Pages, Cloudflare Pages, etc.).

> iOS Safari does not support Web Bluetooth; use the WiFi page on iOS. Android/desktop Chrome and Edge work.
> The first connect pops up the browser's Bluetooth device chooser; the device name is `iDevice_XXXX`.

### Features

- **Images**: upload, scale/crop, rotate, Floyd-Steinberg dithering, threshold, automatic red detection, invert.
- **Image slideshow (stored on device)**: 8 flash slots (survive power loss), each slot with its own crop and algorithm parameters;
  "Upload selected slot and display" stores and shows immediately, "Upload all slots" stores slot by slot; once enabled the device cycles
  through them on the configured interval (30–1440 minutes) during the daytime BLE window, skips the 3:00 calendar refresh while deep sleeping at night and continues the next day,
  with no computer required online.
- **Text**: multi-line, word wrap, font size, line spacing, font, alignment, black/red text, black/white background, bold/stroke.
- **QR codes**: generated locally, with error correction level, margin, size and optional caption.
- **Templates**: types are Calendar (adaptive layout), **Calendar · J-Calendar layout (4.2" 400×300)**, To-do list,
  Class schedule (adaptive layout), **Class schedule · J-Calendar layout (4.2" 400×300)**, Personal card, WiFi connection;
  the preview can be sent straight to the screen, or you can have the device refresh its own calendar with one click on the settings page.
  - The two J-Calendar layouts match firmware `calendar_42.c` 1:1 (same coordinates and bitmap fonts: big title + week number + sexagenary/lunar +
    countdown + weather column on the right + weekend red weekday strip + solar terms/festivals in cells); **the preview canvas is fixed at 400×300**
    (regardless of the connected panel; the size label shows "fixed size"), so only a 4.2" panel yields a pixel-identical result;
    **"Write to device (calendar/schedule mode)"** sends `si_type`, weather mode and countdown (plus `study_schedule` for the class schedule) together;
  - The class schedule (J-Calendar layout) has morning/afternoon/evening sections and a red column for today; the table is converted live into the firmware's
    `study_schedule` string, and is filled back from the device's existing config after connecting;
  - The "4.2" page settings" shared by both J-Calendar layouts (weather mode, countdown) also live on the templates page, not the settings page.
- **WiFi version**: `192.168.4.1` serves the same page; `mode.js` switches the transport to HTTP,
  so functionality is identical to the Bluetooth version (no more two diverging UIs).
- **Drawing board**: black/red/white brushes, brush width, undo, clear.
- **Settings**: switch panel type, color polarity, AP/STA provisioning, daytime BLE window (since v2.4.0),
  QWeather key/city/API host, boot calendar, clear, test pattern, sleep, reboot. The settings page **hides the preview area entirely**
  (title/canvas/send bar are hidden, only the log remains); previews appear only after choosing a type on the templates page,
  so a previous image is not sent by mistake while editing settings.
- **Home WiFi list**: the settings page adds/removes up to 3 WiFi networks (name + password); an empty password keeps the saved one.
  Saving writes `sta_list`; the device tries them in order and falls back to the next one when the previous fails.

All host content is turned into two bit planes on the browser canvas and sent in BLE frames; the firmware can also render the calendar
**without any host** (see 6.5), and both paths share the same screen refresh pipeline.

## 6.5 On-Device Calendar and Weather (firmware rendering)

The firmware bundles the same-origin **GUI/u8g2 bitmap fonts + lunar calendar algorithm** as the nRF5 reference firmware, so it no longer needs the host to send images;
text on small screens is native bitmap, free of the blur caused by browser scaling/anti-aliasing.

![4.2" on-device calendar, real photo](docs/screenshots/calendar-4.2-photo.jpg)

*Real photo of the 4.2" 400×300 tri-color J-Calendar layout (ESP32-C3 Super Mini + e-paper driver board).*

- **How to enable**: tick "Show calendar after boot" in the WiFi page or Bluetooth host "Settings", and fill in home WiFi,
  QWeather key, city (Chinese name or LocationID such as `101010100`) and API host. Timezone defaults to +8.
- **Boot flow (provisioning window)**: connect home WiFi → SNTP → fetch QWeather (now + 3-day forecast) →
  render the full calendar. If WiFi is not up after about 30 seconds it first shows `NO WIFI / CONNECT AP / 192.168.4.1`;
  if WiFi connects but time sync fails it shows `NO TIME`. After time sync it also waits about 10 seconds for the radio to settle before refreshing
  (refreshing while the connection is being established and the first SNTP runs pulls 3.3 V down, hanging BUSY on some 4.2" panels),
  then automatically upgrades the placeholder page to the full calendar, no manual refresh needed.
- **Daily 3:00 auto refresh (battery task loop)**: connect home WiFi → sync time → fetch weather → redraw calendar → deep sleep;
  if WiFi cannot connect (waits 30 s) it renders with cached clock and weather and shows no "no WiFi" notice.
- **Refresh**: the battery build redraws once daily at 3:00; inside the provisioning window you can click "Calendar" on the WiFi page or
  "Refresh device calendar" on the Bluetooth host to redraw immediately, and changing timezone/city or similar config also triggers a redraw.
  Boot, the daily 3:00 wake and manual refresh all **force a fresh weather fetch** (the 12-hour cache is only a fallback when offline;
  the last weather is stored in NVS).
- **User image priority**: after uploading an image, clearing the screen or showing a test pattern in the provisioning window, the 3:00 refresh no longer redraws the calendar,
  leaving the user content on screen (the flag is stored in RTC memory and survives deep sleep; a power cycle, RST or a calendar redraw restores auto refresh).
- **Layouts (panels other than 400×300)**:
  - 104×212: calendar only (month/weekday/date/today's red block/lunar row), no weather; uses 3×7 dot-matrix digits to avoid crowding.
  - 128×250 / 152×296: calendar + bottom weather bar (icon/temperature/daily high-low); wider panels also show a lunar row.
  - 368×512: calendar on top, weather bar at the bottom (current conditions + next 3 days).
  - 400×300 with `cal_rotate` at 90/270 (canvas becomes 300×400) also uses this adaptive layout.
  - Supports 0/90/180/270° canvas rotation for landscape/portrait mounting.
- **Tri-color mapping**: red/black are used only for emphasis (weekends, today, festivals, sun icon, temperature); B/W panels degrade them to black automatically.
- **Cache**: the last weather (including text and wind direction) is stored in NVS; if the network fails at boot the calendar + old weather still render.
- **Interfaces**: `POST /api/calendar` and BLE command `0x09` both trigger an immediate refresh; the `calendar` field of `GET /api/info`
  reports time-sync/weather status.

## 6.6 4.2" 400×300: J-Calendar Layout (exact replica)

400×300 panels no longer use the adaptive layout but a **pixel-exact replica** of
[jcalendar-main](jcalendar-main/) (the J-Calendar reference firmware, `src/screen_ink.cpp`):
same fonts, same coordinates, same colors, implemented in `components/calendar/calendar_42.c`.

```
┌──────────────────────────────────────────┬───────────────┐
│ 2026年11月2日   丙午年 马                │  ☀  多云 45%  │  ← 0..60 px
│ 第45周   距 生日 还有 60 天   九月廿三   │     -3 - 4°C  │
├──────────────────────────────────────────┴───────────────┤
│ █一 █二 █三 █四 █五 █六 █日   ← weekend: red bg, white text, 20 px │  ← 60..80 px
├──────────────────────────────────────────────────────────┤
│  2      3      4      5      6      7      8            │  today = red double rounded frame
│ 初五   初六   初七   立冬   初九   十一   十二          │  date fub17 + lunar wqy16
└──────────────────────────────────────────────────────────┘
```

- **Top block** (0..60 px): left side `2026年11月2日` (25 px bold digits, `年月日` in 12/16 px CJK,
  digit color follows today's cell color), below it `第NN周` (ISO 8601); sexagenary year + zodiac and the lunar date sit 10 px right of the date;
  after `第NN周` comes the countdown `距 XX 还有 N 天` (centered between the lunar area and the weather area).
- **Weather block** (right side, 300..400 px): QWeather icon (QWeather icon font) + weather text + humidity,
  today's low~high temperature, wind direction and force. `weather_type = 0` uses the daily forecast (`textDay`/`humidity`/`windDirDay`),
  `weather_type = 1` uses current conditions (`text`/`temp`/`humidity`/`windDir`).
- **Weekday strip** (60..80 px): 7 columns × 56 px (4 px margin each side), weekends red background with white text, others black background with white text.
- **Month grid** (80..300 px): cells 56 px wide, row height `220 / weeks` (5 rows = exactly 44 px, matching the reference; 6-row months compress
  automatically to avoid the reference firmware's row-6-overwrites-row-1 bug). Dates use 17 px bold digits;
  the second line holds lunar/solar term/Gregorian festival (priority: solar term > Gregorian festival > lunar festival > lunar day);
  weekend cells use red text, today is marked with a **red double rounded frame**.
- **Class schedule page** (`si_type = 1`): same top block + weekday header + morning/afternoon/evening sectioned table,
  today's column red background with white text and red course text, row/column separators matching the reference; without lunar data the top automatically
  falls back to `星期X` (same as the reference).
- **Fonts** (`components/calendar/fonts/`, all from official u8g2
  `tools/font/build/single_font_files`, the same set as the reference):
  `fub25_tn`, `fub17_tn`, `fub14_tn`, `wqy16_t_gb2312`, `wqy12_t_gb2312`,
  `tenthinnerguys_tf`, plus the reference project's QWeather icon font `u8g2_font_qweather_icon_16`.
  The full GB2312 charset guarantees any Chinese text (weather, course names, …) renders; the cost is about +0.7 MB of application size
  (still ~40% partition headroom).
- **Configuration items** (WiFi page "Settings → Calendar/Weather", Bluetooth host "Templates → J-Calendar layout / Class schedule → Write to device",
  or a direct `POST /api/config`):

  | Key | Description |
  | --- | ----------- |
  | `si_type` | 0 = month calendar, 1 = class schedule |
  | `weather_type` | 0 = daily forecast (default), 1 = current conditions |
  | `countdown_label` / `countdown_date` | Countdown label (≤4 CJK chars) and date `yyyyMMdd`; empty hides it |
  | `study_schedule` | Class schedule string, see below |

- **Class schedule format** (identical to the reference; commas and semicolons must be ASCII):

  ```text
  430;一,语文,数学,体育,美术;二,数学,语文,英语,体育;三,数学,英语,科学,语文;四,语文,数学,信息,劳动;五,英语,语文,数学,美术;
  ```

  The first three digits are the number of classes in the morning/afternoon/evening; each following segment starts with the weekday
  (`一`..`日`) and ends with `;`, with courses separated by `,`. The final `;` may be omitted (slightly more lenient than the reference).
- **Not replicated**: the reference firmware's "date Tag icon" (`twelvedings` font) and
  "holiday/public-holiday and makeup-workday icons" (requires an extra holiday API). Both are hidden by default on the 400×300 page.
- **Dependencies**: the device needs 2.4 GHz WiFi and access to **your account's dedicated QWeather API host** (like `abc123.re.qweatherapi.com`,
  copied from the QWeather console "Settings"; a leading `https://` may be pasted along); the credential must be created as an **API KEY** type in the project;
  city lookup uses `your-api-host/geo/v2/city/lookup`, weather uses `your-api-host/v7/weather/now` and `3d`.
  The old public domains `devapi.qweather.com` (shut down 2026-01-01), `api.qweather.com` / `geoapi.qweather.com`
  (shut down 2026-06-01) now return **HTTP 403 Invalid Host** and no longer work.
  The first time sync must reach `ntp.aliyun.com` (HTTPS certificate validation depends on a correct clock).
- **Weather 403 troubleshooting**: `403 Invalid Host` means the API host is wrong or still an old public domain; copy the dedicated host from console "Settings".
  A response containing `deprecated` means the endpoint is retired; `security-restriction` / `no-credit` means check the credential's app/API restrictions and quota;
  `401` is what indicates an invalid key (make sure it is a project **API KEY** credential, not the project ID or the JWT credential ID).
  The serial log line `http 403 from ...: ...` includes QWeather's error body.
- **Common issues**: serial log `STA 'xxx' disconnected, reason=15` means the 4-way handshake timed out,
  i.e. wrong WiFi password or the router requires WPA3/PMF; `reason=200` is usually a weak signal;
  `reason=201` is "AP not found" — usually a mistyped SSID or a 5 GHz network (the C3 supports 2.4 GHz only).
  The "WiFi status" on the host settings page translates these reasons into Chinese.
  The device log also prints `STA target: 'name' (2.4 GHz only)` at boot; reboot after changing settings to verify it was saved.

## 7. Design Notes and Trade-offs

- **Single buffer**: WiFi/BLE share one 30 KB receive buffer (400×300×2 planes); new requests during a refresh return 409 / busy,
  avoiding a second 30 KB allocation on the C3.
- **Refresh task**: network callbacks only receive data; refreshing runs in a dedicated FreeRTOS task so NimBLE/HTTP tasks are never blocked.
- **16 KB calendar task stack**: SNTP and HTTPS weather only run once STA actually connects; a 12 KB stack overflowed inside
  newlib timezone handling + TLS handshake (`Stack protection fault in task "calendar"`), so it was raised to 16 KB.
- **Lazy initialization**: boot does not wait for panel BUSY; WiFi/BLE start immediately. SPI/panel are initialized on the first refresh,
  so the provisioning page still works with no panel attached or a wrong panel type selected.
- **Battery task loop**: in daytime mode WiFi is shut down entirely (`wifi_portal_stop`), BLE is toggled dynamically per the "daytime BLE window"
  (`ble_link_deinit` only stops the stack and controller while keeping BT controller RAM so it can be brought up again the same day); outside the window and
  at night the chip stays in light/deep sleep, leaving only the 5-minute provisioning window, the 8:00 time sync and the 3:00 refresh (skipped when
  the screen holds a user image) as high-power periods.
- **No light sleep during refresh**: the EPD driver holds an `ESP_PM_NO_LIGHT_SLEEP` lock for the whole transfer + BUSY wait —
  light sleep disturbs the charge pump phase and hangs BUSY on some panels; the BUSY pin is pulled up/down per panel polarity,
  and poor FPC contact degrades to "refresh without waiting" rather than a 30-second hang; a refresh timeout hardware-resets the panel and retries once.
- **Refresh only after time sync**: calendar rendering waits for SNTP completion plus about 10 seconds of radio settling, and weather HTTPS also waits for time sync
  (a clock jump breaks TLS certificate validation); failed renders retry automatically, and giving up keeps the previous screen content without blocking the deep-sleep schedule.
- **Software-only TLS**: mbedTLS hardware accelerators (SHA/AES/MPI) occasionally raise `PSA_ERROR_INVALID_SIGNATURE` under concurrent WiFi/BT interrupts,
  causing random QWeather certificate validation failures; the battery build fetches weather only once or twice a day, so switching to software acceleration is stable (see `sdkconfig.defaults`).
- **Auto sleep**: after a refresh the panel returns to deep sleep by default; the next refresh re-initializes it automatically.
- **Tri-color mapping**: the web side always outputs "black plane + red plane"; the firmware decides per panel config whether the red plane must be inverted,
  so one host page covers all controller polarities.
- **Shared web UI**: the WiFi page and the Bluetooth host page are the same page; images/text/QR codes/drawing board are all turned into bit planes in the browser and sent down,
  the firmware does no decoding and uses memory only for the 30 KB refresh buffer.

## 8. Known Limitations

- **Under the battery task loop, the WiFi page is only available inside the provisioning window (5 minutes after power-on/RST)**; BLE additionally has a configurable
  daytime window (default 8:00–23:00, can be shortened or disabled). Outside the windows the device cannot be woken remotely — press RST to reboot for image uploads or config changes.
- If time can never be synced (e.g. router unreachable), the device stays awake awaiting intervention rather than deep sleeping on a wrong clock.
- 4.2" panel labels do not state the driver IC; UC8176 is assumed — if rendering is abnormal, switch to SSD1683 or flip color polarity.
- Tri-color full refresh is slow (about 10–25 seconds); WiFi/BLE report busy during that time.
- Web Bluetooth is not supported on iOS Safari; WiFi mode is unaffected.
- The two planes for a 4.2" panel total 30 KB and the ESP32-C3 has no PSRAM, so no server-side font/image decoding is done.
- Full refresh only; partial refresh and grayscale are not implemented yet.

## 9. Troubleshooting

- **BLE not found / web page unreachable (daytime)**: the window has closed under the battery task loop; press RST to reboot and reopen the 5-minute provisioning window.
- **Nothing on screen**: check the driver board's `3V3/GND` supply, whether the ribbon is fully seated (24/26/34P alignment), contact quality,
  and that single-IC panels are on `CS1`; look for `epd: BUSY timeout` in the serial log
  (after a timeout the firmware resets the panel and retries once).
- **Inverted colors**: set "color polarity" on the settings page from auto to pass-through/inverted, or switch the 4.2" UC8176/SSD1683 config.
- **BLE not found (inside the window)**: confirm the device name prefix `iDevice`, that the browser supports Web Bluetooth, and that the page is on localhost/HTTPS.
- **BLE transfer stalls**: reconnect so the MTU is renegotiated; the page shows the current MTU, ≥ 100 recommended.
- **Weather fetch fails: HTTP 403**: QWeather's old public domains `devapi/api/geoapi.qweather.com` are retired; copy your **dedicated API host** from the QWeather console "Settings"
  (e.g. `abc123.re.qweatherapi.com`) into "Settings → QWeather API host" and save;
  the key must be an **API KEY** credential created in the project (not the project ID, not a JWT credential ID). The settings page clears the old domains; fill it in and click "Refresh weather" again.
- **WiFi page unreachable**: confirm you are connected to `iDevice_XXXX` and using `192.168.4.1`.

## 10. References

- Current hardware wiring: ESP32-C3 Super Mini ↔ e-paper driver board (pins in section 3)
- Tri-color image extraction reference: [https://www.e-paper-display.com/Image2LCD.html](https://www.e-paper-display.com/Image2LCD.html)

## 11. License

- This repository's **ESP-IDF v6.1 firmware, Bluetooth web host page and related sources** are licensed under the **MIT License**, see [LICENSE](LICENSE).
