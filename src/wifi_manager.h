#pragma once
#include <Arduino.h>
#include <WiFi.h>

#include "secrets.h"  // WifiCred, WIFI_APS[], WIFI_AP_COUNT (git-ignored)

// Non-blocking multi-AP WiFi manager that keeps the radio off when no known
// network is around -- on the bike that is most of the time, and a radio hunting
// for an absent AP was the biggest drain on the pack.
//
//   SCANNING   -- an async scan (a few seconds of radio) looks for the SSIDs in
//                 WIFI_APS. Only networks it actually saw are tried, strongest
//                 first. None seen -> BACKOFF.
//   CONNECTING -- WiFi.begin() on one AP, WIFI_ATTEMPT_MS to associate, then the
//                 next candidate. All candidates failed -> BACKOFF.
//   CONNECTED  -- nothing to do. If the link drops, the same AP is retried
//                 directly; a scan follows only if that fails.
//   BACKOFF    -- radio OFF. While the display is on (somebody is looking) it
//                 looks again every WIFI_ACTIVE_RETRY_MS, so a hotspot switched on
//                 next to the board is picked up without a button press. In power
//                 save it waits 1, 2, 4, then every 5 min. A connection resets
//                 the wait, and so does a button press -- see wifiRetryNow().
//   SUSPENDED  -- radio off because power save asked for it (wifiSuspend()).
//
// Reconnects take the direct path first: wifiResume() retries the AP we were last
// connected to without scanning, so at home a power-save report costs no more
// radio time than before. Only when that fails does it scan.
//
// ⚠️ A HIDDEN network (SSID not broadcast) never shows up in a scan, so with this
// manager it is never tried. Make the AP visible, or give it a fast path of its
// own, before relying on one.
//
// It never blocks, so the display keeps switching pages and the buttons stay
// responsive while it works. The battery frames run in their own task and are not
// affected by any of this.
//
// The access-point list (WIFI_APS[] / WIFI_AP_COUNT) and its WifiCred type live
// in secrets.h so real credentials stay out of git. Add/remove rows there;
// leave a row's ssid empty ("") to skip it.

// How long to wait for one AP to connect before trying the next.
static const unsigned long WIFI_ATTEMPT_MS = 8000;
// Back-off between scans in power save while no known network is in range:
// doubles from MIN to MAX. A scan with nothing known in range is ~3 s of radio,
// so even at MAX the board finds a network within 5 min for ~1 % radio duty.
static const unsigned long WIFI_BACKOFF_MIN_MS = 60000UL;
static const unsigned long WIFI_BACKOFF_MAX_MS = 5UL * 60000UL;
// While the display is on, retry this often instead -- someone is at the board,
// and that window lasts only PS_ACTIVE_MS after the last button press.
static const unsigned long WIFI_ACTIVE_RETRY_MS = 20000;
// A button press ends a back-off early, but never sooner than this after it began,
// so paging through the display does not set off a scan per click.
static const unsigned long WIFI_RESCAN_GUARD_MS = 15000;
// An async scan normally finishes in 2-4 s; give up on one that hangs.
static const unsigned long WIFI_SCAN_TIMEOUT_MS = 10000;
static const size_t WIFI_MAX_CANDIDATES = 8;

// ⚠️ Transmit power, lowered from the 19.5 dBm default. This board hears APs fine
// but its own frames do not get through at full power -- a known fault of these
// small ESP32-C3 boards' antenna matching. Measured, same board, same hotspot:
//   19.5 dBm: never connects -- reason 2 AUTH_EXPIRE (the AP never answered the
//             first auth frame) or 39 TIMEOUT, even with the phone at -42 dBm;
//             an office AP at -63 dBm failed the same way.
//    8.5 dBm: connected in 1.6 s.
// Scans are receive-only, so they looked perfect throughout -- don't take a good
// RSSI in the scan as proof that the link works.
static const wifi_power_t WIFI_TX_POWER = WIFI_POWER_8_5dBm;

enum WifiState : uint8_t {
  WIFI_ST_SUSPENDED,
  WIFI_ST_SCANNING,
  WIFI_ST_CONNECTING,
  WIFI_ST_CONNECTED,
  WIFI_ST_BACKOFF,
};

static WifiState wifiState = WIFI_ST_SUSPENDED;
static unsigned long wifiStateMs = 0;      // when the current state / attempt began
static size_t wifiIdx = 0;                 // AP of the current (or last) attempt
static int wifiLastGood = -1;              // AP we were last connected to, -1 = none yet
static bool wifiDirect = false;            // current attempt is a direct reconnect, not from a scan
static bool wifiScanRetried = false;       // one immediate retry of a scan that would not start
static size_t wifiCand[WIFI_MAX_CANDIDATES];  // known APs the last scan saw, strongest first
static size_t wifiCandCount = 0;
static size_t wifiCandPos = 0;
static unsigned long wifiWaitMs = 0;                       // length of the current back-off
static unsigned long wifiNextWaitMs = WIFI_BACKOFF_MIN_MS; // length of the next one
static bool wifiActive = true;  // display on (normal mode) -> short retries, see wifiSetActive()

// Why the AP last dropped us (wifi_err_reason_t), for the "did not connect" log.
// wl_status_t alone says only "disconnected"; this says wrong password vs. no
// answer vs. AP refused. Set from the WiFi event task, read from loop().
static volatile uint8_t wifiLastReason = 0;

static void wifiOnDisconnect(WiFiEvent_t, WiFiEventInfo_t info) {
  wifiLastReason = info.wifi_sta_disconnected.reason;
}

static void wifiRadioOn() {
  if (WiFi.getMode() != WIFI_STA) WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(false);  // this manager owns (re)connection, not the stack
  WiFi.setTxPower(WIFI_TX_POWER);  // reset by every WIFI_OFF -> STA, so set it each time
}

static void wifiRadioOff() {
  WiFi.scanDelete();
  WiFi.disconnect(true);  // true: also switch the radio off
  WiFi.mode(WIFI_OFF);
}

// The back-off actually in force: capped at WIFI_ACTIVE_RETRY_MS while the display
// is on. Computed on the fly, so pressing a button mid-back-off shortens it at once.
static unsigned long wifiEffectiveWaitMs() {
  return (wifiActive && wifiWaitMs > WIFI_ACTIVE_RETRY_MS) ? WIFI_ACTIVE_RETRY_MS : wifiWaitMs;
}

static bool wifiBackoffDue() {
  return (millis() - wifiStateMs) >= wifiEffectiveWaitMs();
}

static void wifiStartAttempt(size_t idx) {
  wifiRadioOn();
  wifiIdx = idx;
  wifiState = WIFI_ST_CONNECTING;
  wifiStateMs = millis();
  wifiLastReason = 0;
  Serial.print(F("WiFi: connecting to \""));
  Serial.print(WIFI_APS[idx].ssid);
  Serial.println(F("\"..."));
  WiFi.begin(WIFI_APS[idx].ssid, WIFI_APS[idx].pass);
}

// Retry one AP without scanning first -- the fast path for a reconnect.
static void wifiStartDirect(size_t idx) {
  wifiDirect = true;
  wifiCandCount = 0;
  wifiCandPos = 0;
  wifiStartAttempt(idx);
}

static void wifiKickScan() {
  WiFi.disconnect();  // a pending association would stop the scan from starting
  WiFi.scanNetworks(/*async=*/true);
}

static void wifiStartScan() {
  wifiRadioOn();
  wifiState = WIFI_ST_SCANNING;
  wifiStateMs = millis();
  wifiScanRetried = false;
  Serial.println(F("WiFi: scanning for known networks..."));
  wifiKickScan();
}

// Radio off and wait before the next scan, doubling the wait each time.
static void wifiEnterBackoff(const char *why) {
  wifiRadioOff();
  wifiState = WIFI_ST_BACKOFF;
  wifiStateMs = millis();
  wifiWaitMs = wifiNextWaitMs;
  // Only power-save failures grow the schedule. The short retries while the
  // display is on must not push the first power-save scan out to the maximum.
  if (!wifiActive) {
    wifiNextWaitMs = (wifiNextWaitMs * 2 > WIFI_BACKOFF_MAX_MS) ? WIFI_BACKOFF_MAX_MS
                                                                : wifiNextWaitMs * 2;
  }
  Serial.printf("WiFi: %s -> radio off, next scan in %lu s\n", why,
                wifiEffectiveWaitMs() / 1000);
}

// Turn a finished scan into a candidate list: every configured AP that was seen,
// ordered by its best RSSI (the same SSID can appear more than once on a mesh).
static void wifiFinishScan(int16_t found) {
  int candRssi[WIFI_MAX_CANDIDATES];
  wifiCandCount = 0;
  for (size_t i = 0; i < WIFI_AP_COUNT; i++) {
    if (WIFI_APS[i].ssid[0] == '\0') continue;
    int best = -1000;
    for (int16_t k = 0; k < found; k++) {
      if (WiFi.SSID(k) == WIFI_APS[i].ssid && WiFi.RSSI(k) > best) best = WiFi.RSSI(k);
    }
    if (best == -1000 || wifiCandCount >= WIFI_MAX_CANDIDATES) continue;
    size_t pos = wifiCandCount++;  // insertion sort, strongest first
    while (pos > 0 && candRssi[pos - 1] < best) {
      wifiCand[pos] = wifiCand[pos - 1];
      candRssi[pos] = candRssi[pos - 1];
      pos--;
    }
    wifiCand[pos] = i;
    candRssi[pos] = best;
  }
  WiFi.scanDelete();

  Serial.printf("WiFi: scan saw %d network(s), %u known", found, (unsigned)wifiCandCount);
  for (size_t c = 0; c < wifiCandCount; c++) {
    Serial.printf("%s\"%s\" %d dBm", c ? ", " : ": ", WIFI_APS[wifiCand[c]].ssid, candRssi[c]);
  }
  Serial.println();

  if (wifiCandCount == 0) {
    wifiEnterBackoff("no known network in range");
    return;
  }
  wifiDirect = false;
  wifiCandPos = 0;
  wifiStartAttempt(wifiCand[0]);
}

// Start up. Call once from setup().
inline void wifiBegin() {
  WiFi.onEvent(wifiOnDisconnect, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
  wifiStartScan();
}

// Drive the connection. Call every loop from main. Non-blocking.
inline void wifiUpdate() {
  unsigned long now = millis();
  switch (wifiState) {
    case WIFI_ST_CONNECTED:
      if (WiFi.status() == WL_CONNECTED) return;
      Serial.println(F("WiFi: link lost"));
      wifiStartDirect(wifiIdx);
      return;

    case WIFI_ST_CONNECTING:
      if (WiFi.status() == WL_CONNECTED) {
        wifiState = WIFI_ST_CONNECTED;
        wifiLastGood = (int)wifiIdx;
        wifiNextWaitMs = WIFI_BACKOFF_MIN_MS;  // a later back-off starts short again
        Serial.print(F("WiFi: connected to \""));
        Serial.print(WIFI_APS[wifiIdx].ssid);
        Serial.print(F("\", IP "));
        Serial.println(WiFi.localIP());
        return;
      }
      if ((now - wifiStateMs) < WIFI_ATTEMPT_MS) return;
      // wl_status_t: 1 = SSID not found, 4 = connect failed, 6 = disconnected. The
      // reason is the AP's side of it, e.g. 15 = 4-way handshake timeout (usually
      // a wrong password).
      {
        uint8_t reason = wifiLastReason;
        Serial.printf("WiFi: \"%s\" did not connect (status %d, reason %u %s)\n",
                      WIFI_APS[wifiIdx].ssid, (int)WiFi.status(), (unsigned)reason,
                      reason ? WiFi.disconnectReasonName((wifi_err_reason_t)reason) : "-");
      }
      if (++wifiCandPos < wifiCandCount) {
        wifiStartAttempt(wifiCand[wifiCandPos]);
      } else if (wifiDirect) {
        wifiStartScan();  // the AP we knew did not answer; see what is around
      } else {
        wifiEnterBackoff("known network seen but no connection");
      }
      return;

    case WIFI_ST_SCANNING: {
      int16_t found = WiFi.scanComplete();
      if (found == WIFI_SCAN_RUNNING) {
        if ((now - wifiStateMs) >= WIFI_SCAN_TIMEOUT_MS) wifiEnterBackoff("scan timed out");
        return;
      }
      if (found < 0) {
        // The driver can refuse a scan for a moment right after a disconnect; one
        // retry covers that before it counts as a failure.
        if (!wifiScanRetried) {
          wifiScanRetried = true;
          wifiKickScan();
          return;
        }
        wifiEnterBackoff("scan failed");
        return;
      }
      wifiFinishScan(found);
      return;
    }

    case WIFI_ST_BACKOFF:
      if (wifiBackoffDue()) wifiStartScan();
      return;

    case WIFI_ST_SUSPENDED:
      return;  // power save has the radio off; wifiResume() restarts
  }
}

// True while the radio is off because no known network was in range and the next
// scan is not due yet. Power save skips its report cycle instead of waking the
// radio for nothing.
inline bool wifiBackingOff() {
  return wifiState == WIFI_ST_BACKOFF && !wifiBackoffDue();
}

// Seconds until the next scan, for the log and the About page (0 when not backing off).
inline unsigned long wifiBackoffRemainingS() {
  if (!wifiBackingOff()) return 0;
  return (wifiEffectiveWaitMs() - (millis() - wifiStateMs) + 999) / 1000;
}

// Tell the manager whether the display is on (normal mode). Call every loop.
inline void wifiSetActive(bool active) { wifiActive = active; }

// What the manager is doing, for the About page while not connected.
inline WifiState wifiCurrentState() { return wifiState; }
inline const char *wifiCurrentSsid() { return WIFI_APS[wifiIdx].ssid; }

// A button was pressed: whoever is at the bike may want the clock or MQTT, so end
// a back-off early (but no sooner than WIFI_RESCAN_GUARD_MS after it began) and
// restart the doubling from the shortest wait.
inline void wifiRetryNow() {
  wifiNextWaitMs = WIFI_BACKOFF_MIN_MS;
  if (wifiState == WIFI_ST_BACKOFF && wifiWaitMs > WIFI_RESCAN_GUARD_MS) {
    wifiWaitMs = WIFI_RESCAN_GUARD_MS;
  }
}

// Switch the radio off completely. Used by power-save mode between reports: the
// WiFi front-end is by far the biggest consumer, so it is stopped rather than
// left associated. A back-off in progress is kept, so the next wifiResume() still
// knows that nothing was in range.
inline void wifiSuspend() {
  wifiRadioOff();
  if (wifiState != WIFI_ST_BACKOFF) wifiState = WIFI_ST_SUSPENDED;
}

// Bring the radio back for a power-save report. Retries the AP we were last
// connected to directly (the common case reconnects on the first attempt) and
// scans only when there is none. During a back-off that is not due yet it does
// nothing at all -- the radio stays off.
inline void wifiResume() {
  if (wifiState == WIFI_ST_BACKOFF) {
    if (wifiBackoffDue()) wifiStartScan();
    return;
  }
  if (wifiLastGood >= 0) wifiStartDirect((size_t)wifiLastGood);
  else wifiStartScan();
}
