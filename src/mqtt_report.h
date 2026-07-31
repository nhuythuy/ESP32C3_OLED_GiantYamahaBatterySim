#pragma once
#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>

#include "dht_sensor.h"
#include "mqtt_page.h"
#include "cam_power.h"   // camPowerIsOn() for the payload's "powercam"
#include "clock_page.h"  // clockIso8601Utc() for the payload's "ts"
#include "secrets.h"     // MQTT_HOST, MQTT_USER, MQTT_PASS (git-ignored)

// Reports the DHT11 temperature/humidity as JSON to a HiveMQ Cloud broker every
// MQTT_PUBLISH_MS. Kept separate from the sensor/display code.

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

static WiFiClientSecure mqttTlsClient;
static PubSubClient mqttClient(mqttTlsClient);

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
  mqttClient.setServer(MQTT_HOST, MQTT_PORT);
  mqttClient.setCallback(mqttOnMessage);
}

// Connect to the broker if we are online but not yet connected. The TLS
// handshake blocks for ~1-2 s; we only attempt it on the publish tick, so it
// never runs more than once per MQTT_PUBLISH_MS.
static bool mqttEnsureConnected() {
  if (mqttClient.connected()) return true;
  if (WiFi.status() != WL_CONNECTED) return false;

  Serial.print(F("MQTT connecting... "));
  if (mqttClient.connect(MQTT_CLIENT_ID, MQTT_USER, MQTT_PASS)) {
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

  DhtReading r = dhtRead();
  char temp[12], hum[12];
  if (r.valid) {
    snprintf(temp, sizeof(temp), "%.1f", r.temperatureC);
    snprintf(hum, sizeof(hum), "%.0f", r.humidity);
  } else {
    snprintf(temp, sizeof(temp), "null");
    snprintf(hum, sizeof(hum), "null");
  }

  // "powercam" reports back what the camera output is actually set to. It is here so
  // a command can be *confirmed* rather than assumed: the LED alert lasts 5 s and is
  // easy to miss, but the next report always carries the resulting state.
  char payload[160];
  snprintf(payload, sizeof(payload),
           "{\"ts\":%s,\"fs\":{\"temperature\":%s,\"humidity\":%s,\"powercam\":%d}}",
           ts, temp, hum, camPowerIsOn() ? 1 : 0);

  bool ok = mqttClient.publish(MQTT_TOPIC, payload, true);
  if (ok) mqttStatsRecordPublish();  // feeds the MQTT stats page
  Serial.print(F("MQTT publish "));
  Serial.print(ok ? F("OK: ") : F("FAILED: "));
  Serial.println(payload);
  return ok;
}

// Call every loop. Keeps the connection alive and publishes a JSON reading
// every MQTT_PUBLISH_MS, e.g. {"temperature":23.4,"humidity":45}. When the
// sensor is not connected the fields are published as null.
inline void mqttReportUpdate() {
  mqttReportPoll();  // service keepalive/ACKs and inbound commands
  mqttStatsSetConnected(mqttClient.connected());  // drives the MQTT page display

  static unsigned long lastPublishMs = 0;
  unsigned long now = millis();
  if ((now - lastPublishMs) < MQTT_PUBLISH_MS) return;
  lastPublishMs = now;

  mqttPublishReading();
}

// Drop the session and close the socket. Power-save mode calls this before the
// radio goes off, so the next mqttPublishReading() does a clean reconnect
// instead of writing into a socket that died with the WiFi link.
inline void mqttReportSuspend() {
  if (mqttClient.connected()) mqttClient.disconnect();
  mqttTlsClient.stop();
  mqttStatsSetConnected(false);
}
