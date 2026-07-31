# ESP32-C3 OLED Demo — Project Conventions

Working conventions for this project. Follow them for new work so they don't
need restating each session.

## What this is

An **ESP32-C3** driving a **0.42" 72×40 SSD1306 OLED** (PlatformIO + Arduino
framework). It shows a multi-page display and publishes sensor data over MQTT:

- **Clock** page — NTP-synced date/time (Europe/Oslo).
- **DHT11** page — temperature / humidity.
- **Analog** page — two ADC input voltages.
- **MQTT** page — publish-rate stats (last minute / last day).
- Publishes DHT11 readings as JSON to a HiveMQ Cloud broker every 10 s.
- **Power save** — after 1 minute without a BOOT press the display goes black and
  the board only wakes every 5 minutes to publish one reading (see §12).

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
| `wifi_manager.h` | Non-blocking multi-AP WiFi manager (`WIFI_APS[]` list, `wifiBegin()`, `wifiUpdate()`). |
| `clock_page.h` | NTP setup + clock page. |
| `dht_sensor.h` | DHT11 data + its page. |
| `analog_page.h` | Analog inputs + their page. |
| `mqtt_report.h` | MQTT publishing (TLS to HiveMQ). |
| `mqtt_page.h` | Publish-rate stats + their page. |
| `exchange_page.h` | NOK/VND + USD/NOK rates, fetched in a background task. |
| `weather_page.h` | Sunrise/sunset + next rain/snow (or sky), fetched in a background task. |
| `about_page.h` | Connected WiFi SSID + IP address. |
| `power_save.h` | Normal/power-save mode machine: idle timeout, panel off, CPU light sleep, BOOT-button wake-up. |
| `status_led.h` | Onboard LED heartbeat: 1 Hz even blink normally, 1 Hz 5 % wink in power save. |
| `cam_power.h` | Camera power output on GPIO7, switched by the `{"PowerCam":0/1}` MQTT command. |

### 2. Header-only, single translation unit

The toolchain is `-std=gnu++11` (no C++17 `inline` variables), so:

- The project compiles as a **single `.cpp`** (`main.cpp`). Every other module is
  a **header-only `.h`** included once (guarded by `#pragma once`).
- Globals (`u8g2`, `dht`, `mqttClient`, bucket arrays, …) are defined **directly
  in their headers**; free functions are marked `inline`.
- **Consequence:** do **not** add a second `.cpp` that includes these headers —
  it causes multiple-definition linker errors. If a second `.cpp` ever becomes
  necessary, move the offending global definitions into a `.cpp` first.

### 3. The page system

- A **page** is a `void (*PageRenderFn)()` that draws into an already-cleared
  `u8g2` buffer (type + frame helpers in `display.h`).
- The **active pages and their order** are the `PAGES[]` array in `main.cpp`.
- **To add a page:** (1) create a module exposing a `renderXxxPage()` (plus its
  data), then (2) append it to `PAGES[]`. Auto-switching, the BOOT button, and
  the idle timeout then handle it automatically — nothing else changes.

### 4. Page module shape (mirror the existing ones)

- `xxxBegin()` — one-time init, called from `setup()`.
- A data accessor returning a struct (e.g. `dhtRead()` → `{valid, …}`).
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
  run together.
- ⚠️ **Verify a layout by dumping the frame buffer, not by trusting font metrics.**
  `u8g2.getAscent()` reports the nominal ascent and misses per-glyph overshoot —
  logisoso18's `3` puts a pixel a row *below* the baseline, which is what made an
  18 px temperature collide with the line beneath it. Render into the buffer and
  print `getBufferPtr()` as ASCII (one line per row) to see exactly which rows are
  inked; it costs one throwaway block in `setup()` and settles the question
  without looking at the panel.

### 6. Non-blocking main loop

- **Never block** in `loop()`. Use `millis()`-based timing, no long `delay()`.
- WiFi connects in the background so pages keep switching while it connects.
- Rendering is throttled to `RENDER_INTERVAL_MS`; pages auto-advance every
  `AUTO_SWITCH_MS`; the manual hold times out after `MANUAL_TIMEOUT_MS`.
- A blocking network fetch (e.g. the exchange-rate HTTPS GET) runs in a
  background FreeRTOS task, never in `loop()`; the page renders cached values.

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
Examples: DHT11 shows a blinking `N/A`; the MQTT page blinks its header and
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
| GPIO4 | DHT11 data |
| GPIO7 | Camera power output (`cam_power.h`), **active high** by default |
| GPIO0 / GPIO1 | Analog inputs A0 / A1 (ADC1_CH0 / CH1) |

- Avoid strapping pins **GPIO2 / GPIO8 / GPIO9** for new peripherals. GPIO8 already
  hosts the onboard LED; it only matters as a strapping pin at reset, and an LED to
  ground does not hold it low.
- The onboard LED is **not** a WS2812, despite what the board profile's variant
  header (`PIN_NEOPIXEL 2`) suggests — that belongs to the Adafruit QT Py this
  project borrows its board definition from. Driving GPIO8 with an RMT pulse train
  leaves the pin idling high, so the LED just sits on; use `digitalWrite`.
- **GPIO7 and GPIO10 are the only free pins left.** The variant header claims them as
  the default SPI MOSI/SCK, but no SPI peripheral exists here, so they are the pins to
  reach for. GPIO7 is now the camera output; GPIO10 is the last spare. Prefer these
  over GPIO0–GPIO5 for plain outputs — those are the only deep-sleep-capable wake
  pins and should be kept for inputs.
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
  {"ts":"2026-07-28T08:46:32.508Z","fs":{"temperature":23.4,"humidity":45,"powercam":0}}
  ```

  Anything unavailable is JSON `null`, never a sentinel value: `ts` until NTP has
  set the clock, a field when its sensor did not answer.
- `setInsecure()` (skip cert validation) is used for the demo; pin HiveMQ's CA
  with `setCACert(...)` for production.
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
- Why there is no true wake-on-MQTT: see the warning block in `power_save.h`. It was
  implemented and tested, and it does not work on this chip.

### 12. Power save (`power_save.h`)

Two modes, driven by BOOT-button activity:

- **ACTIVE** — everything as described above. Entered at boot and on every press;
  lasts `PS_ACTIVE_MS` (1 min) after the last press.
- **SAVING** — panel off (`displaySleep()`), no rendering, background fetch tasks
  paused (they poll `powerSaveIsSaving()`). Every `PS_CYCLE_MS` (5 min) the board
  wakes, brings the radio up (`wifiResume()`), reads the DHT11 and publishes one
  report (`mqttPublishReading()`), then drops the network
  (`mqttReportSuspend()` + `wifiSuspend()`) and light-sleeps out the rest of the
  cycle. `PS_WINDOW_MS` (20 s) caps the awake time when the network is down.
  The active-mode publish rate (`MQTT_PUBLISH_MS`, 10 s) is unchanged — it only
  applies while somebody is actually watching the display.
- The first DHT11 read after a wake usually fails (pin config reset), so the cycle
  retries the sensor for up to `PS_SENSOR_WAIT_MS` (6 s) before publishing rather
  than sending nulls. The wait is skipped entirely unless `dhtEverValid()` — with
  no sensor fitted it would otherwise keep the board awake every cycle for nothing.

Rules of thumb for changes here:

- ⚠️ **Light sleep resets pin configuration on the ESP32-C3** (the core is built
  with `CONFIG_ESP_SLEEP_GPIO_RESET_WORKAROUND`). Anything holding pin state must
  be re-initialized on wake, or it silently stops working:
  - **I2C / the OLED**: `displayWake()` does `Wire.end()` + `u8g2.begin()`. Sending
    just the panel init sequence is *not* enough — the pins are no longer routed
    to the I2C peripheral, so the writes go nowhere and the screen stays black
    while the rest of the firmware happily keeps running.
  - **BOOT button pull-up**: re-applied after every sleep chunk in `powerSaveIdle()`.
  - **ADC attenuation**: `analogBegin()` is re-run from `leavePowerSave()`.
  - The DHT11 driver sets its own pin mode on every read, so it needs nothing.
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
- `power_save.h` owns only the mode + sleep mechanics; **`main.cpp` drives the
  network side** of a cycle (`powerSaveLoop()`), keeping the module free of
  WiFi/MQTT dependencies.
- No CPU-frequency scaling: the DHT11 bit-banging and USB-CDC serial are timing
  sensitive, and the CPU is light-sleeping ~95 % of the time anyway.
- Light sleep suspends USB-CDC serial, so `pio device monitor` and uploads cannot
  reach a sleeping board. `PS_SKIP_SLEEP_ON_USB` (default on) therefore skips light
  sleep whenever a USB host is present (`HWCDC::isPlugged()`, driven by USB SOF
  packets — a computer sends them, a plain charger does not), so development needs
  no wake press. The display still blanks and reports keep their schedule; only the
  CPU stays awake. `PS_USE_LIGHT_SLEEP = false` disables light sleep entirely.

### 13. Dependencies

Add libraries to `platformio.ini` under `lib_deps`.

## ⚠️ Credentials

Real WiFi and MQTT credentials live in **`src/secrets.h`**, which is
**git-ignored** (never committed). `wifi_manager.h` and `mqtt_report.h` include
it for `WIFI_APS[]`, `MQTT_HOST`, `MQTT_USER`, and `MQTT_PASS`. A committed
template, `src/secrets.example.h`, documents the shape — on a fresh clone copy
it (`cp src/secrets.example.h src/secrets.h`) and fill in real values. Never put
real credentials in any tracked file.
