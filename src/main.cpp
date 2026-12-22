#include <Arduino.h>
#include <WiFi.h>

#include "display.h"
#include "wifi_manager.h"
#include "clock_page.h"
#include "battery_sim.h"
#include "battery_selftest.h"
#include "mqtt_page.h"
#include "mqtt_report.h"
#include "exchange_page.h"
#include "weather_page.h"
#include "about_page.h"
#include "cam_power.h"
#include "power_save.h"
#include "run_mode.h"
#include "status_led.h"

// Buttons. Both are active low: pressed pulls the line to GND, so we enable the
// internal pull-up and treat LOW as "pressed". They are interchangeable -- either
// one advances pages, double-clicks flip the display, and either wakes the board
// out of power save.
//
//   BOOT_BTN_PIN (GPIO9) -- the on-board BOOT/"BO0" button.
//   WAKE_BTN_PIN (GPIO3) -- optional external button: one leg to GPIO3, the other
//     to GND. GPIO3 is deliberate: on the ESP32-C3 only the RTC pins GPIO0..GPIO5
//     can wake the chip from *deep* sleep, and of those GPIO3 is reserved for this
//     button (0 = pack-voltage sense, 1 = spare, 2 = strapping pin, 4 = bike DATA
//     sense, 5 = I2C SDA). Nothing needs to be wired for the firmware to work: with
//     the internal pull-up the pin simply idles high and never reports a press.
#define BOOT_BTN_PIN 9
#define WAKE_BTN_PIN 3

// Set to 1 once a button is actually wired to WAKE_BTN_PIN. Keep it 0 while that
// pin is unconnected: floating on the internal ~45k pull-up it picks up enough
// interference to register the odd phantom press (measured on this board: one in
// ~85 s), and a single spurious press silently holds the board in normal mode for
// another PS_ACTIVE_MS, quietly defeating power save. Fitting the button *with*
// the external 10k pull-up to 3V3 lowers the impedance and removes the problem.
#define USE_WAKE_BTN 0

static const uint8_t BTN_PINS[] = {
  BOOT_BTN_PIN,
#if USE_WAKE_BTN
  WAKE_BTN_PIN,
#endif
};
static const size_t BTN_COUNT = sizeof(BTN_PINS) / sizeof(BTN_PINS[0]);

// Page-switching timing.
static const unsigned long AUTO_SWITCH_MS = 3000;     // auto-advance interval
static const unsigned long MANUAL_TIMEOUT_MS = 10000; // idle -> back to auto
static const unsigned long RENDER_INTERVAL_MS = 60;   // refresh (smooth marquee/anim)
static const unsigned long DEBOUNCE_MS = 40;          // button debounce window
static const unsigned long DOUBLE_CLICK_MS = 350;     // max gap for a double click

// The ordered lists of pages, one per run mode (run_mode.h). To add a sensor page:
// create a module exposing a render function (see battery_sim.h) and append it to
// the list it belongs in -- auto-switching, the BOOT button and the idle timeout
// then handle the new page automatically. SIMPLE mode never starts the radio, so a
// page that shows network data belongs in PAGES_COMPLEX only.
static const PageRenderFn PAGES_COMPLEX[] = {
#if BATT_SELFTEST
  renderSelfTestPage,  // only in a self-test build (BATT_SELFTEST in battery_sim.h)
#endif
  renderBatteryPage,
  renderClockPage,
  renderWeatherPage,
  renderMqttPage,
  renderExchangePage,
  renderAboutPage,
};
static const PageRenderFn PAGES_SIMPLE[] = {
#if BATT_SELFTEST
  renderSelfTestPage,
#endif
  renderBatteryPage,
  renderAboutPage,  // says "Simple mode" + the firmware build instead of WiFi
};

// The list in use: picked in setup() once the mode switch has been read.
static const PageRenderFn *pages = PAGES_COMPLEX;
static size_t pageCount = sizeof(PAGES_COMPLEX) / sizeof(PAGES_COMPLEX[0]);

// Page-switching state machine.
// autoMode == true : pages advance on their own every AUTO_SWITCH_MS.
// autoMode == false: paused on the current page; each BOOT press advances one
//                    page. After MANUAL_TIMEOUT_MS with no press we return to
//                    auto mode.
static size_t currentPage = 0;
static bool autoMode = true;
static unsigned long lastButtonMs = 0;
static unsigned long lastAutoSwitchMs = 0;
static unsigned long lastRenderMs = 0;

// Single/double-click classifier state. A press is held for up to
// DOUBLE_CLICK_MS to see whether a second press follows before it is acted on.
static bool clickPending = false;
static unsigned long firstClickMs = 0;

// Power-save bookkeeping: true while the radio is off between reports.
static bool netSuspended = false;

// How long to keep the broker connection up after a power-save report, so a
// retained command on MQTT_CONTROL_TOPIC has time to arrive and be dispatched
// before the radio goes down again. 0.5 s per 5 min cycle is ~0.2 % of the budget.
static const unsigned long PS_CONTROL_GRACE_MS = 500;
static unsigned long psReportDoneMs = 0;

static void nextPage() {
  currentPage = (currentPage + 1) % pageCount;
}

// Buttons: debounced falling-edge detector over every pin in BTN_PINS. Returns
// true exactly once per physical press, on whichever button was pressed -- they
// are equivalent, so nothing downstream cares which one it was. The state is at
// file scope so buttonSyncAfterWake() can rebase it after a press that woke the
// board out of light sleep.
static int btnLastRaw[BTN_COUNT];
static int btnStable[BTN_COUNT];
static unsigned long btnLastChangeMs[BTN_COUNT];

static bool buttonPressed() {
  unsigned long now = millis();
  bool pressed = false;

  // Every pin is polled on every call (no early return) so their debounce state
  // stays current even when another button is the one that fired.
  for (size_t i = 0; i < BTN_COUNT; i++) {
    int raw = digitalRead(BTN_PINS[i]);
    if (raw != btnLastRaw[i]) {
      btnLastRaw[i] = raw;
      btnLastChangeMs[i] = now;
    }
    // Accept the new level once it has been stable past the debounce window.
    if ((now - btnLastChangeMs[i]) >= DEBOUNCE_MS && raw != btnStable[i]) {
      btnStable[i] = raw;
      if (btnStable[i] == LOW) {  // just pressed
        pressed = true;
        Serial.print(F("BTN: press on GPIO"));  // which button, for diagnosis
        Serial.println(BTN_PINS[i]);
      }
    }
  }
  return pressed;
}

// The press that ends a light sleep is not seen as an edge (the level changed
// while the CPU was stopped), so adopt the current levels as the baseline: that
// press has already done its job (waking us) and only the *next* one should
// count as a click.
static void buttonSyncAfterWake() {
  unsigned long now = millis();
  for (size_t i = 0; i < BTN_COUNT; i++) {
    btnLastRaw[i] = btnStable[i] = digitalRead(BTN_PINS[i]);
    btnLastChangeMs[i] = now;
  }
  clickPending = false;
}

// Leave power-save mode. Everything light sleep may have reset is re-initialized
// here: displayWake() rebuilds the I2C bus + panel. Then the radio comes back and
// the page timers are rebased so the first frame is drawn immediately.
static void leavePowerSave() {
  powerSaveNoteActivity();  // also resets the idle window and wakes the panel
  if (!runModeIsSimple()) {
    wifiRetryNow();  // somebody is here: look for WiFi soon, even if backing off
    if (netSuspended) {
      wifiResume();
      netSuspended = false;
    }
  }
  unsigned long now = millis();
  lastButtonMs = now;
  lastAutoSwitchMs = now;
  lastRenderMs = now - RENDER_INTERVAL_MS;  // draw immediately
}

// Act on a command received on MQTT_CONTROL_TOPIC. Any payload counts as somebody
// asking for the node's attention, so it behaves exactly like a button press: the
// display comes back and normal mode runs for another PS_ACTIVE_MS.
//
// Only one command is pending at a time: mqttOnMessage() keeps a single slot, so if
// two arrive between calls the later one wins. For a state-setting command like
// {"PowerCam":1} that is the right answer anyway -- the final value is what the
// camera should end up at -- but it does mean a rapid burst produces one LED alert
// rather than one per message.
static void handleControlMessage() {
  char cmd[64];
  if (!mqttTakeControlMessage(cmd, sizeof(cmd))) return;
  Serial.print(F("CTRL: command \""));
  Serial.print(cmd);
  Serial.println(F("\" -> normal mode + LED alert"));

  // Offer the payload to each command handler in turn; every module recognises its
  // own key, so adding a command means adding a module, not editing a parser here.
  camPowerHandleCommand(cmd);

  if (powerSaveIsSaving()) leavePowerSave();
  else powerSaveNoteActivity();
  // Flash fast for 5 s so the message is visible on the board itself, not just in
  // the log -- called last, because leavePowerSave() rebases the display timers and
  // this rebases the LED's.
  statusLedAlert();
}

// One iteration of the power-save loop, called from loop() instead of the normal
// work while saving. Two halves of a PS_CYCLE_MS cycle:
//   1. Awake: get online, publish one MQTT report.
//   2. Idle: radio and panel off until the next cycle (or until the BOOT button
//      wakes us, which returns to normal mode). The CPU stays awake throughout --
//      the battery emulator's frames must keep going out (see battery_sim.h).
// In SIMPLE mode only the second half exists: powerSaveBegin() was told there are
// no reports, so no cycle ever owes one, and there is no network to take down.
static void powerSaveLoop() {
  if (powerSaveWorkPending()) {
    // The last scan found no known network (parked away from home): skip the report
    // without powering the radio at all until the WiFi back-off says to look again.
    if (wifiBackingOff()) {
      Serial.printf("PS: no report this cycle (no known WiFi, next scan in %lu s)\n",
                    wifiBackoffRemainingS());
      powerSaveWorkDone();
      return;
    }
    if (netSuspended) {
      wifiResume();
      netSuspended = false;
    }
    wifiUpdate();   // reassociate after the sleep
    clockUpdate();  // starts NTP if it never ran

    static unsigned long lastTryMs = 0;
    unsigned long now = millis();
    bool published = false;
    // A connect blocks ~1.5 s (at most the MQTT_*_TIMEOUT_S in mqtt_report.h), so a
    // failed one is retried every 2 s. While the broker's name is being looked up the
    // call returns at once, so it is made on every pass: no radio time is wasted
    // waiting out the 2 s after the answer is in.
    if (WiFi.status() == WL_CONNECTED &&
        (mqttConnectPending() || (now - lastTryMs) >= 2000)) {
      lastTryMs = now;
      published = mqttPublishReading();
    }
    if (published) {
      psReportDoneMs = millis();
      powerSaveWorkDone();
    } else if (wifiBackingOff() || powerSaveWindowExpired()) {
      // wifiBackingOff(): this cycle's scan found nothing known, so stop now rather
      // than holding the cycle open for the rest of PS_WINDOW_MS.
      Serial.println(F("PS: no report this cycle (offline)"));
      powerSaveWorkDone();  // don't stay awake on a broken link
    }
    delay(5);
    return;
  }

  // Reported already -> shut the network down and sleep out the rest of the cycle.
  // A command on the control topic gets a moment to arrive first: subscribing
  // delivers a retained one, but it lands a few milliseconds after the publish, so
  // dropping the radio immediately would miss it every time.
  if (!netSuspended && !runModeIsSimple()) {
    mqttReportPoll();
    handleControlMessage();
    if (!powerSaveIsSaving()) return;  // a command took us back to normal mode
    if ((millis() - psReportDoneMs) < PS_CONTROL_GRACE_MS) {
      delay(5);
      return;
    }
    mqttReportSuspend();
    wifiSuspend();
    netSuspended = true;
  }
  // Cap the sleep at the LED's next transition so its 50 ms wink is not stretched.
  bool wokenByButton = powerSaveIdle(statusLedMsToNextChange());
  // Light sleep resets pin configuration on this chip, so every pin we hold has to
  // be re-asserted after each chunk -- the LED, and the camera output, which would
  // otherwise switch itself off as soon as the board started power saving.
  statusLedResume();
  camPowerResume();
  if (wokenByButton) {
    buttonSyncAfterWake();
    leavePowerSave();
    return;
  }
  delay(2);  // yield between sleep chunks so the idle/background tasks can run
}

void setup() {
  Serial.begin(115200);
  delay(100);
  Serial.println(F("\n--- Giant/Yamaha battery emulator on 0.42\" OLED ---"));

  // The bike starts counting the moment it powers up, so the emulator goes first.
  batterySimBegin();
  batterySelfTestBegin();  // no-op unless BATT_SELFTEST is set

  // SIMPLE (GPIO20 open, the default) or COMPLEX (GPIO20 to GND). Read before any
  // network module starts, because SIMPLE starts none of them.
  runModeBegin();
  const bool simple = runModeIsSimple();
  if (simple) {
    pages = PAGES_SIMPLE;
    pageCount = sizeof(PAGES_SIMPLE) / sizeof(PAGES_SIMPLE[0]);
  }

  displayBegin();
  statusLedBegin();
  camPowerBegin();  // parks the camera output off before anything can command it
  for (size_t i = 0; i < BTN_COUNT; i++) {
    pinMode(BTN_PINS[i], INPUT_PULLUP);  // idles high, so an unwired pin is inert
    btnLastRaw[i] = btnStable[i] = HIGH;
  }
  // The camera output above is still parked off in SIMPLE mode; it just never gets
  // a command, since those arrive over MQTT.
  if (!simple) {
    mqttReportBegin();
    exchangeBegin();  // starts its fetch task
    weatherBegin();   // starts its fetch task

    // Start WiFi (non-blocking, multi-AP) so pages keep switching while it connects.
    wifiBegin();
  }

  // Normal mode for PS_ACTIVE_MS from here, then power save until a button press.
  // Without a network there is nothing to report from save mode.
  powerSaveBegin(BTN_PINS, BTN_COUNT, !simple);

  unsigned long now = millis();
  lastAutoSwitchMs = now;
  lastRenderMs = now;
}

void loop() {
  unsigned long now = millis();

  // 1. Handle the BOOT button, distinguishing single vs. double click.
  //    In power save -> the press only wakes the board (normal mode for another
  //    PS_ACTIVE_MS); it is not also treated as a page click.
  //    Single click -> unchanged behavior (pause auto-switch, then advance pages).
  //    Double click -> flip the display 180 degrees ("upside down").
  //    A lone press is deferred by DOUBLE_CLICK_MS to watch for a second press;
  //    that window is short enough to be imperceptible on a single click.
  if (buttonPressed()) {
    if (powerSaveIsSaving()) {
      leavePowerSave();
    } else {
      powerSaveNoteActivity();  // user is here: keep normal mode alive
      if (!runModeIsSimple()) wifiRetryNow();  // ...and may want the clock / MQTT
      if (clickPending && (now - firstClickMs) <= DOUBLE_CLICK_MS) {
        clickPending = false;   // second press in time -> double click
        displayToggleFlip();
        lastButtonMs = now;
      } else {
        clickPending = true;    // first press -> wait for a possible second one
        firstClickMs = now;
      }
    }
  }

  // 2. Heartbeat LED: an even 1 Hz blink in normal mode, a 50 ms wink per second
  //    in power save. Updated before the power-save branch below so it keeps
  //    beating between sleep chunks, which is the only place it can be serviced
  //    while the board is asleep.
  statusLedSetSaving(powerSaveIsSaving());
  statusLedUpdate();
  batterySimUpdate();  // status log only -- the frames themselves run in a task
  batterySelfTestUpdate();  // reads the frames back (self-test builds only)

  // 3. Power-save state machine: normal mode times out into power save, and in
  //    power save the board only wakes once a minute to report (see powerSaveLoop).
  powerSaveUpdate();
  if (!runModeIsSimple()) {
    wifiSetActive(!powerSaveIsSaving());  // display on -> WiFi retries every 20 s, not minutes
  }
  if (powerSaveIsSaving()) {
    powerSaveLoop();
    return;
  }

  if (!runModeIsSimple()) {  // SIMPLE mode never starts the radio
    wifiUpdate();        // scan, connect to a known AP, or back off with the radio off
    clockUpdate();       // kicks off NTP once WiFi is up
    mqttReportUpdate();  // publishes temp/humidity JSON every 10 s
    handleControlMessage();  // acts on anything that arrived on the control topic
  }

  // Resolve a lone press as a single click once the double-click window passes.
  if (clickPending && (now - firstClickMs) > DOUBLE_CLICK_MS) {
    clickPending = false;
    if (autoMode) {
      autoMode = false;  // first click: stop auto-switching, hold current page
    } else {
      nextPage();        // subsequent clicks: advance one page
    }
    lastButtonMs = now;
  }

  // 4. Idle timeout: no press for a while -> resume auto-switching.
  if (!autoMode && (now - lastButtonMs) >= MANUAL_TIMEOUT_MS) {
    autoMode = true;
    lastAutoSwitchMs = now;  // show the current page a full interval first
  }

  // 5. Auto-switch pages on the timer.
  if (autoMode && (now - lastAutoSwitchMs) >= AUTO_SWITCH_MS) {
    nextPage();
    lastAutoSwitchMs = now;
  }

  // 6. Refresh the screen periodically (updates seconds / dot animation).
  if ((now - lastRenderMs) >= RENDER_INTERVAL_MS) {
    lastRenderMs = now;
    displayRenderPage(pages[currentPage]);
  }

  delay(5);  // small yield; keeps the button poll responsive without busy-spin
}
