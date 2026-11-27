#pragma once
#include <Arduino.h>

// Camera power switch: one output pin, driven by an MQTT command.
//
// Commanded with {"PowerCam": 1} / {"PowerCam": 0} on MQTT_CONTROL_TOPIC (see
// mqtt_report.h); the state is published back in every report as "powercam", so a
// consumer can confirm the command actually took effect rather than assuming it.
//
// THE PIN: GPIO7. The ESP32-C3 has very little left on this board -- GPIO0/1 are the
// analog inputs (0 is also the battery emulator's pack-voltage sense), 3 is reserved
// for the second button, 4 is the bike DATA sense, 5/6 are the OLED's I2C, 8 is the
// onboard LED, 9 is BOOT and 10 is the battery emulator's TX, while 2/8/9 are
// strapping pins and 18/19 are the native USB. GPIO7 and GPIO10 were the two pins
// the variant header only claims as the default SPI MOSI/SCK -- and no SPI
// peripheral exists in this project. Neither is an RTC pin, so this does not spend
// one of GPIO0-GPIO5, the only pins that can ever wake the chip from deep sleep.
// With GPIO10 gone, there are no free pins left.
//
// ⚠️ WIRING: the pin floats for the ~200 ms between reset and camPowerBegin(). If
// this switches anything that matters, fit an external pull resistor that holds the
// relay *off* during that window -- a pull-down for the active-high default below,
// a pull-up if you invert it. Do not rely on the pin's boot state.
//
// ⚠️ POLARITY: the default is active HIGH, so 1 means "drive the pin high". Most
// cheap opto/relay boards are the other way round (and the sibling ESP8266
// living-room node drives its camera power active LOW); if yours is one of those,
// change CAM_POWER_ON_LEVEL to LOW and nothing else -- the MQTT payload keeps
// meaning "1 = camera on" either way.

#define CAM_POWER_PIN 7
#define CAM_POWER_ON_LEVEL HIGH

// The JSON key this module answers to.
static const char *CAM_POWER_KEY = "\"PowerCam\"";

static bool camPowerOn = false;

static void camPowerApply() {
  digitalWrite(CAM_POWER_PIN, camPowerOn ? CAM_POWER_ON_LEVEL : !CAM_POWER_ON_LEVEL);
}

// Configure the pin and park the camera off. Call once from setup().
//
// Off at boot is deliberate: after a power cut or a crash the safe state is "not
// switched on", and the commanded state is not persisted. If it should survive a
// reboot, store it in NVS the way display.h stores the screen orientation.
inline void camPowerBegin() {
  pinMode(CAM_POWER_PIN, OUTPUT);
  camPowerOn = false;
  camPowerApply();
}

inline bool camPowerIsOn() { return camPowerOn; }

// Switch the camera, logging only real changes so a repeated command is quiet.
inline void camPowerSet(bool on) {
  if (on == camPowerOn) return;
  camPowerOn = on;
  camPowerApply();
  Serial.print(F("CAM: power "));
  Serial.println(on ? F("ON") : F("OFF"));
}

// Re-assert the pin after a light-sleep chunk. Light sleep resets pin configuration
// on the ESP32-C3, which is the same reason statusLedResume() exists and
// displayWake() rebuilds the I2C bus -- without this the camera would quietly drop
// out the moment the board started power saving.
inline void camPowerResume() {
  pinMode(CAM_POWER_PIN, OUTPUT);
  camPowerApply();
}

// Look for this module's key in a control payload and apply it. Returns true if the
// key was found and understood, so the caller can tell "handled" from "not mine".
//
// This is a deliberately tiny field-matcher, not a JSON parser: it finds the key,
// steps over the colon and any spaces or quotes, and reads the first token. That
// accepts {"PowerCam":1}, {"PowerCam" : 0}, {"PowerCam":true} and {"PowerCam":"1"}
// alike, which covers what anyone will type at a broker by hand. Pull in ArduinoJson
// if commands ever grow past this.
inline bool camPowerHandleCommand(const char *json) {
  const char *p = strstr(json, CAM_POWER_KEY);
  if (!p) return false;
  p = strchr(p + strlen(CAM_POWER_KEY), ':');
  if (!p) return false;
  p++;
  while (*p == ' ' || *p == '\t' || *p == '"' || *p == '\'') p++;

  if (*p == '1' || strncasecmp(p, "true", 4) == 0) {
    camPowerSet(true);
    return true;
  }
  if (*p == '0' || strncasecmp(p, "false", 5) == 0) {
    camPowerSet(false);
    return true;
  }
  Serial.print(F("CAM: PowerCam value not understood: "));
  Serial.println(p);
  return false;
}
