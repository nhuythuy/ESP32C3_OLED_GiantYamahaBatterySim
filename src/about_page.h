#pragma once
#include <Arduino.h>
#include <WiFi.h>

#include "display.h"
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
inline void renderAboutPage() {
  drawTitle("About");
  u8g2.setFont(u8g2_font_6x10_tf);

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
