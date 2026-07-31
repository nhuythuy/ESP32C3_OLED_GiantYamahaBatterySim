#pragma once
#include <Arduino.h>

// Onboard LED as a heartbeat, so it is obvious from across the room that the board
// is alive -- including while the display is blank in power save.
//
//   normal mode : 500 ms on / 500 ms off, an even 1 Hz blink -- "running"
//   power save  :  50 ms on every 5 s, a brief wink       -- "asleep but alive"
//   alert burst : 250/250 ms, an even 2 Hz blink for 5 s  -- "a command arrived"
//
// The burst overrides whichever pattern the mode would use and then hands the LED
// straight back, so it reads as an event against the steady heartbeat rather than
// as a mode change. statusLedAlert() starts it; see handleControlMessage().
//
// THE LED: a plain single-colour LED on GPIO8, **active low** -- the pin sinks the
// current, as built-in LEDs usually do (3V3 -> LED -> resistor -> GPIO). Both facts
// were established by probing this board: a counted-flash sweep over the candidate
// pins identified GPIO8, and the polarity showed up only once the duty cycle became
// asymmetric -- a 50/50 blink looks identical either way round, so the even blink in
// normal mode hid it and the 5 % wink came out as 95 % instead.
//
// It is *not* a WS2812, so neopixelWrite() and RMT play no part: driving it with an
// RMT pulse train leaves the pin's idle level high and the LED simply sits on.
//
// GPIO8 is one of the ESP32-C3's strapping pins, but only at reset -- an LED to
// ground does not hold it low, and nothing here touches it before setup().
//
// The wink needs the CPU awake for its 50 ms, so power_save.h shortens its sleep
// chunk to land exactly on the next transition (see statusLedMsToNextChange).
//
// WHY THE RATE, NOT THE PULSE WIDTH: the pulse cannot usefully go below ~5 ms
// anyway -- powerSaveIdle() floors a sleep chunk at 5 ms (and at 20 ms while USB
// keeps the CPU awake), and the wake-up itself costs ~1 ms of CPU at ~20 mA whether
// the LED is lit for 1 ms or 50 ms. Winking every 5 s instead of every second cuts
// both the LED current and the number of extra wake-ups, and stays visible: at
// ~3 mA lit, this costs roughly 0.035 mA average against a ~1.2 mA power-save
// budget, where 50 ms at 1 Hz cost ~0.18 mA. Set STATUS_LED_ON_SAVING_MS to 0 to
// switch the wink off entirely -- that path adds no wake-ups at all.

#define STATUS_LED_PIN 8
#define STATUS_LED_ON_LEVEL LOW  // active low: the pin sinks the LED's current

// Normal mode: an even 1 Hz blink. Power save: the same visible 50 ms pulse, but
// only every 5 s -- see the note above on why the rate is the lever that matters
// and not the pulse width.
static const unsigned long STATUS_LED_PERIOD_ACTIVE_MS = 1000;
static const unsigned long STATUS_LED_PERIOD_SAVING_MS = 5000;
static const unsigned long STATUS_LED_ON_ACTIVE_MS = 500;  // 50 % of 1 s
static const unsigned long STATUS_LED_ON_SAVING_MS = 50;   // 1 % of 5 s

// Alert burst: a fast even blink that briefly overrides whichever pattern the mode
// would otherwise use, so an event is unmistakable next to the steady heartbeat.
// Used when a command arrives on the MQTT control topic. 2 Hz at 50 % for 5 s is
// exactly ten flashes.
static const unsigned long STATUS_LED_ALERT_MS = 5000;         // how long it lasts
static const unsigned long STATUS_LED_ALERT_PERIOD_MS = 500;   // 2 Hz
static const unsigned long STATUS_LED_ALERT_ON_MS = 250;       // 50 % of 500 ms

static bool statusLedIsOn = false;
static bool statusLedSaving = false;
static unsigned long statusLedCycleMs = 0;
static bool statusLedAlerting = false;
static unsigned long statusLedAlertStartMs = 0;

static void statusLedApply() {
  digitalWrite(STATUS_LED_PIN,
               statusLedIsOn ? STATUS_LED_ON_LEVEL : !STATUS_LED_ON_LEVEL);
}

// Configure the pin and start dark. Call once from setup().
inline void statusLedBegin() {
  pinMode(STATUS_LED_PIN, OUTPUT);
  statusLedIsOn = false;
  statusLedCycleMs = millis();
  statusLedApply();
}

// Pick the duty cycle: the short wink while power saving, the even blink otherwise.
inline void statusLedSetSaving(bool saving) { statusLedSaving = saving; }

// Start the alert burst. Retriggering restarts the 5 s, so a second command
// extends the burst rather than being swallowed by the first.
//
// The cycle is rebased and the LED lit immediately, so the burst opens on a full
// ON phase however far through the previous blink we happened to be -- otherwise a
// command landing just after an ON would show a stunted first flash. The flip side
// is that a command arriving while the heartbeat is already lit merges into it, so
// the first flash of the burst can run long (measured ~690 ms) before the even
// 250/250 takes over. Responding instantly is worth more than a tidy first edge.
inline void statusLedAlert() {
  statusLedAlerting = true;
  statusLedAlertStartMs = millis();
  statusLedCycleMs = statusLedAlertStartMs;
  statusLedIsOn = true;
  statusLedApply();
}

// End the burst once it has run its course. Called from both entry points below
// rather than inside the getters, so those stay free of side effects.
//
// The cycle is rebased on the way out so the heartbeat resumes from a clean start.
// Without that, the burst ends part-way through a 1 Hz cycle and the leftover
// fraction comes out as a stray blip -- measured at 38 ms, an obvious little
// stutter on the tail of the burst.
static void statusLedExpireAlert() {
  if (statusLedAlerting &&
      (millis() - statusLedAlertStartMs) >= STATUS_LED_ALERT_MS) {
    statusLedAlerting = false;
    statusLedCycleMs = millis();
  }
}

static unsigned long statusLedOnMs() {
  if (statusLedAlerting) return STATUS_LED_ALERT_ON_MS;
  return statusLedSaving ? STATUS_LED_ON_SAVING_MS : STATUS_LED_ON_ACTIVE_MS;
}

static unsigned long statusLedPeriodMs() {
  if (statusLedAlerting) return STATUS_LED_ALERT_PERIOD_MS;
  return statusLedSaving ? STATUS_LED_PERIOD_SAVING_MS : STATUS_LED_PERIOD_ACTIVE_MS;
}

// Drive the LED. Call every loop from main -- including between power-save sleep
// chunks, which is what makes the wink land on time.
inline void statusLedUpdate() {
  statusLedExpireAlert();  // may hand the LED back to the mode's own pattern
  unsigned long now = millis();
  unsigned long elapsed = now - statusLedCycleMs;
  // Start a new cycle -- also the path that resyncs after a long sleep, and after a
  // mode change shortened the period under our feet (5 s saving -> 1 s normal).
  if (elapsed >= statusLedPeriodMs()) {
    statusLedCycleMs = now;
    elapsed = 0;
  }

  bool on = elapsed < statusLedOnMs();
  if (on != statusLedIsOn) {
    statusLedIsOn = on;
    statusLedApply();
  }
}

// Re-assert the pin after a light sleep, which resets pin configuration on this
// chip -- the same reason the button's pull-up is re-applied and displayWake()
// rebuilds the I2C bus. Without this the LED would go dark for up to a second
// (until the next transition), or stay dark if the pin came back as an input.
inline void statusLedResume() {
  pinMode(STATUS_LED_PIN, OUTPUT);
  statusLedApply();
}

// Milliseconds until the LED must change state. power_save.h caps its sleep chunk
// with this, so the CPU is awake exactly when the wink starts and ends instead of
// stretching it to a whole chunk.
inline unsigned long statusLedMsToNextChange() {
  statusLedExpireAlert();
  unsigned long elapsed = millis() - statusLedCycleMs;
  unsigned long periodMs = statusLedPeriodMs();
  if (elapsed >= periodMs) return 0;
  unsigned long onMs = statusLedOnMs();
  if (elapsed < onMs) return onMs - elapsed;  // on now -> until it goes off
  return periodMs - elapsed;                  // off now -> until the next cycle
}
