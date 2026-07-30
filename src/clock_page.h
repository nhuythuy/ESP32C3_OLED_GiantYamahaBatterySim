#pragma once
#include <Arduino.h>
#include <WiFi.h>
#include <time.h>
#include <sys/time.h>  // gettimeofday(), for the millisecond field of an ISO stamp

#include "display.h"

// Clock page: shows an NTP-synced date + time. Owns its NTP/time-zone setup.

// NTP configuration.
// TZ string for Europe/Oslo: CET (UTC+1) with CEST (UTC+2) DST, switching on
// the last Sunday of March and October. This lets the C library handle DST for
// us so the displayed time is always correct local time.
static const char *TZ_INFO = "CET-1CEST,M3.5.0,M10.5.0/3";
static const char *NTP_1 = "pool.ntp.org";
static const char *NTP_2 = "time.nist.gov";

// Start NTP once, the first time WiFi comes up. Time then keeps running on the
// ESP32's internal RTC even if WiFi later drops. Call every loop from main.
inline void clockUpdate() {
  static bool ntpStarted = false;
  if (!ntpStarted && WiFi.status() == WL_CONNECTED) {
    configTzTime(TZ_INFO, NTP_1, NTP_2);
    ntpStarted = true;
    Serial.print(F("WiFi connected, IP: "));
    Serial.println(WiFi.localIP());
  }
}

// Current time as an ISO-8601 UTC stamp with milliseconds, e.g.
// "2026-07-28T08:46:32.508Z" -- the "ts" field of the MQTT payload.
//
// UTC, not local time: the trailing "Z" says so, and it keeps the stamp
// unambiguous across the CET/CEST switch. Returns false until NTP has actually set
// the clock, so the caller can publish null instead of a 1970 timestamp.
//
// `out` needs 32 bytes: the stamp is 24, but the compiler cannot bound strftime's
// output and warns about truncation with anything tighter.
inline bool clockIso8601Utc(char *out, size_t n) {
  struct timeval tv;
  gettimeofday(&tv, nullptr);

  struct tm t;
  gmtime_r(&tv.tv_sec, &t);
  if (t.tm_year <= (2016 - 1900)) return false;  // clock not set yet

  char secs[24];
  strftime(secs, sizeof(secs), "%Y-%m-%dT%H:%M:%S", &t);
  unsigned ms = (unsigned)((tv.tv_usec / 1000) % 1000);  // % 1000: always 3 digits
  snprintf(out, n, "%s.%03uZ", secs, ms);
  return true;
}

// Page: NTP clock (date / big HH:MM / seconds). Before time syncs it shows the
// WiFi "searching" animation (if not connected) or a "Syncing NTP" notice.
inline void renderClockPage() {
  struct tm timeinfo;
  bool haveTime = getLocalTime(&timeinfo, 0);  // 0 ms: check once, don't block

  if (!haveTime) {
    u8g2.setFont(u8g2_font_6x10_tf);
    if (WiFi.status() != WL_CONNECTED) {
      // WiFi searching: animate a growing row of dots.
      char waiting[5] = {0};
      int dots = (millis() / 500) % 4;
      for (int i = 0; i < dots; i++) waiting[i] = '.';
      drawCentered("WiFi", 18);
      drawCentered(waiting, 32);
    } else {
      drawCentered("Syncing", 18);
      drawCentered("NTP...", 32);
    }
    return;
  }

  char timeStr[6];   // "HH:MM"
  char secStr[3];    // "SS"
  char dateStr[11];  // "DD.MM.YYYY"
  strftime(timeStr, sizeof(timeStr), "%H:%M", &timeinfo);
  strftime(secStr, sizeof(secStr), "%S", &timeinfo);
  strftime(dateStr, sizeof(dateStr), "%d.%m.%Y", &timeinfo);

  // Date across the top (small font).
  u8g2.setFont(u8g2_font_5x7_tf);
  drawCentered(dateStr, 8);

  // Big HH:MM in the middle.
  u8g2.setFont(u8g2_font_logisoso16_tn);
  int hmWidth = u8g2.getStrWidth(timeStr);
  int hmX = (72 - hmWidth) / 2;
  if (hmX < 0) hmX = 0;
  u8g2.drawStr(hmX, 30, timeStr);

  // Seconds bottom-right (small font).
  u8g2.setFont(u8g2_font_5x7_tf);
  int secWidth = u8g2.getStrWidth(secStr);
  u8g2.drawStr(72 - secWidth, 39, secStr);
}
