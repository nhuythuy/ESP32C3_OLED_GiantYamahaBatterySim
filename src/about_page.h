#pragma once
#include <Arduino.h>
#include <WiFi.h>

#include "display.h"
#include "run_mode.h"
#include "wifi_manager.h"

// About page: shows which WiFi access point the ESP32 is connected to (SSID)
// and the IP address it was assigned. SSID/IP use drawFit() so long names still
// fit the 72px panel.
//
// While not connected it says what the WiFi manager is doing rather than just
// "No WiFi", so it is clear whether to wait or to go and fix the network:
//   Scanning...           -- looking for the known networks right now
//   Joining / <ssid>      -- one was found, associating
//   No WiFi / retry 12s   -- none found (or none would connect), radio off
//
// In SIMPLE mode (run_mode.h) there is no WiFi to describe, so it says which mode
// the board is in and which firmware it runs instead:
//   Simple mode / 12-22 14:05   -- the build's date and time (MM-DD hh:mm)

// The build stamp, "MM-DD hh:mm": 11 characters, which fits the 6x10 value line
// (12 at most). It comes from the compiler's __DATE__ / __TIME__, so it moves on
// every rebuild of main.cpp -- and since every header is part of that one
// translation unit, any source change rebuilds it.
static void aboutBuildStamp(char *out, size_t len) {
  static const char MONTHS[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
  const char *d = __DATE__;  // "Dec 22 2026" -- the day is space-padded: "Dec  2 2026"
  const char *t = __TIME__;  // "14:05:33"
  char mon[4] = {d[0], d[1], d[2], '\0'};
  const char *m = strstr(MONTHS, mon);
  int month = m ? (int)(m - MONTHS) / 3 + 1 : 0;
  int day = atoi(d + 4);  // atoi skips the padding space
  snprintf(out, len, "%02d-%02d %.5s", month, day, t);
}

inline void renderAboutPage() {
  drawTitle("About");
  u8g2.setFont(u8g2_font_6x10_tf);

  if (runModeIsSimple()) {  // the radio is never started in this mode
    char build[16];
    aboutBuildStamp(build, sizeof(build));
    drawCentered("Simple mode", 24);
    drawCentered(build, 38);
    return;
  }

  if (WiFi.status() != WL_CONNECTED) {
    char line[16];
    switch (wifiCurrentState()) {
      case WIFI_ST_SCANNING:
        drawCentered("Scanning...", 30);
        break;
      case WIFI_ST_CONNECTING:
        drawCentered("Joining", 24);
        drawMarquee(wifiCurrentSsid(), 38);
        break;
      case WIFI_ST_BACKOFF:
        drawCentered("No WiFi", 24);
        snprintf(line, sizeof(line), "retry %lus", wifiBackoffRemainingS());
        drawCentered(line, 38);
        break;
      default:
        drawCentered("No WiFi", 30);
        break;
    }
    return;
  }

  drawMarquee(WiFi.SSID().c_str(), 24);            // scroll long AP names
  drawFit(WiFi.localIP().toString().c_str(), 38);  // assigned IP address
}
