#pragma once
#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <lwip/dns.h>
#include <lwip/tcpip.h>

#include "mqtt_page.h"
#include "cam_power.h"   // camPowerIsOn() for the payload's "powercam"
#include "clock_page.h"  // clockIso8601Utc() for the payload's "ts"
#include "secrets.h"     // MQTT_HOST, MQTT_USER, MQTT_PASS (git-ignored)

// Reports a JSON status to a HiveMQ Cloud broker every MQTT_PUBLISH_MS. Kept
// separate from the sensor/display code.

// Broker host + credentials (MQTT_HOST / MQTT_USER / MQTT_PASS) live in
// secrets.h so they stay out of git. HiveMQ Cloud Free is TLS-only on port 8883.
static const uint16_t MQTT_PORT = 8883;

static const char *MQTT_TOPIC = "Node1/Location1";
static const char *MQTT_CLIENT_ID = "esp32c3-node1";
static const unsigned long MQTT_PUBLISH_MS = 10000;  // publish every 10 s

// Inbound command topic, subscribed on every connect. Any payload brings the board
// out of power save into normal mode, exactly like a button press.
//
// ⚠️ A COMMAND CANNOT BE PUSHED TO A SLEEPING BOARD. Power save switches the radio
// off between reports, so there is no association for the broker to push down, and
// trying to keep one alive through light sleep does not work on this chip -- see the
// note in power_save.h, which records what was measured. What works is a
// **retained** message: the broker hands it over the moment we resubscribe, so a
// command published at any time is picked up at the next wake (within PS_CYCLE_MS,
// or sooner if a button press gets there first).
//
//     mosquitto_pub -t Node1/Control1 -m "..." --retain
//
// A non-retained message only lands if the board happens to be awake, since the
// default clean session means the broker queues nothing for an offline client.
// Clear it afterwards (publish an empty retained payload) or the same command is
// re-delivered on every reconnect, and the node never settles into power save.
static const char *MQTT_CONTROL_TOPIC = "Node1/Control1";

// ---------------- Connect timeouts ----------------
// The connect runs in loop(), so every second it waits is a second the display and
// the buttons are frozen. The library defaults wait for minutes on a WiFi that has
// no internet (30 s TCP, 120 s TLS, 15 s for the broker's answer). These are a few
// times what a good link needs: the whole handshake to HiveMQ measured ~1.4 s.
static const uint32_t MQTT_TCP_TIMEOUT_S = 4;       // one SYN retransmit (lwIP's is at 3 s)
static const unsigned long MQTT_TLS_TIMEOUT_S = 6;  // TLS handshake
static const uint16_t MQTT_CONNACK_TIMEOUT_S = 5;   // broker's answer to CONNECT
// The name lookup is the one stage with no setting: WiFi.hostByName() blocks up to
// 15 s, after first queueing up to 16 s behind any other task's lookup (the weather
// and FX fetches use it too). So it is never called for the broker: the name is
// looked up in the background (below) and the connect goes to that address. Without
// internet the lookup just fails, and loop() never blocks at all.
static const unsigned long MQTT_DNS_GIVEUP_MS = 16000;  // lwIP itself gives up after ~14 s

// Connects to an address but still names MQTT_HOST in the TLS handshake (SNI):
// HiveMQ Cloud routes on that name and refuses a connection without it. It is the
// call WiFiClientSecure itself makes after its own, blocking, lookup.
class MqttTlsClient : public WiFiClientSecure {
 public:
  using WiFiClientSecure::connect;
  int connect(IPAddress ip, uint16_t port) override {
    return WiFiClientSecure::connect(ip, port, MQTT_HOST, _CA_cert, _cert, _private_key);
  }
};

static MqttTlsClient mqttTlsClient;
static PubSubClient mqttClient(mqttTlsClient);

// ---------------- Background name lookup ----------------
enum MqttDnsState : uint8_t { MQTT_DNS_IDLE, MQTT_DNS_BUSY, MQTT_DNS_DONE, MQTT_DNS_FAILED };
static volatile uint8_t mqttDnsState = MQTT_DNS_IDLE;
static volatile uint32_t mqttDnsAddr = 0;  // IPv4, as lwIP stores it
static volatile uint32_t mqttDnsGen = 0;   // tags each lookup, so an abandoned one's answer is ignored
static unsigned long mqttDnsStartMs = 0;

// lwIP's answer, delivered in lwIP's own thread.
static void mqttDnsFound(const char *, const ip_addr_t *ip, void *arg) {
  if ((uint32_t)(uintptr_t)arg != mqttDnsGen) return;  // a lookup we gave up on
  if (ip != nullptr && IP_IS_V4(ip) && ip_2_ip4(ip)->addr != 0) {
    mqttDnsAddr = ip_2_ip4(ip)->addr;
    mqttDnsState = MQTT_DNS_DONE;  // after the address, so DONE always comes with one
  } else {
    mqttDnsState = MQTT_DNS_FAILED;
  }
}

// Runs in lwIP's thread: this build has no lwIP core locking, so its raw API may
// only be called from there.
static void mqttDnsStartInLwip(void *arg) {
  ip_addr_t addr;
  err_t err = dns_gethostbyname(MQTT_HOST, &addr, mqttDnsFound, arg);
  if (err == ERR_OK) mqttDnsFound(MQTT_HOST, &addr, arg);  // answered from lwIP's cache
  else if (err != ERR_INPROGRESS) mqttDnsFound(MQTT_HOST, nullptr, arg);
}

static void mqttDnsStart() {
  uint32_t gen = mqttDnsGen + 1;
  mqttDnsGen = gen;
  mqttDnsStartMs = millis();
  mqttDnsState = MQTT_DNS_BUSY;
  if (tcpip_callback(mqttDnsStartInLwip, (void *)(uintptr_t)gen) != ERR_OK) {
    mqttDnsState = MQTT_DNS_FAILED;
  }
}

// Forget a lookup in flight; its late answer is then ignored.
static void mqttDnsReset() {
  mqttDnsGen = mqttDnsGen + 1;
  mqttDnsState = MQTT_DNS_IDLE;
}

// True while a connect is under way but has not blocked yet: the broker's name is
// being looked up, or the answer is waiting to be used. The next
// mqttPublishReading() then either returns at once or makes progress, so callers
// should make it on their very next pass rather than after their retry interval.
inline bool mqttConnectPending() { return mqttDnsState != MQTT_DNS_IDLE; }

// Last command received on MQTT_CONTROL_TOPIC, waiting to be acted on.
static char mqttControlText[64];
static bool mqttControlPending = false;

// PubSubClient dispatches inbound messages here from mqttClient.loop(), so this
// runs on the main loop rather than in an interrupt.
static void mqttOnMessage(char *topic, byte *payload, unsigned int len) {
  size_t n = (len < sizeof(mqttControlText) - 1) ? len : sizeof(mqttControlText) - 1;
  memcpy(mqttControlText, payload, n);
  mqttControlText[n] = '\0';
  mqttControlPending = true;

  Serial.print(F("MQTT <- "));
  Serial.print(topic);
  Serial.print(F(" : "));
  Serial.println(mqttControlText);
}

// Read-and-clear the pending command. False when there is none.
inline bool mqttTakeControlMessage(char *out, size_t n) {
  if (!mqttControlPending) return false;
  mqttControlPending = false;
  snprintf(out, n, "%s", mqttControlText);
  return true;
}

// Service keepalive, ACKs and inbound messages. This is what dispatches
// mqttOnMessage(), so it has to run between power-save sleep chunks too.
inline void mqttReportPoll() { mqttClient.loop(); }

// Configure the MQTT client. Call once from setup().
inline void mqttReportBegin() {
  // setInsecure() skips TLS certificate validation -- simplest for a demo. For
  // production, load HiveMQ's CA chain with mqttTlsClient.setCACert(...) instead.
  mqttTlsClient.setInsecure();
  mqttTlsClient.setTimeout(MQTT_TCP_TIMEOUT_S);           // seconds; also bounds a write
  mqttTlsClient.setHandshakeTimeout(MQTT_TLS_TIMEOUT_S);  // seconds
  mqttClient.setSocketTimeout(MQTT_CONNACK_TIMEOUT_S);
  mqttClient.setCallback(mqttOnMessage);
  // No setServer(MQTT_HOST): every connect is made to a freshly looked-up address.
}

// Connect to the broker if we are online but not yet connected. Never blocks on the
// name: the first call starts the lookup and returns false, and a call once it has
// finished connects (mqttConnectPending() tells the caller to come back at once).
// Only that connect blocks -- ~1.5 s on a good link, at most the timeouts above.
static bool mqttEnsureConnected() {
  if (mqttClient.connected()) return true;
  if (WiFi.status() != WL_CONNECTED) {
    if (mqttDnsState != MQTT_DNS_IDLE) mqttDnsReset();  // a lookup only lives while WiFi is up
    return false;
  }

  switch (mqttDnsState) {
    case MQTT_DNS_IDLE:
      mqttDnsStart();
      return false;
    case MQTT_DNS_BUSY:
      if ((millis() - mqttDnsStartMs) < MQTT_DNS_GIVEUP_MS) return false;
      mqttDnsReset();
      Serial.println(F("MQTT: broker lookup timed out (no internet?)"));
      return false;
    case MQTT_DNS_FAILED:
      mqttDnsState = MQTT_DNS_IDLE;
      Serial.println(F("MQTT: broker lookup failed (no internet?)"));
      return false;
    default:  // MQTT_DNS_DONE
      break;
  }
  mqttDnsState = MQTT_DNS_IDLE;  // used up: the next connect looks the name up afresh
  IPAddress brokerIp((uint32_t)mqttDnsAddr);
  mqttClient.setServer(brokerIp, MQTT_PORT);

  Serial.print(F("MQTT connecting to "));
  Serial.print(brokerIp);
  Serial.print(F("... "));
  unsigned long startMs = millis();
  bool ok = mqttClient.connect(MQTT_CLIENT_ID, MQTT_USER, MQTT_PASS);
  Serial.printf("(%lu ms) ", millis() - startMs);
  if (ok) {
    Serial.println(F("connected"));
    // Re-subscribe on every connect: the session is not persistent, so a
    // subscription dies with the socket whenever power save drops the radio.
    if (!mqttClient.subscribe(MQTT_CONTROL_TOPIC)) {
      Serial.print(F("MQTT: subscribe FAILED on "));
      Serial.println(MQTT_CONTROL_TOPIC);
    }
    return true;
  }
  Serial.print(F("failed, state="));  // see PubSubClient state() codes
  Serial.println(mqttClient.state());
  return false;
}

// Publish one reading now, connecting to the broker first if needed. Returns
// true when the broker accepted the message. Called on the active-mode timer
// below and once per cycle by power-save mode.
inline bool mqttPublishReading() {
  if (!mqttEnsureConnected()) return false;  // offline; caller retries later

  // Payload shape: {"ts":"<ISO-8601 UTC>","fs":{<fields>}} -- "ts" is the NTP
  // timestamp, "fs" holds the data fields. Both "ts" and the individual fields
  // are published as JSON null when unavailable (clock not synced yet, sensor not
  // answering), so a consumer can tell "no value" from a real one.
  char iso[32], ts[36];  // 32 keeps the compiler's truncation check happy
  if (clockIso8601Utc(iso, sizeof(iso))) snprintf(ts, sizeof(ts), "\"%s\"", iso);
  else snprintf(ts, sizeof(ts), "null");

  // "temperature" / "humidity" are always null: this board has no DHT11 (GPIO4 is
  // the bike DATA sense now), but the fields stay so the envelope matches the other
  // nodes'. "powercam" reports back what the camera output is actually set to. It is
  // here so a command can be *confirmed* rather than assumed: the LED alert lasts 5 s
  // and is easy to miss, but the next report always carries the resulting state.
  char payload[160];
  snprintf(payload, sizeof(payload),
           "{\"ts\":%s,\"fs\":{\"temperature\":null,\"humidity\":null,\"powercam\":%d}}",
           ts, camPowerIsOn() ? 1 : 0);

  bool ok = mqttClient.publish(MQTT_TOPIC, payload, true);
  if (ok) mqttStatsRecordPublish();  // feeds the MQTT stats page
  Serial.print(F("MQTT publish "));
  Serial.print(ok ? F("OK: ") : F("FAILED: "));
  Serial.println(payload);
  return ok;
}

// Call every loop. Keeps the connection alive and publishes a JSON report every
// MQTT_PUBLISH_MS.
inline void mqttReportUpdate() {
  mqttReportPoll();  // service keepalive/ACKs and inbound commands
  mqttStatsSetConnected(mqttClient.connected());  // drives the MQTT page display

  static unsigned long lastPublishMs = 0;
  unsigned long now = millis();
  if ((now - lastPublishMs) < MQTT_PUBLISH_MS) return;
  bool ok = mqttPublishReading();
  // Still looking up the broker: that call returned at once, so come back on the
  // next pass instead of waiting a whole MQTT_PUBLISH_MS for the connect.
  if (!ok && mqttConnectPending()) return;
  lastPublishMs = now;
}

// Drop the session and close the socket. Power-save mode calls this before the
// radio goes off, so the next mqttPublishReading() does a clean reconnect
// instead of writing into a socket that died with the WiFi link.
inline void mqttReportSuspend() {
  if (mqttClient.connected()) mqttClient.disconnect();
  mqttTlsClient.stop();
  mqttDnsReset();  // an answer arriving after the radio is off would be stale by the next cycle
  mqttStatsSetConnected(false);
}
