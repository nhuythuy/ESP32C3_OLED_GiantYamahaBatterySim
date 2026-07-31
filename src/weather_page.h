#pragma once
#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <time.h>
#include <math.h>

#include "display.h"
#include "power_save.h"  // powerSaveIsSaving(): pause fetching while asleep

// Weather page (Open-Meteo -- free, no API key). Three stacked lines:
//   1. Title  -- the *next* rain/snow within the 2-day window ("Rain HH:00",
//      or "...+1" if it's tomorrow); "Cloudy"/"Sunny" only when nothing is
//      forecast at all. Shrinks to fit so the "+1" form never clips.
//   2. Temperature -- current outside temp (the headline value), just below.
//   3. Sun times   -- next sunrise & next sunset on one compact line, earliest
//      first: "R HH:MM  S HH:MM". Which pair/order is decided live from the
//      clock (before dawn: Rise/Set today; daytime: Set today / Rise tomorrow;
//      after sunset: Rise/Set tomorrow).
// Like the FX page, the blocking HTTPS GET runs in a background task.

// Location -- Trondheim, Norway. All of Norway is Europe/Oslo, so this still
// matches the clock's timezone; the timezone= parameter below stays as-is. If
// you move to a different tz, keep timezone= in sync so the hourly forecast
// lines up with the local clock.
#define WEATHER_LAT "63.4305"
#define WEATHER_LON "10.3951"

static const char *WEATHER_URL =
    "https://api.open-meteo.com/v1/forecast?latitude=" WEATHER_LAT
    "&longitude=" WEATHER_LON
    "&current=temperature_2m"
    "&daily=sunrise,sunset&hourly=precipitation,snowfall,cloud_cover"
    "&timezone=Europe%2FOslo&forecast_days=2";  // 2 days: need tomorrow's sun times

static const unsigned long WEATHER_FETCH_MS = 15UL * 60UL * 1000UL;  // 15 min
static const unsigned long WEATHER_RETRY_MS = 5000;                  // after a failure

static const float WEATHER_RAIN_TH = 0.1f;  // mm/h below which it's "dry"
static const float WEATHER_SNOW_TH = 0.1f;  // cm/h below which it's "dry"
static const int WEATHER_CLOUDY_PCT = 50;   // >= this cloud cover -> "Cloudy"

enum WeatherKind { WX_NONE = 0, WX_RAIN, WX_SNOW, WX_SUNNY, WX_CLOUDY };

// Temperature line geometry -- see the layout budget in renderWeatherPage().
// The digits-only _tn variant is enough: it carries the minus sign a Norwegian
// winter needs (verified by rendering "-30" into the buffer), and the degree sign
// it lacks is drawn in 5x7 alongside.
#define WX_TEMP_FONT u8g2_font_logisoso16_tn
static const int WX_TEMP_BASELINE = 31;

// The sun line sits lower than the other pages' second value line, which is what
// buys the temperature its extra height *and* a readable gap above it. A 5x7
// glyph draws entirely above its baseline (rows y-6..y-1), so a baseline of 40 on
// a 0..39 panel puts the ink on rows 34..39 -- the bottom row is used, nothing is
// clipped. This only holds because the string is digits, 'R', 'S', ':' and '-',
// none of which descend; a descender here would be cut off.
static const int WX_SUN_BASELINE = 40;

// Shared with render. Written by the background task; scalars only (atomic on
// this 32-bit core), and weatherValid is set last so the reader never sees a
// half-updated set. Once valid, last-known values persist even if a refresh fails.
static volatile bool weatherValid = false;
static volatile int weatherSunriseTodayMin = 0;     // minutes since local midnight
static volatile int weatherSunsetTodayMin = 0;
static volatile int weatherSunriseTomorrowMin = 0;
static volatile int weatherSunsetTomorrowMin = 0;
static volatile int weatherKind = WX_NONE;
static volatile int weatherHour = 0;         // clock hour (0-23) of the next precip
static volatile bool weatherNextDay = false; // that precip falls on tomorrow
static volatile float weatherTempC = 0;      // current outside temperature (deg C)

// Minutes-since-midnight from an ISO datetime like "2026-07-24T04:39".
static int isoTimeToMinutes(const char *iso) {
  const char *t = strchr(iso, 'T');
  if (!t) return 0;
  return atoi(t + 1) * 60 + atoi(t + 4);
}

// One blocking HTTPS fetch + parse. Runs only inside the background task.
static bool weatherFetch() {
  if (WiFi.status() != WL_CONNECTED) return false;

  struct tm nowTm;
  if (!getLocalTime(&nowTm, 0)) return false;  // need the clock to know "next"

  Serial.print(F("WX: fetching (free heap "));
  Serial.print(ESP.getFreeHeap());
  Serial.println(F(")"));

  WiFiClientSecure client;
  client.setInsecure();  // skip cert validation (demo); pin the CA for production
  HTTPClient http;
  http.setConnectTimeout(8000);
  http.setTimeout(8000);
  http.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);
  if (!http.begin(client, WEATHER_URL)) return false;

  bool ok = false;
  int code = http.GET();
  if (code == HTTP_CODE_OK) {
    String body = http.getString();  // decode chunked before parsing

    JsonDocument filter;
    filter["current"]["temperature_2m"] = true;
    filter["daily"]["sunrise"] = true;
    filter["daily"]["sunset"] = true;
    filter["hourly"]["precipitation"] = true;
    filter["hourly"]["snowfall"] = true;
    filter["hourly"]["cloud_cover"] = true;

    JsonDocument doc;
    DeserializationError err =
        deserializeJson(doc, body, DeserializationOption::Filter(filter));
    if (err) {
      Serial.print(F("WX: JSON error: "));
      Serial.println(err.c_str());
    } else {
      const char *sr0 = doc["daily"]["sunrise"][0] | "";
      const char *ss0 = doc["daily"]["sunset"][0] | "";
      const char *sr1 = doc["daily"]["sunrise"][1] | "";  // tomorrow (forecast_days=2)
      const char *ss1 = doc["daily"]["sunset"][1] | "";
      JsonArray precip = doc["hourly"]["precipitation"];
      JsonArray snow = doc["hourly"]["snowfall"];
      JsonArray cloud = doc["hourly"]["cloud_cover"];

      if (sr0[0] && ss0[0] && !precip.isNull()) {
        weatherTempC = doc["current"]["temperature_2m"] | (float)NAN;

        weatherSunriseTodayMin = isoTimeToMinutes(sr0);
        weatherSunsetTodayMin = isoTimeToMinutes(ss0);
        // Tomorrow's pair; fall back to today's if the API omitted day 2.
        weatherSunriseTomorrowMin = sr1[0] ? isoTimeToMinutes(sr1) : weatherSunriseTodayMin;
        weatherSunsetTomorrowMin = ss1[0] ? isoTimeToMinutes(ss1) : weatherSunsetTodayMin;

        // Soonest precipitation from the current hour through the end of the
        // 2-day window (hourly index i == hours from midnight today, since the
        // API is queried in local time; i >= 24 means tomorrow).
        int kind = WX_NONE, idx = 0;
        for (int i = nowTm.tm_hour; i < (int)precip.size(); i++) {
          if ((snow[i] | 0.0f) >= WEATHER_SNOW_TH) { kind = WX_SNOW; idx = i; break; }
          if ((precip[i] | 0.0f) >= WEATHER_RAIN_TH) { kind = WX_RAIN; idx = i; break; }
        }
        if (kind == WX_NONE) {  // nothing forecast at all -> current sky
          kind = ((cloud[nowTm.tm_hour] | 0) >= WEATHER_CLOUDY_PCT) ? WX_CLOUDY : WX_SUNNY;
        }

        weatherKind = kind;
        weatherHour = idx % 24;       // wall-clock hour
        weatherNextDay = (idx >= 24); // tomorrow?
        weatherValid = true;  // publish last
        ok = true;
        Serial.print(F("WX: temp=")); Serial.print(weatherTempC);
        Serial.print(F(" rise=")); Serial.print(weatherSunriseTodayMin);
        Serial.print(F(" set=")); Serial.print(weatherSunsetTodayMin);
        Serial.print(F(" kind=")); Serial.print(kind);
        Serial.print(F(" nextHour=")); Serial.print(weatherHour);
        Serial.print(F(" nextDay=")); Serial.println(weatherNextDay);
      }
    }
  } else {
    Serial.print(F("WX: HTTP GET failed, code="));
    Serial.println(code);
  }
  http.end();
  return ok;
}

// Background task: fetch once WiFi + clock are ready, then every WEATHER_FETCH_MS.
static void weatherTask(void *arg) {
  unsigned long lastFetch = 0;
  bool ever = false;
  for (;;) {
    // Power-save mode: the page is not visible and the radio is mostly off, so
    // skip the fetch; it refreshes as soon as the board is woken up again.
    if (powerSaveIsSaving()) {
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    unsigned long nowMs = millis();
    if (!ever || (nowMs - lastFetch) >= WEATHER_FETCH_MS) {
      if (weatherFetch()) {
        lastFetch = nowMs;
        ever = true;
        Serial.println(F("WX: updated"));
      } else {
        vTaskDelay(pdMS_TO_TICKS(WEATHER_RETRY_MS));
        continue;
      }
    }
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
}

// Start the background fetch task. Call once from setup().
inline void weatherBegin() {
  xTaskCreate(weatherTask, "weather", 16384, nullptr, 1, nullptr);
}

// Page: next-precip title / temperature / sun times. Blinks until first fetch.
inline void renderWeatherPage() {
  if (!weatherValid) {
    if ((millis() / 500) % 2 == 0) drawTitle("Weather");
    return;
  }

  // 1. Title: the soonest rain/snow (24h clock; "+1" if it's tomorrow), or the
  //    current sky when nothing is forecast. drawTitleFit keeps the "+1" form
  //    from clipping; the common "Rain HH:00" stays full-size and bold.
  char line[20];
  switch (weatherKind) {
    case WX_RAIN:
    case WX_SNOW:
      snprintf(line, sizeof(line), "%s %02d:00%s",
               (weatherKind == WX_SNOW) ? "Snow" : "Rain",
               weatherHour, weatherNextDay ? "+1" : "");
      break;
    case WX_CLOUDY: snprintf(line, sizeof(line), "Cloudy"); break;
    case WX_SUNNY:  snprintf(line, sizeof(line), "Sunny"); break;
    default:        snprintf(line, sizeof(line), "--"); break;
  }
  drawTitleFit(line);

  // 2. Temperature -- the headline value, so it gets the biggest font the panel
  //    can spare. Vertical budget on this 40-row display, from font metrics read
  //    off the board rather than guessed (7x13B asc 9 / desc 2, 5x7 asc 6,
  //    logisoso16 asc 16, logisoso18 asc 18):
  //
  //      rows  2..12  title       (drawTitleFit baseline 11; the 'y' of
  //                                "Cloudy" / "Sunny" descends to row 12)
  //      rows 13..14  clear
  //      rows 15..30  temperature  <- logisoso16 on baseline 31
  //      rows 31..33  clear
  //      rows 34..39  sun times    (5x7 on baseline 40 -- see WX_SUN_BASELINE)
  //
  //    16 px, not 18, and the reason is worth recording. logisoso18 does fit --
  //    but only just: rows 13..33 are the whole budget, and its digits need 19 of
  //    them, because the '3' puts a stray pixel one row *below* the baseline
  //    (found by dumping the frame buffer, not by reading the font metrics, which
  //    only report the nominal ascent). That leaves a single blank row above and
  //    below, and on this panel one row does not read as a gap -- the temperature
  //    and the sun times visibly ran together. Dropping to 16 px is still 60 %
  //    taller than the 6x10 this line used to use, and buys a 2-row gap above and
  //    a 3-row gap below.
  //
  //    Only digits and a minus are drawn in the big font, so the font's nominal
  //    4 px descent never appears and the ink stops on the baseline.
  //
  //    The unit keeps its own small font rather than being part of the big string:
  //    "degC" is inferable from context, so spending the width on the digits makes
  //    the number readable from further away. It is set as a superscript -- its
  //    top aligned with the top of the digits, not their baseline -- which reads
  //    as a unit attached to the number instead of a third, smaller character on
  //    the line.
  char num[8];
  if (isnan(weatherTempC)) snprintf(num, sizeof(num), "--");
  else snprintf(num, sizeof(num), "%d", (int)lroundf(weatherTempC));
  static const char *WX_UNIT = "\xB0" "C";

  u8g2.setFont(WX_TEMP_FONT);
  int wNum = u8g2.getStrWidth(num);
  int numAscent = u8g2.getAscent();  // digits reach this far above the baseline
  u8g2.setFont(u8g2_font_5x7_tf);
  int wUnit = u8g2.getStrWidth(WX_UNIT);
  int unitAscent = u8g2.getAscent();

  // Top-align the unit with the digits: both fonts measure upwards from their own
  // baseline, so putting the small font's baseline this far down lines up the two
  // tops. Derived from the metrics rather than hard-coded, so changing
  // WX_TEMP_FONT keeps the alignment.
  int unitBaseline = WX_TEMP_BASELINE - numAscent + unitAscent;

  int x = (72 - (wNum + wUnit)) / 2;  // centre the number+unit pair as a whole
  if (x < 0) x = 0;
  u8g2.setFont(WX_TEMP_FONT);
  u8g2.drawStr(x, WX_TEMP_BASELINE, num);
  u8g2.setFont(u8g2_font_5x7_tf);
  u8g2.drawStr(x + wNum, unitBaseline, WX_UNIT);

  // 3. Next sunrise & next sunset on one compact line, earliest first. Decided
  //    live from the clock so it flips as we cross today's sunrise/sunset.
  int nowMin = 0;
  struct tm nowTm;
  if (getLocalTime(&nowTm, 0)) nowMin = nowTm.tm_hour * 60 + nowTm.tm_min;

  int riseMin, setMin;
  bool riseFirst;
  if (nowMin < weatherSunriseTodayMin) {          // pre-dawn: sunrise is next
    riseMin = weatherSunriseTodayMin;
    setMin = weatherSunsetTodayMin;
    riseFirst = true;
  } else if (nowMin < weatherSunsetTodayMin) {    // daytime: sunset is next
    setMin = weatherSunsetTodayMin;
    riseMin = weatherSunriseTomorrowMin;
    riseFirst = false;
  } else {                                        // after sunset: both are tomorrow
    riseMin = weatherSunriseTomorrowMin;
    setMin = weatherSunsetTomorrowMin;
    riseFirst = true;
  }

  char rise[10], set[10], sun[24];
  snprintf(rise, sizeof(rise), "R%02d:%02d", riseMin / 60, riseMin % 60);
  snprintf(set, sizeof(set), "S%02d:%02d", setMin / 60, setMin % 60);
  snprintf(sun, sizeof(sun), "%s-%s",
           riseFirst ? rise : set, riseFirst ? set : rise);
  u8g2.setFont(u8g2_font_5x7_tf);
  drawCentered(sun, WX_SUN_BASELINE);  // re-centers for the new (shorter) width
}
