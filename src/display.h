#pragma once
#include <Arduino.h>
#include <Wire.h>
#include <U8g2lib.h>
#include <Preferences.h>  // NVS-backed key/value store (ESP32 core) for the flip state

// Display module for the 0.42" 72x40 SSD1306 OLED on hardware I2C.
//
// NOTE: these page/sensor modules are header-only and assume a single
// translation unit (this project compiles just main.cpp). Globals like the
// display object are defined here so all display code lives in one file; if you
// ever split the build into several .cpp files, include this header from only
// one of them (or move the definitions into a .cpp).

// I2C pins for the 0.42" ESP32-C3 board.
#define SDA_PIN 5
#define SCL_PIN 6

// A page is a function that draws one screen's worth of content into the
// (already-cleared) buffer. See renderClockPage() / renderDhtPage().
typedef void (*PageRenderFn)();

// The panel. Hardware I2C constructor tailored to the 0.42" 72x40 module.
U8G2_SSD1306_72X40_ER_F_HW_I2C u8g2(U8G2_R0, /* reset=*/ U8X8_PIN_NONE,
                                    /* clock=*/ SCL_PIN, /* data=*/ SDA_PIN);

// Persistent 180-degree flip state. The orientation is stored in NVS flash
// (namespace "display", key "flip") so it survives a power cycle; NVS does its
// own wear-leveling and toggles are rare, so writing on each change is fine.
static Preferences displayPrefs;
static bool displayFlipped = false;

// Initialize the display. Call once from setup().
inline void displayBegin() {
  u8g2.setBusClock(400000);  // 400 kHz I2C -> fast refresh for smooth scrolling
  u8g2.begin();

  // Restore the last-saved orientation (defaults to un-flipped on a fresh chip).
  displayPrefs.begin("display", /* readOnly=*/ false);
  displayFlipped = displayPrefs.getBool("flip", false);
  u8g2.setFlipMode(displayFlipped ? 1 : 0);
}

// Draw a string horizontally centered on the 72px-wide panel at baseline y.
inline void drawCentered(const char *s, int y) {
  int w = u8g2.getStrWidth(s);
  int x = (72 - w) / 2;
  if (x < 0) x = 0;
  u8g2.drawStr(x, y, s);
}

// Draw a page title: bold and larger than the body text, centered in the top
// band at a fixed baseline. Centralized here so every page's title looks the
// same -- change the font/position once to restyle all page titles.
inline void drawTitle(const char *s) {
  u8g2.setFont(u8g2_font_7x13B_tf);
  int w = u8g2.getStrWidth(s);
  int x = (72 - w) / 2;
  if (x < 0) x = 0;
  u8g2.drawStr(x, 11, s);
}

// Like drawTitle() but shrinks the font (7x13B -> 6x10 -> 5x7) so a longer
// title still fits the 72px width instead of clipping. Short titles pick the
// bold 7x13B and look identical to drawTitle().
inline void drawTitleFit(const char *s) {
  const uint8_t *fonts[] = {u8g2_font_7x13B_tf, u8g2_font_6x10_tf, u8g2_font_5x7_tf};
  for (int i = 0; i < 3; i++) {
    u8g2.setFont(fonts[i]);
    if (u8g2.getStrWidth(s) <= 72 || i == 2) break;
  }
  int w = u8g2.getStrWidth(s);
  int x = (72 - w) / 2;
  if (x < 0) x = 0;
  u8g2.drawStr(x, 11, s);
}

// Draw text centered at baseline y, shrinking the font as needed to fit the
// 72px width (tries 6x10, then 5x7, then the tiny 4x6). Handy for values of
// unknown length such as an SSID or IP address.
inline void drawFit(const char *s, int y) {
  const uint8_t *fonts[] = {u8g2_font_6x10_tf, u8g2_font_5x7_tf, u8g2_font_4x6_tf};
  for (int i = 0; i < 3; i++) {
    u8g2.setFont(fonts[i]);
    if (u8g2.getStrWidth(s) <= 72 || i == 2) break;
  }
  drawCentered(s, y);
}

// Draw text at baseline y. If it fits within 72px, center it; otherwise scroll
// it right-to-left in a continuous loop (a marquee) so the whole string becomes
// visible over time. Uses the current font; the position is derived from
// millis() (with the multiply kept small to avoid overflow) so the scroll speed
// is the same regardless of frame rate.
inline void drawMarquee(const char *s, int y) {
  int w = u8g2.getStrWidth(s);
  if (w <= 72) { drawCentered(s, y); return; }

  const int gap = 14;                 // blank gap before the string repeats
  const unsigned long pxPerSec = 24;  // scroll speed
  int period = w + gap;
  unsigned long cycleMs = (unsigned long)period * 1000UL / pxPerSec;
  unsigned long t = millis() % cycleMs;
  int offset = (int)(t * pxPerSec / 1000UL);   // 0 .. period-1

  u8g2.drawStr(-offset, y, s);           // first copy scrolling off to the left
  u8g2.drawStr(period - offset, y, s);   // second copy entering from the right
}

// Toggle the panel 180 degrees ("upside down"). Uses the SSD1306's built-in
// segment-remap / COM-scan-direction flip (setFlipMode), so it costs nothing
// per frame -- every subsequent render simply comes out rotated. State is kept
// here so main.cpp never touches u8g2 directly, and is persisted to NVS so the
// orientation is restored after a power cycle (see displayBegin()).
inline void displayToggleFlip() {
  displayFlipped = !displayFlipped;
  u8g2.setFlipMode(displayFlipped ? 1 : 0);
  displayPrefs.putBool("flip", displayFlipped);  // remember for next power-up
}

// Put the panel to sleep: blanks it and switches the SSD1306 into its display-off
// state (charge pump and oscillator off, a few uA instead of several mA). Used by
// power-save mode; the panel keeps no useful state, so waking re-initializes it.
inline void displaySleep() {
  u8g2.setPowerSave(1);
}

// Wake the panel after power-save mode.
//
// The whole I2C bus is rebuilt, not just the panel: light sleep resets the
// ESP32-C3's GPIO/IO_MUX configuration (the core is built with
// CONFIG_ESP_SLEEP_GPIO_RESET_WORKAROUND), so on wake the SDA/SCL pins are no
// longer routed to the I2C peripheral. Re-sending only the panel init sequence
// would write into a dead bus and the screen would stay black. Wire.end() +
// u8g2.begin() re-attaches the pins and re-initializes the SSD1306; costs ~2 ms,
// once per wake.
inline void displayWake() {
  Wire.end();
  u8g2.setBusClock(400000);
  u8g2.begin();                              // re-inits I2C pins + the panel
  u8g2.setFlipMode(displayFlipped ? 1 : 0);  // begin() resets the orientation
  u8g2.setPowerSave(0);
  u8g2.clearDisplay();
}

// Render one page as a complete frame (clear -> draw -> flush to the panel).
inline void displayRenderPage(PageRenderFn render) {
  u8g2.clearBuffer();
  render();
  u8g2.sendBuffer();
}
