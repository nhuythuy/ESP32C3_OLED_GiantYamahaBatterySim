# ESP32-C3 Giant/Yamaha Battery Emulator — Project Conventions

Working conventions for this project. Follow them for new work so they don't
need restating each session.

## What this is

An **ESP32-C3** driving a **0.42" 72×40 SSD1306 OLED** (PlatformIO + Arduino
framework), forked from `ESP32C3_OLED_Demo`. Its job is to **emulate the battery
of a Giant SyncDrive / Yamaha PW (3-pin) eBike**, so a regular 36 V pack can power
the bike (see §14). Around that it keeps the demo's multi-page display and MQTT:

- **Battery** page — pack voltage, reported %, battery bar, TX activity dot.
- **Clock** page — NTP-synced date/time (Europe/Oslo).
- **MQTT** page — publish-rate stats (last minute / last day).
- Publishes a JSON status to a HiveMQ Cloud broker every 10 s.
- **Power save** — after 1 minute without a BOOT press the display goes black and
  the radio only comes up every `PS_CYCLE_MS` to publish one report. The CPU
  never sleeps: the emulator has to keep sending (see §12, §14).
- **Run mode** — a switch on GPIO20, read at boot. Open (the default) is
  **simple**: no WiFi at all, only the battery and About pages. To GND is
  **complex**: everything above (see §15).

## Build / flash / monitor

PlatformIO lives at `~/.platformio/penv/bin/pio`:

```bash
~/.platformio/penv/bin/pio run              # build
~/.platformio/penv/bin/pio run -t upload    # flash
~/.platformio/penv/bin/pio device monitor   # serial (115200)
```

**Always build after changing code** to confirm it compiles.

## Principles

### 1. One module per feature ("one file per task")

Each sensor / feature / page is its own file in `src/`, and a module owns **both
its data and its rendering**. Current modules:

| File | Responsibility |
|------|----------------|
| `main.cpp` | **Only** setup + global orchestration (WiFi, button, page-switch state machine). No drawing, no sensor I/O, no time formatting. |
| `display.h` | The `u8g2` panel object, I2C pins, `drawCentered()`, `displayBegin()`, `displayRenderPage()`, the `PageRenderFn` type. |
| `wifi_manager.h` | Non-blocking WiFi manager: scans for the `WIFI_APS[]` networks, connects to the strongest one seen, and keeps the radio **off** between retries when none is in range: every 20 s while the display is on, 1 → 5 min in power save (`wifiBegin()`, `wifiUpdate()`, `wifiBackingOff()`, `wifiRetryNow()`, `wifiSetActive()`). Transmit power 8.5 dBm (§11). |
| `battery_sim.h` | Giant/Yamaha battery emulator: frame sender task, pack-voltage sense + the battery page (§14). |
| `battery_selftest.h` | Reads the emulator's own frames back and checks every byte (`BATT_SELFTEST`, §14); compiles to nothing when off. |
| `clock_page.h` | NTP setup + clock page. |
| `mqtt_report.h` | MQTT publishing (TLS to HiveMQ). |
| `mqtt_page.h` | Publish-rate stats + their page. |
| `exchange_page.h` | NOK/VND + USD/NOK rates, fetched in a background task. |
| `weather_page.h` | Sunrise/sunset + next rain/snow (or sky), fetched in a background task. |
| `about_page.h` | Connected WiFi SSID + IP address; in simple mode "Simple mode" + the build stamp. |
| `power_save.h` | Normal/power-save mode machine: idle timeout, panel off, BOOT-button wake-up. CPU light sleep is built in but switched off (§12). |
| `status_led.h` | Onboard LED heartbeat: 1 Hz even blink normally, 1 Hz 5 % wink in power save. |
| `cam_power.h` | Camera power output on GPIO7, switched by the `{"PowerCam":0/1}` MQTT command. |
| `run_mode.h` | Simple / complex run mode, read once at boot from the switch on GPIO20 (§15). |

### 2. Header-only, single translation unit

The toolchain is `-std=gnu++11` (no C++17 `inline` variables), so:

- The project compiles as a **single `.cpp`** (`main.cpp`). Every other module is
  a **header-only `.h`** included once (guarded by `#pragma once`).
- Globals (`u8g2`, `battFrame`, `mqttClient`, bucket arrays, …) are defined **directly
  in their headers**; free functions are marked `inline`.
- **Consequence:** do **not** add a second `.cpp` that includes these headers —
  it causes multiple-definition linker errors. If a second `.cpp` ever becomes
  necessary, move the offending global definitions into a `.cpp` first.

### 3. The page system

- A **page** is a `void (*PageRenderFn)()` that draws into an already-cleared
  `u8g2` buffer (type + frame helpers in `display.h`).
- The **active pages and their order** are the `PAGES_COMPLEX[]` and
  `PAGES_SIMPLE[]` arrays in `main.cpp`, one per run mode (§15); `setup()` picks
  one after reading the mode switch.
- **To add a page:** (1) create a module exposing a `renderXxxPage()` (plus its
  data), then (2) append it to the list it belongs in. A page that shows network
  data goes in `PAGES_COMPLEX[]` only: simple mode never starts the radio.
  Auto-switching, the BOOT button, and the idle timeout then handle it
  automatically — nothing else changes.

### 4. Page module shape (mirror the existing ones)

- `xxxBegin()` — one-time init, called from `setup()`.
- A data accessor returning a struct (e.g. `batterySimRead()` → `{packV, soc, …}`).
- `renderXxxPage()` — draws the page.
- Optional `xxxUpdate()` — periodic servicing, called every loop from `main`
  (e.g. `clockUpdate()`, `mqttReportUpdate()`).

### 5. Display conventions

- The panel is **monochrome** (SSD1306): pixels are on/off only, **no color**.
  Color requests are not physically possible — use **blinking, inversion, or a
  box** for emphasis instead.
- Layout: header in `u8g2_font_5x7_tf` at baseline `y=8`; two value lines in
  `u8g2_font_6x10_tf` at `y=24` and `y=38`; the big clock uses
  `u8g2_font_logisoso16_tn`. Keep labels ≲12 chars so they fit 72 px.
- Use `drawCentered()` for centering. `main` renders via `displayRenderPage()`
  and never touches `u8g2` directly.
- A page may break the layout above when one value is the point of the page — the
  weather page gives its temperature `logisoso16` and pushes the sun line to
  baseline 40. Keep **at least two blank rows** between lines when you do: on a
  40-row panel a single blank row does not read as a gap, and the lines visibly
  run together. The battery page has no header at all: `helvB10` voltage at
  baseline 12, the % line at 24, and a battery bar on rows 28–38.
- ⚠️ **Verify a layout by dumping the frame buffer, not by trusting font metrics.**
  `u8g2.getAscent()` reports the nominal ascent and misses per-glyph overshoot —
  logisoso18's `3` puts a pixel a row *below* the baseline, which is what made an
  18 px temperature collide with the line beneath it. Render into the buffer and
  print `getBufferPtr()` as ASCII (one line per row) to see exactly which rows are
  inked; it costs one throwaway block in `setup()` and settles the question
  without looking at the panel. It also works **without the board**: U8g2 is plain
  C, so compile `.pio/libdeps/*/U8g2/src/clib/*.c` with `gcc` next to a small file
  that repeats the page's draw calls on a `u8g2_Setup_ssd1306_i2c_72x40_er_f(&u,
  U8G2_R0, u8x8_byte_empty, u8x8_dummy_cb)` display, then dump the buffer the same
  way (byte `(y/8)*72 + x`, bit `y%8`). That is how the battery page was checked.

### 6. Non-blocking main loop

- **Never block** in `loop()`. Use `millis()`-based timing, no long `delay()`.
- WiFi connects in the background so pages keep switching while it connects.
- Rendering is throttled to `RENDER_INTERVAL_MS`; pages auto-advance every
  `AUTO_SWITCH_MS`; the manual hold times out after `MANUAL_TIMEOUT_MS`.
- A blocking network fetch (e.g. the exchange-rate HTTPS GET) runs in a
  background FreeRTOS task, never in `loop()`; the page renders cached values.
- `loop()` is still not real-time: the MQTT/TLS connect blocks it, ~1.5 s on a
  good link and at most the `MQTT_*_TIMEOUT_S` on a bad one (§11). Anything with a
  hard deadline therefore does not live in `loop()` at all — the battery frames run
  in their own higher-priority task (§14).

### 6b. The onboard LED says which mode we are in

`status_led.h` blinks GPIO8 at 1 Hz in both modes, and the **duty cycle** carries the
information: 50 % while running normally, a 50 ms wink (5 %) while power saving —
the only sign of life once the panel is dark.

On top of that there is one **alert burst**: an even 2 Hz blink (250/250 ms) for 5 s,
i.e. exactly ten flashes, started by `statusLedAlert()` when a command arrives on the
MQTT control topic. It overrides whichever pattern the mode would use and then hands
the LED straight back, so it reads as an *event* against the steady heartbeat rather
than as a mode change. Two details that are deliberate, both measured on the board:

- The burst **rebases the cycle and lights the LED at once**, so it never opens on a
  stunted flash. The cost is that a command landing while the heartbeat is already
  lit merges into it and the first flash runs long (~690 ms) — responding instantly
  is worth more than a tidy first edge.
- Expiry **also rebases the cycle**, or the leftover fraction of the interrupted 1 Hz
  cycle comes out as a stray blip (measured: 38 ms) on the tail of the burst.

Anything else that wants to signal an event on this LED should follow the same shape
— a bounded override with its own period/duty — rather than adding another mode.

The LED is **active low**. Worth remembering how that bit was found: a 50/50 blink
looks identical whichever way round the polarity is, so the even blink in normal mode
hid the inversion completely, and it only surfaced when the asymmetric 5 % wink came
out as 95 %. Test LED polarity with an asymmetric pattern, never a symmetric one.

The wink needs the CPU awake for its 50 ms, so `powerSaveIdle(maxChunkMs)` takes a
cap and `main` passes `statusLedMsToNextChange()`; the CPU then wakes exactly on
each transition instead of stretching the pulse to a whole 250 ms chunk. Anything
else that needs sub-chunk timing during power save should use the same cap rather
than shortening `PS_SLEEP_CHUNK_MS` for everyone.

### 7. Blinking = the monochrome "alarm" cue

Error / not-connected states blink at ~1 Hz via `(millis() / 500) % 2`.
Examples: the battery page blinks `LOW` while the % sits on its 10 % floor; the
MQTT page blinks its header and
shows `Min: 0 / Day: 0` when the broker is disconnected.

### 8. BOOT button

- GPIO9, active-low, `INPUT_PULLUP`, debounced falling-edge detection.
- First press pauses auto-switching on the current page; each further press
  advances one page; 10 s of inactivity resumes auto-switching.
- Double press flips the display 180°; the orientation is persisted in NVS.
- In power save the button is the wake-up source, and that press *only* wakes the
  board — it is not also counted as a page click (see §12).

### 9. Pin map (ESP32-C3)

| Pin | Use |
|-----|-----|
| GPIO5 / GPIO6 | OLED I2C SDA / SCL |
| GPIO8 | Onboard LED — a plain LED, **active low** (not a WS2812) |
| GPIO9 | BOOT button |
| GPIO3 | Second button (optional, external: pin → button → GND; `USE_WAKE_BTN`) |
| GPIO10 | Battery emulator TX → PC817 opto → bike DATA (`battery_sim.h`) |
| GPIO4 | Bike DATA sense via a 68k/100k or 22k/39k divider — only read with `BATT_USE_WAKE 1`, or as the UART receiver of `BATT_SELFTEST 2` |
| GPIO7 | Camera power output (`cam_power.h`), **active high** by default |
| GPIO0 | Pack-voltage sense, ADC1_CH0, via 220k/10k divider (`battery_sim.h`) |
| GPIO1 | **Spare** — ADC1_CH1 and deep-sleep wake capable |
| GPIO20 | Run-mode switch to GND (`run_mode.h`, §15): open = simple, closed = complex. UART0 RX, unused: serial runs over native USB |
| GPIO21 | Unused (UART0 TX), if the board breaks it out |

- Avoid strapping pins **GPIO2 / GPIO8 / GPIO9** for new peripherals. GPIO8 already
  hosts the onboard LED; it only matters as a strapping pin at reset, and an LED to
  ground does not hold it low.
- The onboard LED is **not** a WS2812, despite what the board profile's variant
  header (`PIN_NEOPIXEL 2`) suggests — that belongs to the Adafruit QT Py this
  project borrows its board definition from. Driving GPIO8 with an RMT pulse train
  leaves the pin idling high, so the LED just sits on; use `digitalWrite`.
- **GPIO1 is the only free pin on GPIO0–GPIO10.** It came back when the Analog
  page was removed, and it is the most valuable spare: an ADC input *and* a
  deep-sleep wake pin — keep it for an input (a current sensor's analog output,
  the 5 V rail, a button). GPIO20 / GPIO21 are UART0, free because serial runs
  over native USB (`ARDUINO_USB_CDC_ON_BOOT`) and the emulator uses UART1. GPIO20
  is now the run-mode switch. Neither is a strapping pin, and neither has an ADC
  or deep-sleep wake, so they are the place for plain switches and outputs.
  GPIO7 and GPIO10 (the variant header only claims them as SPI MOSI/SCK; no SPI
  here) are the camera output and the battery TX. A new *output* has to displace
  something — the camera output is the obvious candidate on a bike. Keep
  GPIO0–GPIO5 for inputs: they are the only deep-sleep-capable wake pins.
- An output pin **floats between reset and its `xxxBegin()`** (~200 ms). If it
  switches anything that matters, fit an external pull resistor holding the load off
  during that window rather than trusting the boot state.
- Only **ADC1 (GPIO0–GPIO4)** works while WiFi is on — ADC2 is claimed by the radio.
- **GPIO0–GPIO5 are the only deep-sleep-capable wake pins** on the C3. GPIO3 is
  reserved for the second button precisely for that: it is the only one of those
  six this project leaves free, so moving to deep sleep later needs no rewiring.
- ⚠️ **Do not enable an input for a button that is not fitted.** Buttons are
  active-low on the internal ~45k pull-up; left floating, GPIO3 picks up enough
  interference to register an occasional phantom press (measured: one in ~85 s),
  and one spurious press silently keeps the board in normal mode for another
  `PS_ACTIVE_MS` — power save appears to be broken with nothing in the log to
  explain it. Hence `USE_WAKE_BTN` defaults to 0; set it to 1 after wiring the
  button *and* an external 10k pull-up to 3V3, which fixes the impedance properly.
- Every button in `BTN_PINS[]` is equivalent: advances pages, double-click flips
  the display, and wakes from power save. Add a pin to that array (and to nothing
  else) to add a button.

### 10. ADC

Use `ADC_11db` attenuation (~0–2.5 V, the C3's hardware maximum) with
`analogReadMilliVolts()` for factory-calibrated volts. Higher inputs need an
external divider; never exceed ~3.3 V on a pin.

### 11. MQTT / networking

- HiveMQ Cloud requires **TLS (port 8883)** and **username/password** auth
  (no anonymous). Uses `WiFiClientSecure` + `PubSubClient`, publishing JSON
  every 10 s to topic `Node1/Location1`.
- **Payload shape** — `ts` is the NTP timestamp (ISO-8601 **UTC**, milliseconds,
  from `clockIso8601Utc()`), `fs` holds the data fields. The sibling
  `ESP8266_LivingRoom` node uses the same envelope on `Node2/Location1`, so keep
  them in step:

  ```json
  {"ts":"2026-07-28T08:46:32.508Z","fs":{"temperature":null,"humidity":null,"powercam":0}}
  ```

  Anything unavailable is JSON `null`, never a sentinel value: `ts` until NTP has
  set the clock, a field when its sensor did not answer. This board has no DHT11
  (GPIO4 went to the bike DATA sense), so `temperature` / `humidity` are always
  `null` — kept rather than dropped so the envelope matches the sibling nodes.
- `setInsecure()` (skip cert validation) is used for the demo; pin HiveMQ's CA
  with `setCACert(...)` for production.
- ⚠️ **WiFi transmit power is 8.5 dBm** (`WIFI_TX_POWER` in `wifi_manager.h`), not
  the 19.5 dBm default. This board hears APs fine but its own frames do not get
  through at full power — a known antenna-matching fault of these small C3 boards.
  Measured, same board and hotspot: at 19.5 dBm every attempt failed with reason 2
  `AUTH_EXPIRE` / 39 `TIMEOUT` even at −42 dBm; at 8.5 dBm it connected in 1.6 s.
  Scans are receive-only and look perfect either way, so a strong RSSI in the scan
  proves nothing about the link. The "did not connect" log line prints the
  driver's disconnect reason; 15 (4-way handshake timeout) is the one that means a
  wrong password.
- **Inbound commands** arrive on `Node1/Control1` (`MQTT_CONTROL_TOPIC`), subscribed
  on every connect. Any payload brings the board out of power save — same effect as a
  button press — and fires the LED's 5 s alert burst (§6b).
- **Commands understood:** `{"PowerCam": 0|1}` switches the camera output (`1`/`true`
  /`"1"` all work). `handleControlMessage()` in `main.cpp` offers the payload to each
  module in turn, and a module recognises its own key — so **adding a command means
  adding a module, not editing a parser**. The matcher is a deliberately tiny field
  finder, not a JSON parser; reach for ArduinoJson if commands outgrow it.
- Every commanded output is **published back in the report** (`powercam`), because
  the board is asleep most of the time and the next report is the only feedback
  there is. Confirm a command there rather than trusting the 5 s LED burst, which is
  easy to miss.
- Only **one command is pending at a time** — `mqttOnMessage()` keeps a single slot,
  so if two arrive between `loop()` calls the later one wins. For state-setting
  commands that is the right answer; it does mean a rapid burst yields one LED alert.
- ⚠️ **A command cannot be pushed to a sleeping board**, and the code deliberately
  does not pretend otherwise. Power save switches the radio off, so use a **retained**
  message: the broker delivers it the moment we resubscribe, so it is picked up at the
  next wake (within `PS_CYCLE_MS`, or sooner on a button press).

  ```bash
  mosquitto_pub -t Node1/Control1 -m "..." --retain
  mosquitto_pub -t Node1/Control1 -n --retain    # clear it afterwards
  ```

  Non-retained only lands if the board happens to be awake — the default clean
  session means the broker queues nothing for an offline client. **Always clear the
  retained payload afterwards**, or the same command replays on every reconnect and
  the node never settles into power save. `PS_CONTROL_GRACE_MS` in `main.cpp` holds
  the connection open 0.5 s after a report so the retained message has time to
  arrive: measured, it lands ~80 ms *after* the publish, so dropping the radio
  immediately would miss it every time.
- **The broker connect must not freeze the display.** It runs in `loop()`, so its
  waits are bounded far below the library defaults (`mqtt_report.h`): TCP 4 s (was
  30 s; lwIP's first SYN retransmit is at 3 s), TLS handshake 6 s (was 120 s;
  measured ~1.4 s), CONNACK 5 s (was 15 s).
  ⚠️ The name lookup has **no** timeout setting: `WiFi.hostByName()` blocks up to
  15 s, after queueing up to 16 s behind any other task's lookup (the weather / FX
  fetches) — on a WiFi without internet that alone froze the display. So the broker
  name is never looked up that way: `mqttDnsStart()` asks lwIP in the background
  (`tcpip_callback` — this lwIP has no core locking, so its raw API only runs in
  lwIP's own thread), and the connect goes to the answer via `setServer(IPAddress)`.
  `MqttTlsClient` still sends `MQTT_HOST` as the TLS server name (SNI), which
  HiveMQ Cloud requires; without it the IP string would be sent and refused.
  Without internet the lookup fails and `loop()` does not block at all; a reachable
  name with a dead broker costs at most one timeout per attempt (every 10 s).
- `mqttConnectPending()` says a lookup is running or its answer is unused: the next
  `mqttPublishReading()` returns at once or connects, so callers make it on their
  next pass instead of after their retry interval (otherwise every connect would
  wait out 10 s in normal mode, and 2 s of radio per power-save report).
- Why there is no true wake-on-MQTT: see the warning block in `power_save.h`. It was
  implemented and tested, and it does not work on this chip.

### 12. Power save (`power_save.h`)

Two modes, driven by BOOT-button activity:

- **ACTIVE** — everything as described above. Entered at boot and on every press;
  lasts `PS_ACTIVE_MS` (1 min) after the last press.
- **SAVING** — panel off (`displaySleep()`), no rendering, background fetch tasks
  paused (they poll `powerSaveIsSaving()`). Every `PS_CYCLE_MS` (30 s) the radio
  comes up (`wifiResume()`), publishes one report (`mqttPublishReading()`), then
  drops the network (`mqttReportSuspend()` + `wifiSuspend()`) for the rest of the
  cycle. `PS_WINDOW_MS` (20 s) caps the online time when the network is down.
  The active-mode publish rate (`MQTT_PUBLISH_MS`, 10 s) is unchanged — it only
  applies while somebody is actually watching the display.
- In **simple mode** (§15) there is no network, so `powerSaveBegin(..., false)`
  turns the reports off: SAVING only blanks the panel. The cycles still roll, so
  idling is paced the same, but none of them asks `main` for a report.

Rules of thumb for changes here:

- ⚠️ **`PS_USE_LIGHT_SLEEP` is `false` and must stay that way** while the battery
  emulator runs. A light-sleeping CPU sends no frames, and the motor shuts down
  after ~4 s without one — the bike would cut out a minute after the last button
  press. Everything below describes the light-sleep machinery, which is kept
  working for a build without the emulator.
- ⚠️ **Light sleep resets pin configuration on the ESP32-C3** (the core is built
  with `CONFIG_ESP_SLEEP_GPIO_RESET_WORKAROUND`). Anything holding pin state must
  be re-initialized on wake, or it silently stops working:
  - **I2C / the OLED**: `displayWake()` does `Wire.end()` + `u8g2.begin()`. Sending
    just the panel init sequence is *not* enough — the pins are no longer routed
    to the I2C peripheral, so the writes go nowhere and the screen stays black
    while the rest of the firmware happily keeps running.
  - **BOOT button pull-up**: re-applied after every sleep chunk in `powerSaveIdle()`.
  - **ADC attenuation** on GPIO0: set once in `batterySimBegin()`. Light sleep is
    off, so nothing re-applies it; anyone turning light sleep back on must.
- **Sleep in chunks, don't trust GPIO wake-up alone.** `powerSaveIdle()` sleeps
  `PS_SLEEP_CHUNK_MS` (250 ms) at a time and returns to `loop()`, so the button is
  also polled through the normal debounced path. GPIO wake-up ends a chunk
  instantly when it works; the polling is what guarantees a press is never lost.
  The extra wake-ups cost a few percent of the cycle energy.
- **Light sleep, not deep sleep**: on the ESP32-C3 deep-sleep GPIO wake-up only
  works on RTC pins **GPIO0–GPIO5**, and BOOT is GPIO9 — only light sleep can be
  woken by that button. Light sleep also keeps RAM, `millis()` and the RTC time,
  so page data and the NTP clock survive a wake.
- The **radio is switched off** between reports rather than left associated (an
  association would not survive a minute of sleep); MQTT is torn down first so
  the next cycle reconnects cleanly instead of writing to a dead socket.
- **No known network → no radio.** Out of range of every `WIFI_APS[]` entry (the
  bike, parked), the WiFi manager backs off with the radio off, and a report cycle
  that finds `wifiBackingOff()` is skipped without powering the radio at all. The
  wait grows 1, 2, 4, then 5 min in power save; while the display is on it is
  capped at 20 s (`wifiSetActive()`), so a hotspot switched on next to the board is
  picked up without a button press. A button press ends the back-off early
  (`wifiRetryNow()`, at most one scan per 15 s). Reconnects try the last good AP
  directly before scanning: measured, a power-save report then costs ~0.8 s to
  associate + ~1.4 s TLS + publish. Before this existed the old manager tried six
  APs in turn, 8 s each, forever, with the radio on the whole time.
- The **About page** says what WiFi is doing while not connected: `Scanning...`,
  `Joining <ssid>`, or `No WiFi / retry 12s`.
- ⚠️ A **hidden** SSID never appears in a scan, so it is never tried. Keep the
  `WIFI_APS[]` networks visible.
- `power_save.h` owns only the mode + sleep mechanics; **`main.cpp` drives the
  network side** of a cycle (`powerSaveLoop()`), keeping the module free of
  WiFi/MQTT dependencies.
- No CPU-frequency scaling: the emulator's UART and USB-CDC serial are timing
  sensitive.
- Light sleep suspends USB-CDC serial, so `pio device monitor` and uploads cannot
  reach a sleeping board. `PS_SKIP_SLEEP_ON_USB` (default on) therefore skips light
  sleep whenever a USB host is present (`HWCDC::isPlugged()`, driven by USB SOF
  packets — a computer sends them, a plain charger does not), so development needs
  no wake press. The display still blanks and reports keep their schedule; only the
  CPU stays awake. `PS_USE_LIGHT_SLEEP = false` disables light sleep entirely.

### 13. Dependencies

Add libraries to `platformio.ini` under `lib_deps`.

### 14. Battery emulator (`battery_sim.h`)

Makes a regular 36 V (10s) pack look like an original Giant SyncDrive / Yamaha PW
3-pin battery to the motor. Ported from `syncdrive_emulator_esp32c3_oled.ino`, which
is based on gamerpaddy's Nano sketch (pastebin.com/34SdehGt) and
https://wiki.recessim.com/view/Yamaha_EBike_Battery_Dongle.

- **Protocol:** 2400 baud 8E1, one 19-byte frame every 250 ms on the single DATA
  wire. The motor only checks the checksum and the battery %, and **shuts down after
  ~4 s without a valid frame**. Everything else in the frame is constant or ignored;
  byte 10 is the capacity the bike is told (42 = 400 Wh, 53 = 500 Wh, 84 = 800 Wh).
- **Wiring:** GPIO10 → PC817 LED cathode, anode → 220R → 3V3, so TX low pulls DATA
  low and the idle-high UART leaves DATA released between frames. Pack + → 220k /
  10k → GPIO0 (42 V gives ~1.83 V; it was 330k for a while, and `BATT_R_TOP`
  must always match the fitted part). Bike DATA → R1 / R2 → GPIO4, read only with `BATT_USE_WAKE 1`
  (send only while the motor holds DATA high); the default 0 sends continuously.
  R1 / R2 is **68k / 100k or 22k / 39k** (5 V → 3.0 / 3.2 V; ~2.9 / 3.0 V once the
  motor's 4.7k pull-up loads it), and **never one of each**: 22k over 100k puts
  4.1 V on GPIO4, 68k over 39k never reads high. 10k / 39k does not work either way
  round (4.0 V, or 1.0 V) — the window is ≥ 2.5 V to read high, ≤ 3.3 V to be safe.
  The original sketch used TX = GPIO7 and VBAT = GPIO3; both were already taken
  here. Diagram: `docs/wiring.svg` — the only copy; no PNG is kept in the repo, so
  there is nothing to re-render after an edit. To check an edit visually, render it
  outside the repo with headless Edge:
  `microsoft-edge --headless=new --window-size=1400,1380 --screenshot=/tmp/wiring.png file://$PWD/docs/wiring.svg`.
  The dashed "OPTIONAL" boxes (ADC clamp + 100 nF on GPIO0, TVS on 5 V, fuse in
  the buck's supply lead) are protection only; the emulator works without them.
- ⚠️ **Frames go out from their own FreeRTOS task** (priority 5, above `loop()` and
  the fetch tasks at 1), never from `loop()`, which a TLS reconnect can stall for
  seconds. `vTaskDelayUntil()` keeps the 250 ms grid drift-free. The task must never
  wait on anything but its timer — so it does not log (a USB-CDC write can wait on
  the host); `batterySimUpdate()` prints the `BATT:` status line from `loop()`
  every 5 s instead.
- **No network needed.** The frames depend on nothing but the task's own timer —
  no WiFi, internet or broker — so riding out of range changes nothing. Checked:
  - Whatever the broker connect does to `loop()` (bounded to a few seconds now,
    §11) is irrelevant to the frames: they are not in `loop()`.
  - The task watchdog panics after 5 s, but **no task is subscribed to it**: the
    core leaves the loop WDT off and the sdkconfig does not watch the idle task.
    ⚠️ Don't call `enableLoopWDT()` — it would turn a hung handshake into a reboot,
    i.e. a gap in the frames.
  - Light sleep is off (§12), and the WiFi back-off keeps the radio off with nothing
    in range.
  - **Measured, not assumed:** `gap=<last 5 s>/<since boot>ms` on the `BATT:` line is
    the longest time between two frames, taken in the sender task. 250 is perfect;
    the motor cuts out at ~4000. A pause on purpose (`BATT_USE_WAKE`) is not
    counted. To prove a change harmless, watch it with the router's internet off.
- ⚠️ **No light sleep** — see §12.
- **Reported %** — a voltage-based gauge built to ignore sag, because the motor
  reads this % and a reading that dips on every climb is what cut the motor out
  on hills (gamerpaddy's reason for the floor). A real Yamaha battery counts
  current, so its % never dips; without a current sensor this is the nearest
  equivalent (`BattGauge` in `battery_sim.h`):
  - **Resting-voltage table** per cell, not a straight line: 3.00 V = 0 %,
    3.61 V = 20 %, 3.74 V = 50 %, 4.00 V = 80 %, 4.20 V = 100 % (`BATT_OCV[]`),
    from published rested-OCV tables. Sources disagree by up to ~0.1 V in the
    middle — tune it to your cells rather than trusting it to the last %.
  - **Rest estimate** = the highest 5 s average over the last 5 min. Coasting and
    stops sit near the resting voltage, so sag on any climb shorter than that is
    ignored outright.
  - **Falls** at most 1 % per 20 s (3 %/min; a pack really empties at ≤ ~2 %/min).
  - **Rises** only after the rest estimate has stayed ≥ 3 % higher for 30 min
    (rest after a ride, or charging — gauges wait 30–60 min before trusting a
    resting voltage), and jumps to **100 %** after 2 min at ≥ 4.15 V/cell (end of
    charge).
  - **Floor** `BATT_SOC_FLOOR` (10 %): never reported lower. No latch any more —
    the % no longer bounces, so there is nothing to hold. The pack's own BMS is
    the real low-voltage cut-off.
  - Simulated off-board (extract the "Calibration" … "The sender" block of
    `battery_sim.h` into a host C++ file with a few stubs): over a 60 min ride
    with 1.5 V sag it stays within +3…+8 % of the true level, where the old
    linear 5 s mapping read 15–27 % low; a 10 min continuous climb at 51 % dips
    to 38 % (old: 24 %).
- **Calibrate** with `BATT_VBAT_TRIM` until the battery page agrees with a
  multimeter on the pack.
- GPIO0 is read only by the battery task. `batterySimBegin()` takes the first
  reading itself, before the task exists, so the core's one-time ADC calibration
  setup never races anything.
- **Self-test** (`battery_selftest.h`): UART1's receiver reads our own frames back
  and judges each one byte-perfect or not — header `FF FF 0E 06`, the ten bytes
  that never change, checksum — plus the UART's parity/framing/break/overflow
  errors and the frame rate. A "Self-test" page leads the rotation and a
  `SELFTEST:` line is logged every 5 s. Pass = ~4.0 frames/s, every error 0.
  Select it from the build, no edit needed:
  `PLATFORMIO_BUILD_FLAGS=-DBATT_SELFTEST=2 ~/.platformio/penv/bin/pio run -t upload`
  - `1` **internal loopback**: the TX pad is routed back into the receiver inside
    the chip (input-enable + GPIO matrix). No wiring; proves the firmware side.
    Measured: 82 sent, 82 byte-perfect, 0 errors, 4.00/s.
  - `2` **external loopback** through PC817 → DATA → WAKE divider → GPIO4. DATA needs
    its 5 V pull-up: on the bench a 4.7k from the board's 5V pin to DATA (the
    motor's own pull-up, per avdweb); on the bike the motor provides it. Proves the
    hardware path. With nothing wired it reports 0 frames / `NO SIGNAL` (checked)
    — a failure is reported, never a false pass. Needs `BATT_USE_WAKE 0`
    (compile-time `#error` otherwise).
  - Reading happens in `loop()` with a 1 kB receive buffer (~13 s of frames), never
    in the sender task, so the test cannot disturb the timing it measures.

### 15. Run mode (`run_mode.h`)

A switch (or jumper) from **GPIO20 to GND**, read once at boot:

- **Open → simple** (the default, also what a loose jumper or broken wire gives).
  The radio is never started: `setup()` skips `mqttReportBegin()`,
  `exchangeBegin()`, `weatherBegin()` and `wifiBegin()`, and `loop()` skips the
  WiFi / NTP / MQTT servicing. Pages: battery + About, where About shows
  `Simple mode` and the build stamp (`MM-DD hh:mm`, from `__DATE__` / `__TIME__`).
  The emulator runs exactly as in complex mode. The camera output stays parked off,
  because its command arrives over MQTT.
- **To GND → complex**: everything, as described in the rest of this file.

Rules for changes here:

- **Every network call in `main.cpp` sits behind `runModeIsSimple()`.** A new
  network module has to be started and serviced inside those blocks too, or simple
  mode quietly brings the radio up. Read the switch before any of them starts.
- **Read at boot only.** Changing mode means flipping the switch and resetting.
  Starting and stopping the network side at run time would buy little, and a value
  read once cannot be flipped mid-ride by interference on the ~45k internal pull-up
  (see the phantom presses on GPIO3, §9).
- **Glitches fall back to simple.** Complex needs five samples in a row to read
  LOW. It is the same active-low, internal-pull-up wiring as the buttons, so it
  needs no external part; on a long wire to the handlebar, add a 10k pull-up to
  3V3.

## ⚠️ Credentials

Real WiFi and MQTT credentials live in **`src/secrets.h`**, which is
**git-ignored** (never committed). `wifi_manager.h` and `mqtt_report.h` include
it for `WIFI_APS[]`, `MQTT_HOST`, `MQTT_USER`, and `MQTT_PASS`. A committed
template, `src/secrets.example.h`, documents the shape — on a fresh clone copy
it (`cp src/secrets.example.h src/secrets.h`) and fill in real values. Never put
real credentials in any tracked file.
