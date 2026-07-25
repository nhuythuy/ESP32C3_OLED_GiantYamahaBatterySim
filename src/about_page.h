#pragma once
#include <Arduino.h>
#include <WiFi.h>

#include "display.h"

// About page: shows which WiFi access point the ESP32 is connected to (SSID)
// and the IP address it was assigned. SSID/IP use drawFit() so long names still
// fit the 72px panel.
inline void renderAboutPage() {
  drawTitle("About");

  if (WiFi.status() != WL_CONNECTED) {
    u8g2.setFont(u8g2_font_6x10_tf);
    drawCentered("No WiFi", 30);
    return;
  }

  u8g2.setFont(u8g2_font_6x10_tf);
  drawMarquee(WiFi.SSID().c_str(), 24);            // scroll long AP names
  drawFit(WiFi.localIP().toString().c_str(), 38);  // assigned IP address
}
