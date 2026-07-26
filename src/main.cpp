#include <Arduino.h>
#include <WiFi.h>

#include "display.h"
#include "wifi_manager.h"
#include "clock_page.h"
#include "dht_sensor.h"
#include "analog_page.h"
#include "mqtt_page.h"
#include "mqtt_report.h"
#include "exchange_page.h"
#include "weather_page.h"
#include "about_page.h"

// BOOT button ("BO0"/IO9) on the ESP32-C3. Active low: pressed pulls the line
// to GND, so we enable the internal pull-up and treat LOW as "pressed".
#define BOOT_BTN_PIN 9

// Page-switching timing.
static const unsigned long AUTO_SWITCH_MS = 3000;     // auto-advance interval
static const unsigned long MANUAL_TIMEOUT_MS = 10000; // idle -> back to auto
static const unsigned long RENDER_INTERVAL_MS = 60;   // refresh (smooth marquee/anim)
static const unsigned long DEBOUNCE_MS = 40;          // button debounce window
static const unsigned long DOUBLE_CLICK_MS = 350;     // max gap for a double click

// The ordered list of pages. To add a sensor page: create a module exposing a
// render function (see dht_sensor.h) and append it here -- auto-switching, the
// BOOT button and the idle timeout then handle the new page automatically.
static const PageRenderFn PAGES[] = {
  renderClockPage,
  renderDhtPage,
  renderAnalogPage,
  renderMqttPage,
  renderExchangePage,
  renderWeatherPage,
  renderAboutPage,
};
static const size_t PAGE_COUNT = sizeof(PAGES) / sizeof(PAGES[0]);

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

static void nextPage() {
  currentPage = (currentPage + 1) % PAGE_COUNT;
}

// BOOT button: debounced falling-edge detector. Returns true exactly once per
// physical press.
static bool buttonPressed() {
  static int lastRaw = HIGH;
  static int stable = HIGH;
  static unsigned long lastChangeMs = 0;

  int raw = digitalRead(BOOT_BTN_PIN);
  unsigned long now = millis();

  if (raw != lastRaw) {
    lastRaw = raw;
    lastChangeMs = now;
  }
  // Accept the new level once it has been stable past the debounce window.
  if ((now - lastChangeMs) >= DEBOUNCE_MS && raw != stable) {
    stable = raw;
    if (stable == LOW) return true;  // just pressed
  }
  return false;
}

void setup() {
  Serial.begin(115200);
  delay(100);
  Serial.println(F("\n--- NTP Clock + DHT11 on 0.42\" OLED ---"));

  displayBegin();
  pinMode(BOOT_BTN_PIN, INPUT_PULLUP);
  dhtBegin();
  analogBegin();
  mqttReportBegin();
  exchangeBegin();
  weatherBegin();

  // Start WiFi (non-blocking, multi-AP) so pages keep switching while it connects.
  wifiBegin();

  unsigned long now = millis();
  lastAutoSwitchMs = now;
  lastRenderMs = now;
}

void loop() {
  unsigned long now = millis();

  wifiUpdate();        // cycles through WiFi APs until one connects
  clockUpdate();       // kicks off NTP once WiFi is up
  mqttReportUpdate();  // publishes temp/humidity JSON every 10 s

  // 1. Handle the BOOT button, distinguishing single vs. double click.
  //    Single click -> unchanged behavior (pause auto-switch, then advance pages).
  //    Double click -> flip the display 180 degrees ("upside down").
  //    A lone press is deferred by DOUBLE_CLICK_MS to watch for a second press;
  //    that window is short enough to be imperceptible on a single click.
  if (buttonPressed()) {
    if (clickPending && (now - firstClickMs) <= DOUBLE_CLICK_MS) {
      clickPending = false;   // second press in time -> double click
      displayToggleFlip();
      lastButtonMs = now;
    } else {
      clickPending = true;    // first press -> wait for a possible second one
      firstClickMs = now;
    }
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

  // 2. Idle timeout: no press for a while -> resume auto-switching.
  if (!autoMode && (now - lastButtonMs) >= MANUAL_TIMEOUT_MS) {
    autoMode = true;
    lastAutoSwitchMs = now;  // show the current page a full interval first
  }

  // 3. Auto-switch pages on the timer.
  if (autoMode && (now - lastAutoSwitchMs) >= AUTO_SWITCH_MS) {
    nextPage();
    lastAutoSwitchMs = now;
  }

  // 4. Refresh the screen periodically (updates seconds / dot animation).
  if ((now - lastRenderMs) >= RENDER_INTERVAL_MS) {
    lastRenderMs = now;
    displayRenderPage(PAGES[currentPage]);
  }

  delay(5);  // small yield; keeps the button poll responsive without busy-spin
}
