#pragma once
#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>

#include "dht_sensor.h"
#include "mqtt_page.h"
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

static WiFiClientSecure mqttTlsClient;
static PubSubClient mqttClient(mqttTlsClient);

// Configure the MQTT client. Call once from setup().
inline void mqttReportBegin() {
  // setInsecure() skips TLS certificate validation -- simplest for a demo. For
  // production, load HiveMQ's CA chain with mqttTlsClient.setCACert(...) instead.
  mqttTlsClient.setInsecure();
  mqttClient.setServer(MQTT_HOST, MQTT_PORT);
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
  char payload[128];
  if (r.valid) {
    snprintf(payload, sizeof(payload),
             "{\"ts\":%s,\"fs\":{\"temperature\":%.1f,\"humidity\":%.0f}}",
             ts, r.temperatureC, r.humidity);
  } else {
    snprintf(payload, sizeof(payload),
             "{\"ts\":%s,\"fs\":{\"temperature\":null,\"humidity\":null}}", ts);
  }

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
  mqttClient.loop();  // service keepalive/ACKs -- must run frequently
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
