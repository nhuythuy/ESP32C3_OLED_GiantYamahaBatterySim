#pragma once
#include <Arduino.h>

#include "display.h"
#include "battery_sim.h"

// Self-test of the battery emulator's output: UART1's receiver reads our own
// frames back and every one is checked. Enabled with BATT_SELFTEST in
// battery_sim.h (1 = internal loopback, no wiring; 2 = through the PC817, DATA and
// the 68k/100k divider into GPIO4). Off in normal builds, where the functions
// below compile to nothing.
//
// A frame counts as OK only if it is byte-perfect: header FF FF 0E 06, the ten
// bytes that never change identical to what we send, and a correct checksum. On
// top of that the UART itself reports parity, framing, break and overflow errors.
// A healthy line shows ~4.0 OK frames per second and every error counter at 0.
//
// What a failing external test points to:
//   NO SIGNAL, nothing at all -> DATA has no pull-up, or the divider/GPIO4 wiring
//                                is open (the receiver never sees a high).
//   break errors              -> DATA stuck low: opto wired inverted (LED always
//                                on), or collector/emitter swapped.
//   parity/framing/checksum   -> edges too slow or noisy: check the opto's
//                                collector load and the divider values.
//
// Reading happens in loop() (batterySelfTestUpdate), never in the sender task, so
// the test cannot disturb the frame timing it is measuring.

#if BATT_SELFTEST

struct BattSelfTest {
  uint32_t ok;           // byte-perfect frames
  uint32_t badChecksum;  // header found, checksum wrong
  uint32_t badConst;     // checksum right but a constant byte differs
  uint32_t junk;         // bytes dropped while hunting for a header
  uint32_t lastOkMs;     // when the last OK frame was completed
  float rate;            // OK frames per second over the last log period
  uint8_t last[19];      // the last OK frame, for the log
};

static BattSelfTest battST = {};
static uint8_t battStBuf[19];
static uint8_t battStPos = 0;
static const uint8_t BATT_ST_HEADER[4] = {0xFF, 0xFF, 0x0E, 0x06};
// Frame bytes the emulator never changes; anything but [4] %, [8..9] voltage,
// [15] LEDs and [18] checksum.
static const uint8_t BATT_ST_CONST[] = {5, 6, 7, 10, 11, 12, 13, 14, 16, 17};

// Counted from the UART's event task, read from loop().
static volatile uint32_t battStParity = 0;
static volatile uint32_t battStFraming = 0;
static volatile uint32_t battStBreak = 0;
static volatile uint32_t battStOverflow = 0;

static void battStOnError(hardwareSerial_error_t err) {
  switch (err) {
    case UART_PARITY_ERROR: battStParity++; break;
    case UART_FRAME_ERROR:  battStFraming++; break;
    case UART_BREAK_ERROR:  battStBreak++; break;
    case UART_BUFFER_FULL_ERROR:
    case UART_FIFO_OVF_ERROR: battStOverflow++; break;
    default: break;
  }
}

// Every way the line can be wrong (junk at start-up is normal, so not counted).
static uint32_t battStErrors() {
  return battST.badChecksum + battST.badConst + battStParity + battStFraming +
         battStBreak + battStOverflow;
}

static void battStFeed(uint8_t b) {
  battStBuf[battStPos++] = b;
  // Keep the buffer aligned on a header: drop leading bytes until what is there
  // could be the start of FF FF 0E 06.
  while (battStPos > 0) {
    uint8_t n = (battStPos < 4) ? battStPos : 4;
    bool aligned = true;
    for (uint8_t i = 0; i < n; i++) {
      if (battStBuf[i] != BATT_ST_HEADER[i]) { aligned = false; break; }
    }
    if (aligned) break;
    memmove(battStBuf, battStBuf + 1, --battStPos);
    battST.junk++;
  }
  if (battStPos < sizeof(battStBuf)) return;
  battStPos = 0;  // a whole frame: judge it

  uint8_t c = battStBuf[0];
  for (uint8_t i = 1; i < 18; i++) c -= battStBuf[i];
  if (c != battStBuf[18]) {
    battST.badChecksum++;
    return;
  }
  for (uint8_t i : BATT_ST_CONST) {
    if (battStBuf[i] != battFrame[i]) {  // safe to read: the task never writes these
      battST.badConst++;
      return;
    }
  }
  battST.ok++;
  battST.lastOkMs = millis();
  memcpy(battST.last, battStBuf, sizeof(battST.last));
}

inline void batterySelfTestBegin() {
  battSerial.onReceiveError(battStOnError);
  Serial.printf("SELFTEST: on (%s loopback)\n", BATT_SELFTEST == 1 ? "internal" : "external");
}

// Call every loop: drain the receiver, judge each frame, log every 5 s.
inline void batterySelfTestUpdate() {
  while (battSerial.available()) battStFeed((uint8_t)battSerial.read());

  static unsigned long lastLogMs = 0;
  static uint32_t lastOk = 0;
  unsigned long now = millis();
  if ((now - lastLogMs) < 5000) return;
  battST.rate = (battST.ok - lastOk) * 1000.0f / (float)(now - lastLogMs);
  lastOk = battST.ok;
  lastLogMs = now;

  Serial.printf("SELFTEST: ok=%lu (%.2f/s) checksum=%lu const=%lu parity=%lu framing=%lu "
                "break=%lu overflow=%lu junk=%lu  last:",
                (unsigned long)battST.ok, battST.rate, (unsigned long)battST.badChecksum,
                (unsigned long)battST.badConst, (unsigned long)battStParity,
                (unsigned long)battStFraming, (unsigned long)battStBreak,
                (unsigned long)battStOverflow, (unsigned long)battST.junk);
  for (uint8_t i = 0; i < sizeof(battST.last); i++) Serial.printf(" %02X", battST.last[i]);
  Serial.println();
}

// Page: OK count, then the rate when all is well -- or a blinking alarm.
inline void renderSelfTestPage() {
  drawTitleFit("Self-test");
  u8g2.setFont(u8g2_font_6x10_tf);
  char line[16];
  snprintf(line, sizeof(line), "ok %lu", (unsigned long)battST.ok);
  drawCentered(line, 24);

  bool blinkOn = (millis() / 500) % 2 == 0;
  uint32_t errors = battStErrors();
  if (battST.ok == 0 || (millis() - battST.lastOkMs) > 2000) {
    if (blinkOn) drawCentered("NO SIGNAL", 38);
  } else if (errors) {
    snprintf(line, sizeof(line), "err %lu", (unsigned long)errors);
    if (blinkOn) drawCentered(line, 38);
  } else if (battST.rate <= 0.0f) {
    drawCentered("checking", 38);  // frames OK, first rate due within 5 s
  } else {
    snprintf(line, sizeof(line), "%.1f/s", battST.rate);
    drawCentered(line, 38);
  }
}

#else  // BATT_SELFTEST == 0: nothing to do

inline void batterySelfTestBegin() {}
inline void batterySelfTestUpdate() {}

#endif
