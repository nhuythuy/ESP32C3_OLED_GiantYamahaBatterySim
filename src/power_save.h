#pragma once
#include <Arduino.h>
#include <esp_sleep.h>
#include <driver/gpio.h>

#include "display.h"

// Power-save mode: the two-state "is anybody watching?" machine.
//
//   ACTIVE  -- everything as before: pages switch, sensors are read, MQTT
//              publishes every MQTT_PUBLISH_MS. Entered at boot and on every
//              BOOT-button press; lasts PS_ACTIVE_MS after the last press.
//   SAVING  -- the panel is off and nothing is drawn. Once every PS_CYCLE_MS the
//              radio comes up, publishes one MQTT report, and goes back off. A
//              BOOT press returns it to ACTIVE for another PS_ACTIVE_MS.
//
// This module owns the *mode* plus the sleep mechanics (panel off, CPU light
// sleep, button wake-up). It deliberately knows nothing about WiFi/MQTT: main.cpp
// drives the network side of a save-mode cycle (see powerSaveLoop() there), and
// the background fetch tasks simply idle while powerSaveIsSaving() is true.
//
// Why *light* sleep and not deep sleep: on the ESP32-C3 deep-sleep GPIO wake-up
// only works on the RTC pins GPIO0-GPIO5, and the BOOT button sits on GPIO9. Any
// GPIO can wake the chip from light sleep, so light sleep is what lets the button
// bring the board back. Light sleep also keeps RAM, the RTC clock (so the NTP
// time survives) and millis(), which keeps the rest of the code unchanged.

// --- Tunables ----------------------------------------------------------------
static const unsigned long PS_ACTIVE_MS = 60000;              // normal window after a press
static const unsigned long PS_CYCLE_MS = 30000;               // save-mode report interval
static const unsigned long PS_WINDOW_MS = 20000;              // max awake time per report

// Light sleep stops the CPU (~hundreds of uA) between reports. With it false the
// CPU keeps running and power save only blanks the display and drops the radio.
//
// ⚠️ MUST STAY false WHILE THE BATTERY EMULATOR RUNS (battery_sim.h). A light-
// sleeping CPU sends no frames, and the motor shuts down after ~4 s without one --
// so turning this on would cut the bike out a minute after the last button press.
// Everything below it (chunked sleep, GPIO wake-up, re-applying pin state) is kept
// working for a build without the emulator.
static const bool PS_USE_LIGHT_SLEEP = false;

// Don't light-sleep while a USB host is attached. Light sleep clock-gates the
// USB-Serial-JTAG peripheral, so `pio device monitor` and firmware uploads fail
// until the board is woken by hand -- easy to forget. While a computer is plugged
// in there is no battery to save anyway, so the CPU stays awake (~25 mA) and USB
// keeps working; the display still blanks and reports still go out on the normal
// PS_CYCLE_MS schedule. On battery (or a dumb charger, which sends no USB frames)
// full light sleep runs as usual. Set to false to always light-sleep.
static const bool PS_SKIP_SLEEP_ON_USB = true;

// ⚠️ DO NOT try to keep the WiFi association alive through light sleep so that the
// broker can push a command down and wake the board. It was tried on this board and
// it does not work:
//
//   esp_sleep_enable_wifi_wakeup() exists, is declared in esp_sleep.h, links
//   against libesp_hw_support.a and returns ESP_OK -- so it all looks right. But
//   with plain manual esp_light_sleep_start() the radio is not kept clocked, the
//   association is silently lost in the first sleep, and no inbound message ever
//   arrives. Measured: the node published nothing at all for 5.5 minutes after
//   entering save mode, when it should report every 5 -- it never noticed it had
//   fallen off the AP, because staying associated meant skipping wifiSuspend(), so
//   nothing ever called wifiResume() to put it back either.
//
// Maintaining a connection across light sleep needs ESP-IDF's *automatic* light
// sleep (esp_pm_configure() with light_sleep_enable), which requires
// CONFIG_PM_ENABLE and CONFIG_FREERTOS_USE_TICKLESS_IDLE. Neither is set in the
// Arduino core's prebuilt sdkconfig, so it is out of reach here without rebuilding
// the core.
//
// What does work, and costs nothing, is a **retained** command: subscribing
// delivers it immediately, so it is picked up at the next wake -- within
// PS_CYCLE_MS. See MQTT_CONTROL_TOPIC in mqtt_report.h.

// Sleep is taken in chunks of this length rather than one long block, so the
// BOOT button is *also* polled the normal debounced way a few times a second.
// GPIO wake-up ends a chunk instantly when it works; the polling is the belt-and
// -braces path, and it is what makes a press register even if the wake-up source
// is not honoured. Each extra wake-up costs ~1 ms of CPU, so at 250 ms the whole
// mechanism adds only a few percent to the cycle's energy.
static const unsigned long PS_SLEEP_CHUNK_MS = 250;

// --- State -------------------------------------------------------------------
static const size_t PS_MAX_WAKE_PINS = 4;

static bool psSaving = false;
static unsigned long psLastActivityMs = 0;  // last button press (or boot)
static unsigned long psCycleStartMs = 0;    // start of the current save-mode cycle
static bool psCycleDone = true;             // this cycle's report is handled
static bool psSleepLogged = false;          // logged this sleep window already
static uint8_t psWakePins[PS_MAX_WAKE_PINS];  // button pins that wake us
static size_t psWakePinCount = 0;
static bool psReports = true;               // each cycle owes a report (has a network)

inline bool powerSaveIsSaving() { return psSaving; }

// Remember which pins wake the board and start the first ACTIVE window. Call
// once from setup(), after pinMode() on the buttons. Any of the pins going low
// ends a sleep, so several buttons can serve as the wake source.
//
// reports = false for a build with no network (SIMPLE mode, run_mode.h): save mode
// then only keeps the panel dark -- the cycles still roll, so idling is paced the
// same, but none of them asks main for a report or logs one.
inline void powerSaveBegin(const uint8_t *wakePins, size_t count, bool reports = true) {
  psReports = reports;
  psWakePinCount = (count > PS_MAX_WAKE_PINS) ? PS_MAX_WAKE_PINS : count;
  for (size_t i = 0; i < psWakePinCount; i++) psWakePins[i] = wakePins[i];
  psLastActivityMs = millis();
}

// True while any wake button is held down (active-low).
static bool psAnyWakePinLow() {
  for (size_t i = 0; i < psWakePinCount; i++) {
    if (digitalRead(psWakePins[i]) == LOW) return true;
  }
  return false;
}

// True while a USB host is actively talking to the board. Driven by USB SOF
// packets, which a computer sends every 1 ms and a plain charger never does, so
// this reads as "sitting on the bench" rather than merely "powered".
static bool psUsbHostPresent() {
#if ARDUINO_USB_CDC_ON_BOOT
  return HWCDC::isPlugged();
#else
  return false;
#endif
}

// Enter save mode: blank the panel and arm the first sleep. The cycle is marked
// done so we sleep first and publish PS_CYCLE_MS from now (active mode has just
// been publishing every 10 s, so there is nothing new to report yet).
static void powerSaveEnter() {
  psSaving = true;
  psCycleStartMs = millis();
  psCycleDone = true;
  psSleepLogged = false;
  displaySleep();
  if (!psReports) {
    Serial.println(F("PS: power save on (display off)"));
    return;
  }
  Serial.print(F("PS: power save on (display off, 1 report every "));
  Serial.print(PS_CYCLE_MS / 1000);
  Serial.println(F(" s)"));
}

// Called on every BOOT press: keeps ACTIVE alive another PS_ACTIVE_MS and, when
// we were saving, brings the display back.
inline void powerSaveNoteActivity() {
  psLastActivityMs = millis();
  if (psSaving) {
    psSaving = false;
    displayWake();
    Serial.println(F("PS: power save off (normal mode)"));
  }
}

// Call every loop. In ACTIVE it enters save mode once the idle window expires;
// in SAVING it starts a new report cycle when the previous one has elapsed.
inline void powerSaveUpdate() {
  unsigned long now = millis();
  if (!psSaving) {
    if ((now - psLastActivityMs) >= PS_ACTIVE_MS) powerSaveEnter();
    return;
  }
  if (psCycleDone && (now - psCycleStartMs) >= PS_CYCLE_MS) {
    psCycleStartMs = now;
    psSleepLogged = false;
    if (psReports) {
      psCycleDone = false;  // time for this cycle's reading + publish
      Serial.println(F("PS: wake for a report"));
    }
  }
}

// True while this save-mode cycle still owes a report.
inline bool powerSaveWorkPending() { return psSaving && !psCycleDone; }

// Mark this cycle's report as handled (published, or given up on).
inline void powerSaveWorkDone() { psCycleDone = true; }

// True once the awake window has run too long -- stop waiting for the network
// and sleep instead of draining the battery on a broken connection.
inline bool powerSaveWindowExpired() {
  return (millis() - psCycleStartMs) >= PS_WINDOW_MS;
}

// Sleep one chunk of the current cycle. Call repeatedly from the loop: it returns
// after at most PS_SLEEP_CHUNK_MS so main can poll the button as usual, and
// returns true when a BOOT press ended the sleep (caller goes back to normal mode).
//
// maxChunkMs shortens the chunk when something must happen sooner -- main passes
// the time until the status LED's next transition, so the 50 ms wink is 50 ms long
// instead of being stretched to a whole chunk. Pass PS_SLEEP_CHUNK_MS for "no
// constraint".
inline bool powerSaveIdle(unsigned long maxChunkMs) {
  unsigned long elapsed = millis() - psCycleStartMs;
  if (elapsed >= PS_CYCLE_MS) return false;  // cycle over; powerSaveUpdate() rolls it
  unsigned long remainMs = PS_CYCLE_MS - elapsed;

  unsigned long chunkMs = (remainMs < PS_SLEEP_CHUNK_MS) ? remainMs : PS_SLEEP_CHUNK_MS;
  if (maxChunkMs < chunkMs) chunkMs = maxChunkMs;
  if (chunkMs < 5) chunkMs = 5;  // never ask the hardware for a ~0 ms sleep

  if (!PS_USE_LIGHT_SLEEP) {
    delay(20);  // just idle; the buttons are polled normally by main
    return false;
  }
  if (PS_SKIP_SLEEP_ON_USB && psUsbHostPresent()) {
    if (!psSleepLogged) {
      psSleepLogged = true;
      Serial.println(F("PS: USB host attached -> staying awake (upload/monitor OK)"));
    }
    delay(20);
    return false;
  }

  // Timer wake-up ends the chunk; level-triggered GPIO wake-up ends it early, as
  // soon as one of the (active-low) buttons is pressed.
  esp_err_t gpioErr = ESP_OK;
  for (size_t i = 0; i < psWakePinCount; i++) {
    esp_err_t e = gpio_wakeup_enable((gpio_num_t)psWakePins[i], GPIO_INTR_LOW_LEVEL);
    if (e != ESP_OK) gpioErr = e;
  }
  if (gpioErr == ESP_OK) gpioErr = esp_sleep_enable_gpio_wakeup();
  esp_sleep_enable_timer_wakeup((uint64_t)chunkMs * 1000ULL);

  if (!psSleepLogged) {  // one line per sleep window, not per chunk
    psSleepLogged = true;
    Serial.print(F("PS: sleeping ~"));
    Serial.print(remainMs / 1000);
    Serial.print(F(" s, button wakes it (gpio wakeup "));
    Serial.print(gpioErr == ESP_OK ? F("armed)") : F("FAILED, polling only)"));
    Serial.println();
    Serial.flush();  // drain the log before the USB/UART stops
  }

  esp_err_t err = esp_light_sleep_start();

  // Light sleep resets pin configuration on the ESP32-C3, so re-apply the
  // buttons' pull-ups: without them the levels read below (and the next wake-up)
  // would be meaningless. Same reason displayWake() rebuilds the I2C bus.
  for (size_t i = 0; i < psWakePinCount; i++) pinMode(psWakePins[i], INPUT_PULLUP);

  bool byButton;
  if (err == ESP_OK) {
    byButton = (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_GPIO);
  } else {
    // Sleep rejected because a wake-up source was already active -- normally a
    // button being held down. Count that as a wake; otherwise just yield, so a
    // rejected sleep can never turn into a full-speed spin.
    byButton = psAnyWakePinLow();
    if (!byButton) delay(20);
  }

  for (size_t i = 0; i < psWakePinCount; i++) {
    gpio_wakeup_disable((gpio_num_t)psWakePins[i]);
  }
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
  if (byButton) Serial.println(F("PS: button pressed -> waking"));
  return byButton;
}
