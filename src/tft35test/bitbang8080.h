// ============================================================
// Проверка проводки без LovyanGFX: шина 8080 ногодрыгом через регистры GPIO
// Минимальная инициализация, общая для ILI9486/9488/9481, ST7796, HX8357:
// SWRESET, SLPOUT, COLMOD=16 бит, MADCTL, DISPON — затем заливки цветом.
// ============================================================
#pragma once

#include <Arduino.h>
#include <esp_rom_gpio.h>
#include <soc/gpio_reg.h>
#include <soc/gpio_sig_map.h>

#include "board_pins_esp32.h"

namespace bb8080 {

static const int8_t DATA_PINS[8] = {PIN_LCD_D0, PIN_LCD_D1, PIN_LCD_D2, PIN_LCD_D3,
                                    PIN_LCD_D4, PIN_LCD_D5, PIN_LCD_D6, PIN_LCD_D7};
// Все линии шины — для проверки проводки по одной
struct Line { const char *name; int8_t pin; };
static const Line LINES[] = {
    {"LCD_D0", PIN_LCD_D0}, {"LCD_D1", PIN_LCD_D1}, {"LCD_D2", PIN_LCD_D2}, {"LCD_D3", PIN_LCD_D3},
    {"LCD_D4", PIN_LCD_D4}, {"LCD_D5", PIN_LCD_D5}, {"LCD_D6", PIN_LCD_D6}, {"LCD_D7", PIN_LCD_D7},
    {"LCD_WR", PIN_LCD_WR}, {"LCD_RS", PIN_LCD_RS}, {"LCD_CS", PIN_LCD_CS}, {"LCD_RST", PIN_LCD_RST},
};
static constexpr int NUM_LINES = sizeof(LINES) / sizeof(LINES[0]);

// Маски бит для каждого значения байта: GPIO0–31 и GPIO32–39 — разные регистры
static uint32_t s_lo[256], s_hi[256];
static uint32_t s_loAll, s_hiAll;
// Медленный режим: пауза, мкс, на каждом шаге записи (исключить тайминги шины/проводов)
static uint32_t s_slowUs = 0;

static inline void pinHi(int p) {
  if (p < 32) REG_WRITE(GPIO_OUT_W1TS_REG, 1u << p);
  else REG_WRITE(GPIO_OUT1_W1TS_REG, 1u << (p - 32));
}
static inline void pinLo(int p) {
  if (p < 32) REG_WRITE(GPIO_OUT_W1TC_REG, 1u << p);
  else REG_WRITE(GPIO_OUT1_W1TC_REG, 1u << (p - 32));
}

// Пины — обычные GPIO-выходы; отцепляет их от I2S, если LovyanGFX уже инициализирован
static void begin() {
  for (const Line &l : LINES) {
    pinMode(l.pin, OUTPUT);
    esp_rom_gpio_connect_out_signal(l.pin, SIG_GPIO_OUT_IDX, false, false);
  }
  const int ctrl[] = {PIN_LCD_WR, PIN_LCD_RS, PIN_LCD_CS, PIN_LCD_RST};
  for (int p : ctrl) digitalWrite(p, HIGH);
  for (int p : DATA_PINS) digitalWrite(p, LOW);
  s_loAll = s_hiAll = 0;
  for (int v = 0; v < 256; v++) {
    s_lo[v] = s_hi[v] = 0;
    for (int b = 0; b < 8; b++) {
      int p = DATA_PINS[b];
      uint32_t m = 1u << (p & 31);
      if (p < 32) s_loAll |= m;
      else s_hiAll |= m;
      if (!(v >> b & 1)) continue;
      if (p < 32) s_lo[v] |= m;
      else s_hi[v] |= m;
    }
  }
}

static inline void write8(uint8_t v) {
  REG_WRITE(GPIO_OUT_W1TC_REG, s_loAll & ~s_lo[v]);
  REG_WRITE(GPIO_OUT_W1TS_REG, s_lo[v]);
  REG_WRITE(GPIO_OUT1_W1TC_REG, s_hiAll & ~s_hi[v]);
  REG_WRITE(GPIO_OUT1_W1TS_REG, s_hi[v]);
  if (s_slowUs) delayMicroseconds(s_slowUs);
  // запись по фронту WR; повтор — запас по длительности импульса (tWRL ≥ 15 нс)
  pinLo(PIN_LCD_WR);
  pinLo(PIN_LCD_WR);
  if (s_slowUs) delayMicroseconds(s_slowUs);
  pinHi(PIN_LCD_WR);
  pinHi(PIN_LCD_WR);
  if (s_slowUs) delayMicroseconds(s_slowUs);
}

static void cmd(uint8_t c) {
  pinLo(PIN_LCD_RS);
  if (s_slowUs) delayMicroseconds(s_slowUs);
  write8(c);
  pinHi(PIN_LCD_RS);
}
static void data(uint8_t d) { write8(d); }

static void window(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1) {
  cmd(0x2A); data(x0 >> 8); data(x0 & 0xFF); data(x1 >> 8); data(x1 & 0xFF);
  cmd(0x2B); data(y0 >> 8); data(y0 & 0xFF); data(y1 >> 8); data(y1 & 0xFF);
  cmd(0x2C);
}

static void fill(uint16_t color, uint32_t pixels) {
  for (uint32_t i = 0; i < pixels; i++) { write8(color >> 8); write8(color & 0xFF); }
}

// Портрет 320×480: красный -> зелёный -> синий -> чёрный с белой полосой сверху.
// slowUs > 0 — пауза на каждом шаге записи. Возвращает время одной заливки всего экрана, мс
static uint32_t run(uint32_t slowUs = 0) {
  s_slowUs = slowUs;
  begin();
  digitalWrite(PIN_LCD_RST, LOW);
  delay(20);
  digitalWrite(PIN_LCD_RST, HIGH);
  delay(150);
  pinLo(PIN_LCD_CS);
  cmd(0x01); delay(150);       // SWRESET
  cmd(0x11); delay(150);       // SLPOUT
  cmd(0x3A); data(0x55);       // COLMOD: 16 бит
  cmd(0x36); data(0x48);       // MADCTL: MX, BGR
  cmd(0x29); delay(50);        // DISPON
  window(0, 0, 319, 479);
  uint32_t t0 = millis();
  fill(0xF800, 320u * 480);
  uint32_t ms = millis() - t0;
  delay(700);
  window(0, 0, 319, 479); fill(0x07E0, 320u * 480); delay(700);
  window(0, 0, 319, 479); fill(0x001F, 320u * 480); delay(700);
  window(0, 0, 319, 479); fill(0x0000, 320u * 480);
  window(0, 0, 319, 39); fill(0xFFFF, 320u * 40);
  pinHi(PIN_LCD_CS);
  return ms;
}

}  // namespace bb8080
