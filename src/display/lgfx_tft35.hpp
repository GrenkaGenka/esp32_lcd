// ============================================================
// LovyanGFX: 3.5" 320×480 на 8-битной шине 8080 (I2S0 + DMA) классического ESP32
// Контроллер шилда не читается (RD через однонаправленный 74x245) — выбирается явно.
// ============================================================
#pragma once

#define LGFX_USE_V1
#include <LovyanGFX.hpp>

#include "board_pins_esp32.h"

enum class Tft35Panel : uint8_t { ILI9486, ILI9488, ST7796, HX8357D, ILI9481, COUNT };

static const char *const TFT35_PANEL_NAMES[] = {"ili9486", "ili9488", "st7796", "hx8357d", "ili9481"};

// Частоты I2S в режиме LCD: 80 МГц / целый делитель от 3 — 26.67, 20, 16, 13.33, 11.43, 10 … МГц.
// 10 МГц: на 20 МГц через буферы шилда и провода экран сбивался (байт данных -> команда; замер на прежней
// распиновке), а вывод кадра всё равно упирается в CPU — 25 fps уже с 10 МГц
static constexpr uint32_t TFT35_BUS_HZ = 10000000;

// Реальная частота шины для запрошенной: делитель — как в lgfx::Bus_Parallel8::config (наибольшая частота <= hz)
static inline uint32_t tft35RealBusHz(uint32_t hz) {
  uint32_t div = 1 + 80000000u / (1 + hz);
  if (div < 3) div = 3;
  if (div > 255) div = 255;
  return 80000000u / div;
}

class LGFX_TFT35 : public lgfx::LGFX_Device {
 public:
  // Инверсия — после init() через invertDisplay(): она считается относительно cfg.invert
  explicit LGFX_TFT35(Tft35Panel kind, bool rgb_order = false) : _kind(kind) {
    {
      auto cfg = _bus.config();
      cfg.i2s_port = I2S_NUM_0;
      cfg.freq_write = TFT35_BUS_HZ;
      cfg.pin_wr = PIN_LCD_WR;
      cfg.pin_rd = PIN_LCD_RD;
      cfg.pin_rs = PIN_LCD_RS;
      cfg.pin_d0 = PIN_LCD_D0;
      cfg.pin_d1 = PIN_LCD_D1;
      cfg.pin_d2 = PIN_LCD_D2;
      cfg.pin_d3 = PIN_LCD_D3;
      cfg.pin_d4 = PIN_LCD_D4;
      cfg.pin_d5 = PIN_LCD_D5;
      cfg.pin_d6 = PIN_LCD_D6;
      cfg.pin_d7 = PIN_LCD_D7;
      _bus.config(cfg);
    }
    lgfx::Panel_LCD *p = panel();
    p->setBus(&_bus);
    auto cfg = p->config();
    cfg.pin_cs = PIN_LCD_CS;
    cfg.pin_rst = PIN_LCD_RST;
    cfg.pin_busy = -1;
    cfg.panel_width = 320;
    cfg.panel_height = 480;
    cfg.memory_width = 320;
    cfg.memory_height = 480;
    cfg.offset_x = 0;
    cfg.offset_y = 0;
    cfg.offset_rotation = 0;
    cfg.readable = false;
    cfg.invert = false;
    cfg.rgb_order = rgb_order;
    cfg.dlen_16bit = false;
    cfg.bus_shared = false;
    p->config(cfg);
    setPanel(p);
  }

  Tft35Panel kind(void) const { return _kind; }
  const char *kindName(void) const { return TFT35_PANEL_NAMES[(int)_kind]; }

  void setBusClock(uint32_t hz) { _bus.setClock(hz); }
  uint32_t busClock(void) const { return _bus.getClock(); }

  // Порядок цветов RGB/BGR — для подбора на живом модуле
  void setRgbOrder(bool rgb) {
    auto cfg = panel()->config();
    cfg.rgb_order = rgb;
    panel()->config(cfg);
    setRotation(getRotation());  // перезаписывает MADCTL
  }
  bool rgbOrder(void) { return panel()->config().rgb_order; }

 private:
  lgfx::Panel_LCD *panel(void) {
    switch (_kind) {
      case Tft35Panel::ILI9488: return &_ili9488;
      case Tft35Panel::ST7796: return &_st7796;
      case Tft35Panel::HX8357D: return &_hx8357d;
      case Tft35Panel::ILI9481: return &_ili9481;
      default: return &_ili9486;
    }
  }

  Tft35Panel _kind;
  lgfx::Bus_Parallel8 _bus;
  lgfx::Panel_ILI9486 _ili9486;
  lgfx::Panel_ILI9488 _ili9488;
  lgfx::Panel_ST7796 _st7796;
  lgfx::Panel_HX8357D _hx8357d;
  lgfx::Panel_ILI9481 _ili9481;
};
