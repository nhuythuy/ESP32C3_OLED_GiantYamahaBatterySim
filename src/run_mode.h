#pragma once
#include <Arduino.h>

// Run mode: SIMPLE or COMPLEX, chosen by a switch / jumper on GPIO20 and read once
// at boot.
//
//   GPIO20 open (default) -> SIMPLE:  the radio is never started -- no WiFi, so no
//                            NTP clock, MQTT reports or commands, exchange rates or
//                            weather. Pages: battery + About. The emulator itself
//                            runs exactly the same in both modes.
//   GPIO20 to GND         -> COMPLEX: everything -- all pages, MQTT, the lot.
//
// WIRING: GPIO20 -> switch -> GND. Active low on the internal pull-up, the same as
// the buttons, so with nothing fitted the board comes up SIMPLE, and a jumper that
// works loose or a broken wire falls back to SIMPLE too -- the safe end.
//
// WHY GPIO20: it is UART0 RX, and this board does its serial over native USB
// (ARDUINO_USB_CDC_ON_BOOT); the emulator's UART is UART1 on GPIO10 / GPIO4. So
// UART0 is unused. GPIO20 is not a strapping pin, so holding it low at reset does
// not change how the chip boots (as it would on GPIO2 / 8 / 9), and it has no ADC
// or deep-sleep wake to waste (unlike GPIO0-GPIO5).
//
// READ AT BOOT ONLY: to change mode, flip the switch, then reset or power-cycle.
// Starting and stopping the whole network side at run time would buy little, and a
// value read once cannot be flipped mid-ride by interference on the ~45k internal
// pull-up (the phantom-press problem described at WAKE_BTN_PIN in main.cpp). Every
// sample has to read LOW to select COMPLEX, so a glitch can only ever fall back to
// SIMPLE.
#define RUN_MODE_PIN 20

static bool runModeSimple = true;

// Read the switch. Call once from setup(), before anything network-side starts.
inline void runModeBegin() {
  pinMode(RUN_MODE_PIN, INPUT_PULLUP);
  delay(2);  // let the pull-up charge the wire to the switch
  bool allLow = true;
  for (int i = 0; i < 5 && allLow; i++) {
    if (digitalRead(RUN_MODE_PIN) != LOW) allLow = false;
    delay(1);
  }
  runModeSimple = !allLow;
  Serial.println(runModeSimple
                     ? F("MODE: simple (GPIO20 open) -- no WiFi, battery + About pages")
                     : F("MODE: complex (GPIO20 to GND) -- WiFi, MQTT, all pages"));
}

inline bool runModeIsSimple() { return runModeSimple; }
