#pragma once
#include <Arduino.h>

#include "display.h"

// Giant SyncDrive / Yamaha PW (3-pin) battery emulator: lets a regular 36 V (10s)
// pack stand in for the original battery by sending the motor the status frames
// the original pack's BMS would. Data + page in one file, like every module here.
//
// Ported from syncdrive_emulator_esp32c3_oled.ino, which is based on gamerpaddy's
// Nano sketch (pastebin.com/34SdehGt) and
// https://wiki.recessim.com/view/Yamaha_EBike_Battery_Dongle
//
// PROTOCOL: 2400 baud 8E1, one 19-byte frame every 250 ms on the single DATA wire.
// The motor only checks the checksum and the battery %, and shuts down after ~4 s
// without a valid frame (~2 s at power-on).
//
// ⚠️ TIMING IS THE WHOLE JOB. Frames go out from their own FreeRTOS task, never from
// loop(): loop() can stall for seconds at a time (an MQTT/TLS reconnect is a
// blocking handshake), and a gap of ~4 s cuts the motor out mid-ride. The task runs
// above loop() and the fetch tasks (priority 1), so it preempts all of them. For
// the same reason power save must never light-sleep -- a sleeping CPU sends
// nothing. See PS_USE_LIGHT_SLEEP in power_save.h.
//
// WIRING (the pins differ from the original sketch's TX=7 / VBAT=3, which this
// project already used -- GPIO7 is the camera output, GPIO3 the second button):
//
//   GPIO10 TX    -> PC817 LED cathode; anode -> 220R -> 3V3. TX low = DATA pulled
//                   low. A UART idles high, so between frames the opto is off and
//                   DATA is released.
//   GPIO0  VBAT  <- pack + via 220k / 10k divider (ADC1_CH0): 42 V -> ~1.83 V.
//                   BATT_R_TOP / BATT_R_BOT below must match the fitted resistors.
//   GPIO4  WAKE  <- bike DATA via a 68k / 100k or 22k / 39k divider (5 V -> 3.0 / 3.2 V),
//                   one pair or the other, never mixed. Only read with
//                   BATT_USE_WAKE 1 (or as the receiver of BATT_SELFTEST 2);
//                   otherwise the pin is left unconfigured.

// ---------------- Pins ----------------
#define BATT_TX_PIN 10
#define BATT_VBAT_PIN 0
#define BATT_WAKE_PIN 4

// 1 = only send while the motor holds DATA high; 0 = send continuously.
#define BATT_USE_WAKE 0

// Self-test: UART1's receiver reads our own frames back and battery_selftest.h
// checks every byte (header, constants, checksum), the rate, and the UART's
// parity/framing errors. Shown on a "Self-test" page and logged every 5 s.
//   0 = off -- normal use.
//   1 = internal loopback: the TX pin is fed back into the receiver inside the
//       chip. No wiring at all; proves the firmware side (frames, checksum, timing).
//   2 = external loopback: the frames travel TX -> PC817 -> DATA -> WAKE
//       divider -> GPIO4 (RX), so the opto, its resistor and the divider are all
//       in the path. DATA needs its 5 V pull-up: on the bench a 4.7k from the
//       board's 5V pin to DATA, standing in for the motor's own 4.7k; on the bike
//       the motor provides it, so the test also runs with the bike connected.
// Set it from the command line without editing anything:
//   PLATFORMIO_BUILD_FLAGS=-DBATT_SELFTEST=2 ~/.platformio/penv/bin/pio run -t upload
#ifndef BATT_SELFTEST
#define BATT_SELFTEST 0
#endif

#if BATT_SELFTEST == 2 && BATT_USE_WAKE
#error "BATT_SELFTEST 2 uses GPIO4 as the UART receiver; set BATT_USE_WAKE to 0"
#endif
#if BATT_SELFTEST == 1
#include <esp_rom_gpio.h>
#include <soc/gpio_sig_map.h>
#include <soc/gpio_periph.h>
#include <soc/io_mux_reg.h>
#endif

// ---------------- Calibration ----------------
static const float BATT_R_TOP = 220.0f;     // kOhm -- was 330k for a while; must match the fitted part
static const float BATT_R_BOT = 10.0f;      // kOhm
static const float BATT_VBAT_TRIM = 1.000f; // adjust so the display matches a multimeter

static const uint32_t BATT_PERIOD_MS = 250;  // protocol requirement, do not change
static const uint8_t BATT_AVG_SAMPLES = 20;  // 20 x 250 ms = 5 s average
static const UBaseType_t BATT_TASK_PRIORITY = 5;  // above loop() and the fetch tasks
static const unsigned long BATT_LOG_MS = 5000;    // serial status line, one per average

// ---------------- State of charge ----------------
// The % is worked out the way a voltage-based pack gauge does it, with the two
// things that make that trustworthy: a RESTING-voltage table instead of a straight
// line, and protection against SAG -- the motor reads this %, and a reading that
// dips on every climb is what cut the motor out on hills for the original sketch.
// (A real Yamaha battery counts current, so its % never dips under load; this is
// the closest a voltage-only gauge gets without a current sensor.)
//
//  1. Rest estimate: the HIGHEST 5 s average over the last BATT_PEAK_SLOTS x 30 s
//     (5 min). Coasting and stops sit close to the resting voltage, so sag on any
//     climb shorter than that is ignored completely.
//  2. Falling: the reported % follows the rest estimate down, but by at most 1 %
//     per BATT_FALL_STEP_MS -- faster than a pack really empties (~2 %/min at
//     full power), slow enough to ride out a long climb.
//  3. Rising: only once the rest estimate has stayed BATT_RISE_MARGIN % higher for
//     BATT_RISE_AFTER_MS -- after a rest (the voltage recovers when the load goes)
//     or while charging. Gauges wait 30-60 min before trusting a resting voltage;
//     while charging the % therefore climbs in steps every 30 min.
//  4. Full: BATT_FULL_MV per cell or more for BATT_FULL_HOLD_MS -> 100 % at once,
//     like a gauge resetting at the end of charge. Only a full pack at rest or on
//     the charger gets that high, so riding never triggers it, and a ride started
//     straight off the charger does not begin at a stale 30-min step.
//  5. Floor: never report below BATT_SOC_FLOOR, so the motor cannot cut out on a
//     low reading. The pack's own BMS is the real low-voltage cut-off.
//
// Resting voltage per cell -> %, NMC Li-ion (4.20 V full). Points from published
// rested-OCV tables (see CLAUDE.md §14); sources differ by up to ~0.1 V in the
// middle, so tune it to your cells if the % disagrees with your experience.
struct BattOcvPoint { uint16_t mv; uint8_t pct; };
static const BattOcvPoint BATT_OCV[] = {
  {3000, 0}, {3610, 20}, {3740, 50}, {4000, 80}, {4200, 100},
};
static const uint8_t BATT_CELLS = 10;

static const uint8_t BATT_PEAK_SLOTS = 10;           // x BATT_PEAK_SLOT_MS = 5 min window
static const uint32_t BATT_PEAK_SLOT_MS = 30000;
static const uint32_t BATT_FALL_STEP_MS = 20000;     // falls at most 1 % per 20 s (3 %/min)
static const uint8_t BATT_RISE_MARGIN = 3;           // rises only if this many % higher...
static const uint32_t BATT_RISE_AFTER_MS = 30UL * 60000UL;  // ...for this long
static const uint16_t BATT_FULL_MV = 4150;           // per cell: at or above this...
static const uint32_t BATT_FULL_HOLD_MS = 120000;    // ...for 2 min = full, 100 %
static const uint8_t BATT_SOC_FLOOR = 10;            // never report below this

// UART1, TX only. Its 128-byte hardware FIFO holds a whole frame, so a write
// returns at once and the ~87 ms on the wire happen in hardware.
static HardwareSerial &battSerial = Serial1;

static uint8_t battFrame[19] = {
  255, 255, 14, 6,  // [0..3]   header
  100,              // [4]      battery %
  25,               // [5]      unknown, constant
  1, 110,           // [6..7]   temperature x0.05 C (ignored by motor)
  2, 199,           // [8..9]   voltage x0.05 V (filled in)
  42,               // [10]     capacity: 42=400Wh 53=500Wh 84=800Wh
  248, 1,           // [11..12] constant
  24,               // [13]     24 = no charger, 0 = charging
  17,               // [14]     constant
  240,              // [15]     LEDs, high nibble
  0, 110,           // [16..17] current mA (ignored by motor)
  0                 // [18]     checksum
};

// Snapshot of the emulator for the page and the log. Written by the task, read by
// loop(), so it is only ever copied whole under battMux.
struct BatteryReading {
  float packV;          // 5 s average, volts -- what the pack measures right now
  float restV;          // rest estimate the % is based on (5 min peak of packV)
  uint8_t soc;          // the % actually reported to the motor (after the floor)
  bool atFloor;         // pack is low: reporting BATT_SOC_FLOOR
  bool sending;         // frames are going out (always, unless BATT_USE_WAKE)
  uint32_t framesSent;
  // Longest time between two consecutive frames, measured in the sender task.
  // Nominal 250 ms; the motor cuts out at ~4000. A pause on purpose (BATT_USE_WAKE,
  // motor off) is not counted. This is how to prove that nothing -- WiFi, a TLS
  // handshake that hangs without internet, a flash write -- holds the frames up.
  uint32_t gapMaxMs;    // since boot
  uint32_t gapRecentMs; // since the last BATT: log line (reset by batterySimUpdate)
};

static BatteryReading battState = {0.0f, 0.0f, 100, false, false, 0, 0, 0};
static portMUX_TYPE battMux = portMUX_INITIALIZER_UNLOCKED;

// ---------------- Helpers ----------------
// Byte 0 minus bytes 1..17, mod 256.
static uint8_t battChecksum() {
  uint8_t c = battFrame[0];
  for (uint8_t i = 1; i < 18; i++) c -= battFrame[i];
  return c;
}

static float battReadPackV() {
  uint32_t mv = 0;
  for (int i = 0; i < 8; i++) mv += analogReadMilliVolts(BATT_VBAT_PIN);
  return (mv / 8.0f) / 1000.0f * ((BATT_R_TOP + BATT_R_BOT) / BATT_R_BOT) * BATT_VBAT_TRIM;
}

// Pack voltage -> % through the resting-voltage table, linear between points.
static uint8_t battSocFromV(float packV) {
  const size_t n = sizeof(BATT_OCV) / sizeof(BATT_OCV[0]);
  float mv = packV * 1000.0f / BATT_CELLS;
  if (mv <= BATT_OCV[0].mv) return BATT_OCV[0].pct;
  if (mv >= BATT_OCV[n - 1].mv) return BATT_OCV[n - 1].pct;
  size_t i = 1;
  while (mv > BATT_OCV[i].mv) i++;
  const BattOcvPoint &a = BATT_OCV[i - 1];
  const BattOcvPoint &b = BATT_OCV[i];
  float pct = a.pct + (mv - a.mv) * (b.pct - a.pct) / (float)(b.mv - a.mv);
  return (uint8_t)(pct + 0.5f);
}

// The sag-resistant gauge (see "State of charge" above). Pure logic on (voltage,
// time), no hardware, so it can be exercised off the board.
struct BattGauge {
  float slotMax[BATT_PEAK_SLOTS];  // highest 5 s average of each finished 30 s slot
  uint8_t slotPos;                 // next slot to overwrite (the oldest)
  float curMax;                    // highest 5 s average of the slot in progress
  uint32_t slotStartMs;
  uint8_t shown;                   // the gauge's %, before the floor
  uint32_t fallFromMs;             // when the last 1 % fall step happened
  bool rising;                     // rest estimate is BATT_RISE_MARGIN above shown...
  uint32_t riseSinceMs;            // ...since this moment
  bool full;                       // 5 s average at/above BATT_FULL_MV per cell...
  uint32_t fullSinceMs;            // ...since this moment
};

static void battGaugeInit(BattGauge &g, float packV, uint32_t nowMs) {
  for (uint8_t i = 0; i < BATT_PEAK_SLOTS; i++) g.slotMax[i] = packV;
  g.slotPos = 0;
  g.curMax = packV;
  g.slotStartMs = nowMs;
  g.shown = battSocFromV(packV);  // at power-up the pack is at rest: trust it at once
  g.fallFromMs = nowMs;
  g.rising = false;
  g.riseSinceMs = nowMs;
  g.full = false;
  g.fullSinceMs = nowMs;
}

static float battGaugeRestV(const BattGauge &g) {
  float v = g.curMax;
  for (uint8_t i = 0; i < BATT_PEAK_SLOTS; i++) {
    if (g.slotMax[i] > v) v = g.slotMax[i];
  }
  return v;
}

// Feed one 5 s average; returns the gauge's % (before the floor).
static uint8_t battGaugeUpdate(BattGauge &g, float packV, uint32_t nowMs) {
  if ((nowMs - g.slotStartMs) >= BATT_PEAK_SLOT_MS) {
    g.slotMax[g.slotPos] = g.curMax;
    g.slotPos = (g.slotPos + 1) % BATT_PEAK_SLOTS;
    g.curMax = packV;
    g.slotStartMs = nowMs;
  } else if (packV > g.curMax) {
    g.curMax = packV;
  }

  // End of charge: the actual (not peak) voltage held at the full level.
  if (packV * 1000.0f / BATT_CELLS >= BATT_FULL_MV) {
    if (!g.full) {
      g.full = true;
      g.fullSinceMs = nowMs;
    } else if ((nowMs - g.fullSinceMs) >= BATT_FULL_HOLD_MS) {
      g.shown = 100;
      g.rising = false;
      g.fallFromMs = nowMs;
      return g.shown;
    }
  } else {
    g.full = false;
  }

  uint8_t raw = battSocFromV(battGaugeRestV(g));
  if (raw < g.shown) {
    g.rising = false;
    if ((nowMs - g.fallFromMs) >= BATT_FALL_STEP_MS) {
      g.shown--;
      g.fallFromMs = nowMs;
    }
  } else {
    g.fallFromMs = nowMs;  // a fall counts its first 20 s from when it starts
    if (raw >= g.shown + BATT_RISE_MARGIN) {
      if (!g.rising) {
        g.rising = true;
        g.riseSinceMs = nowMs;
      } else if ((nowMs - g.riseSinceMs) >= BATT_RISE_AFTER_MS) {
        g.shown = raw;     // rested (or charging) long enough: believe it
        g.rising = false;
      }
    } else {
      g.rising = false;
    }
  }
  return g.shown;
}

// Rebuild the frame for this voltage and reported %.
static void battUpdateFrame(float packV, uint8_t soc) {
  uint16_t vRaw = (uint16_t)(packV / 0.05f + 0.5f);
  uint8_t leds = (soc + 24) / 25;

  battFrame[4] = soc;
  battFrame[8] = vRaw >> 8;
  battFrame[9] = vRaw & 0xFF;
  battFrame[15] = (uint8_t)((0xF0 << (4 - leds)) & 0xF0);
  battFrame[18] = battChecksum();
}

// The sender. vTaskDelayUntil() keeps the 250 ms grid drift-free regardless of
// how long the ADC reads take.
static void batterySimTask(void *) {
  float packV = battState.packV;  // seeded by batterySimBegin() before we start
  BattGauge gauge;
  battGaugeInit(gauge, packV, millis());
  uint8_t shown = gauge.shown;
  uint32_t framesSent = 0;
  uint32_t adcSum = 0;
  uint8_t adcN = 0;
  bool sentLast = false;   // the previous period sent a frame too
  uint32_t lastSentMs = 0;
  uint32_t gapMaxMs = 0;

  TickType_t lastWake = xTaskGetTickCount();
  for (;;) {
    vTaskDelayUntil(&lastWake, pdMS_TO_TICKS(BATT_PERIOD_MS));

    adcSum += (uint32_t)(battReadPackV() * 1000.0f);
    if (++adcN >= BATT_AVG_SAMPLES) {
      packV = adcSum / (float)adcN / 1000.0f;
      adcSum = 0;
      adcN = 0;
      shown = battGaugeUpdate(gauge, packV, millis());
    }
    uint8_t soc = (shown < BATT_SOC_FLOOR) ? BATT_SOC_FLOOR : shown;

#if BATT_USE_WAKE
    bool sending = digitalRead(BATT_WAKE_PIN) == HIGH;
#else
    bool sending = true;
#endif

    uint32_t gapMs = 0;
    if (sending) {
      battUpdateFrame(packV, soc);
      battSerial.write(battFrame, sizeof(battFrame));
      framesSent++;
      uint32_t nowMs = millis();
      if (sentLast) gapMs = nowMs - lastSentMs;
      lastSentMs = nowMs;
      if (gapMs > gapMaxMs) gapMaxMs = gapMs;
    }
    sentLast = sending;

    float restV = battGaugeRestV(gauge);
    portENTER_CRITICAL(&battMux);
    battState.packV = packV;
    battState.restV = restV;
    battState.soc = soc;
    battState.atFloor = shown <= BATT_SOC_FLOOR;
    battState.sending = sending;
    battState.framesSent = framesSent;
    battState.gapMaxMs = gapMaxMs;
    if (gapMs > battState.gapRecentMs) battState.gapRecentMs = gapMs;
    portEXIT_CRITICAL(&battMux);
  }
}

// ---------------- Public API ----------------
// Configure the pins and start sending. Call from setup() as early as possible --
// the bike is waiting for frames.
inline void batterySimBegin() {
#if BATT_USE_WAKE
  pinMode(BATT_WAKE_PIN, INPUT);
#endif
  analogSetPinAttenuation(BATT_VBAT_PIN, ADC_11db);  // ~0..2.5 V at the pin
  // Seed the gauge with one reading -- before the task exists, so the core's
  // one-time ADC calibration setup never races anything.
  battState.packV = battReadPackV();

  // TX idles high = opto LED off = DATA released.
#if BATT_SELFTEST
  // A self-test reads the frames back: room for ~13 s of them, so a loop() stalled
  // in a TLS handshake does not overflow the receive buffer.
  battSerial.setRxBufferSize(1024);
#endif
#if BATT_SELFTEST == 2
  battSerial.begin(2400, SERIAL_8E1, BATT_WAKE_PIN, BATT_TX_PIN);  // RX on GPIO4
#else
  battSerial.begin(2400, SERIAL_8E1, -1, BATT_TX_PIN);  // TX only
#endif
#if BATT_SELFTEST == 1
  // Internal loopback: let the TX pad's own level back in (input enable) and route
  // it to UART1's receiver through the GPIO matrix. The pad keeps driving TX.
  PIN_INPUT_ENABLE(GPIO_PIN_MUX_REG[BATT_TX_PIN]);
  esp_rom_gpio_connect_in_signal(BATT_TX_PIN, U1RXD_IN_IDX, false);
#endif
  xTaskCreate(batterySimTask, "battsim", 4096, nullptr, BATT_TASK_PRIORITY, nullptr);
}

inline BatteryReading batterySimRead() {
  portENTER_CRITICAL(&battMux);
  BatteryReading r = battState;
  portEXIT_CRITICAL(&battMux);
  return r;
}

// Call every loop. Logs one status line per BATT_LOG_MS -- from here rather than
// from the task, because a USB-CDC write can wait on the host and the task must
// never wait on anything but its own timer.
inline void batterySimUpdate() {
  static unsigned long lastLogMs = 0;
  unsigned long now = millis();
  if ((now - lastLogMs) < BATT_LOG_MS) return;
  lastLogMs = now;

  BatteryReading r;
  portENTER_CRITICAL(&battMux);
  r = battState;
  battState.gapRecentMs = 0;  // start the next log period's maximum afresh
  portEXIT_CRITICAL(&battMux);
  // gap=<longest in the last period>/<longest since boot>, ms. 250 is perfect; a
  // stalled loop() must not move it, because the frames do not run in loop().
  Serial.printf("BATT: V=%.2f rest=%.2f soc=%u%% floor=%d sending=%d frames=%lu gap=%lu/%lums\n",
                r.packV, r.restV, (unsigned)r.soc, r.atFloor, r.sending,
                (unsigned long)r.framesSent, (unsigned long)r.gapRecentMs,
                (unsigned long)r.gapMaxMs);
}

// Page: pack voltage, reported %, and a battery bar. No title -- the voltage is
// the point of the page. "LOW" blinks while the % sits on the floor (blinking is
// this panel's alarm cue), and the dot at the right flips with every frame sent.
inline void renderBatteryPage() {
  BatteryReading r = batterySimRead();
  char buf[16];

  u8g2.setFont(u8g2_font_helvB10_tr);
  snprintf(buf, sizeof(buf), "%.1fV", r.packV);
  u8g2.drawStr(0, 12, buf);

  u8g2.setFont(u8g2_font_6x10_tr);
  bool showLow = r.atFloor && (millis() / 500) % 2 == 0;
  snprintf(buf, sizeof(buf), "%u%%%s", (unsigned)r.soc, showLow ? " LOW" : "");
  u8g2.drawStr(0, 24, buf);

  // Battery bar.
  u8g2.drawFrame(0, 28, 66, 11);
  u8g2.drawBox(66, 31, 3, 5);
  u8g2.drawBox(2, 30, (62 * r.soc) / 100, 7);

  // TX activity dot (blinks while frames are going out).
  if (r.sending && (r.framesSent & 1)) u8g2.drawDisc(68, 18, 3);
}
