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
// without a valid frame.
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
//                   Shared with the Analog page's A0, which therefore shows the
//                   *divided* voltage, not the pack voltage.
//   GPIO4  WAKE  <- bike DATA via 68k / 100k divider (5 V -> ~3 V). Only read with
//                   BATT_USE_WAKE 1; otherwise the pin is left unconfigured.

// ---------------- Pins ----------------
#define BATT_TX_PIN 10
#define BATT_VBAT_PIN 0
#define BATT_WAKE_PIN 4

// 1 = only send while the motor holds DATA high; 0 = send continuously.
#define BATT_USE_WAKE 0

// ---------------- Calibration ----------------
static const float BATT_R_TOP = 220.0f;     // kOhm
static const float BATT_R_BOT = 10.0f;      // kOhm
static const float BATT_VBAT_TRIM = 1.000f; // adjust so the display matches a multimeter
static const float BATT_V_EMPTY = 33.0f;    // 10s pack -> 0 %
static const float BATT_V_FULL = 41.5f;     // 10s pack -> 100 %

static const uint8_t BATT_SOC_FLOOR = 10;   // never report below this (prevents cut-out on hills)
static const uint8_t BATT_SOC_RELEASE = 30; // floor latch releases above this (after charging)

static const uint32_t BATT_PERIOD_MS = 250;  // protocol requirement, do not change
static const uint8_t BATT_AVG_SAMPLES = 20;  // 20 x 250 ms = 5 s average
static const UBaseType_t BATT_TASK_PRIORITY = 5;  // above loop() and the fetch tasks
static const unsigned long BATT_LOG_MS = 5000;    // serial status line, one per average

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
  float packV;          // 5 s average, volts
  uint8_t soc;          // the % actually reported to the motor (after the floor)
  bool lowLatched;      // floor latch engaged: pack is low, reporting SOC_FLOOR
  bool sending;         // frames are going out (always, unless BATT_USE_WAKE)
  uint32_t framesSent;
};

static BatteryReading battState = {0.0f, 100, false, false, 0};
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

static uint8_t battSocFromV(float v) {
  float p = (v - BATT_V_EMPTY) / (BATT_V_FULL - BATT_V_EMPTY) * 100.0f;
  return (uint8_t)constrain((int)(p + 0.5f), 0, 100);
}

// Work out the reported % (with the low-floor latch) and rebuild the frame.
static void battUpdateFrame(float packV, uint8_t &soc, bool &lowLatched) {
  uint8_t s = battSocFromV(packV);
  if (s <= BATT_SOC_FLOOR) lowLatched = true;
  if (lowLatched && s >= BATT_SOC_RELEASE) lowLatched = false;
  soc = lowLatched ? BATT_SOC_FLOOR : max(s, BATT_SOC_FLOOR);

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
  uint8_t soc = 100;
  bool lowLatched = false;
  uint32_t framesSent = 0;
  uint32_t adcSum = 0;
  uint8_t adcN = 0;

  TickType_t lastWake = xTaskGetTickCount();
  for (;;) {
    vTaskDelayUntil(&lastWake, pdMS_TO_TICKS(BATT_PERIOD_MS));

    adcSum += (uint32_t)(battReadPackV() * 1000.0f);
    if (++adcN >= BATT_AVG_SAMPLES) {
      packV = adcSum / (float)adcN / 1000.0f;
      adcSum = 0;
      adcN = 0;
    }

#if BATT_USE_WAKE
    bool sending = digitalRead(BATT_WAKE_PIN) == HIGH;
#else
    bool sending = true;
#endif

    if (sending) {
      battUpdateFrame(packV, soc, lowLatched);
      battSerial.write(battFrame, sizeof(battFrame));
      framesSent++;
    }

    portENTER_CRITICAL(&battMux);
    battState.packV = packV;
    battState.soc = soc;
    battState.lowLatched = lowLatched;
    battState.sending = sending;
    battState.framesSent = framesSent;
    portEXIT_CRITICAL(&battMux);
  }
}

// ---------------- Public API ----------------
// Configure the pins and start sending. Call from setup() as early as possible --
// the bike is waiting for frames -- and after analogBegin().
inline void batterySimBegin() {
#if BATT_USE_WAKE
  pinMode(BATT_WAKE_PIN, INPUT);
#endif
  analogSetPinAttenuation(BATT_VBAT_PIN, ADC_11db);  // ~0..2.5 V at the pin
  // Seed the average with one reading. Doing it here, before the task exists, also
  // means the core's one-time ADC calibration setup runs on this task alone rather
  // than racing the Analog page for it.
  battState.packV = battReadPackV();

  // TX only; idle high = opto LED off = DATA released.
  battSerial.begin(2400, SERIAL_8E1, -1, BATT_TX_PIN);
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

  BatteryReading r = batterySimRead();
  Serial.printf("BATT: V=%.2f soc=%u%% low=%d sending=%d frames=%lu\n",
                r.packV, (unsigned)r.soc, r.lowLatched, r.sending,
                (unsigned long)r.framesSent);
}

// Page: pack voltage, reported %, and a battery bar. No title -- the voltage is
// the point of the page. "LOW" blinks while the floor latch holds (blinking is
// this panel's alarm cue), and the dot at the right flips with every frame sent.
inline void renderBatteryPage() {
  BatteryReading r = batterySimRead();
  char buf[16];

  u8g2.setFont(u8g2_font_helvB10_tr);
  snprintf(buf, sizeof(buf), "%.1fV", r.packV);
  u8g2.drawStr(0, 12, buf);

  u8g2.setFont(u8g2_font_6x10_tr);
  bool showLow = r.lowLatched && (millis() / 500) % 2 == 0;
  snprintf(buf, sizeof(buf), "%u%%%s", (unsigned)r.soc, showLow ? " LOW" : "");
  u8g2.drawStr(0, 24, buf);

  // Battery bar.
  u8g2.drawFrame(0, 28, 66, 11);
  u8g2.drawBox(66, 31, 3, 5);
  u8g2.drawBox(2, 30, (62 * r.soc) / 100, 7);

  // TX activity dot (blinks while frames are going out).
  if (r.sending && (r.framesSent & 1)) u8g2.drawDisc(68, 18, 3);
}
