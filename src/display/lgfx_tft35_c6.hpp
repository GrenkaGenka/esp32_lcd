// ============================================================
// LovyanGFX: 3.5" 320×480 ILI9486 (8 бит 8080) на ESP32-C6 через PARLIO TX (bus_parlio_c6.hpp)
// Контроллер шилда не читается (RD через однонаправленный 74x245). На WROOM выбран ILI9486, inv 0, rgb 0
// (docs/tft35_esp32.md); CS ведёт шина (valid PARLIO), а не панель.
// ============================================================
#pragma once

#include "board_pins_c6_tft35.h"
#include "bus_parlio_c6.hpp"

// 240 МГц / целый делитель: 30, 24, 20 МГц. 20 МГц на этой панели проверены на WROOM (T2), 26.67 там сбоили
static constexpr uint32_t TFT35_BUS_HZ = 20000000;

class LGFX_TFT35_C6 : public lgfx::LGFX_Device {
 public:
  // Инверсия — после init() через invertDisplay(): она считается относительно cfg.invert
  explicit LGFX_TFT35_C6(bool rgb_order = false) {
    {
      auto cfg = _bus.config();
      cfg.freq_write = TFT35_BUS_HZ;
      cfg.pin_wr = PIN_LCD_WR;
      cfg.pin_rs = PIN_LCD_RS;
      cfg.pin_cs = PIN_LCD_CS;
      const int8_t d[8] = {PIN_LCD_D0, PIN_LCD_D1, PIN_LCD_D2, PIN_LCD_D3,
                           PIN_LCD_D4, PIN_LCD_D5, PIN_LCD_D6, PIN_LCD_D7};
      memcpy(cfg.pin_data, d, sizeof(d));
      _bus.config(cfg);
    }
    _panel.setBus(&_bus);
    auto cfg = _panel.config();
    cfg.pin_cs = -1;  // CS — valid PARLIO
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
    _panel.config(cfg);
    setPanel(&_panel);
  }

  void setBusClock(uint32_t hz) { _bus.setClock(hz); }
  uint32_t busClock(void) const { return _bus.getClock(); }
  Bus_ParlioC6 &bus(void) { return _bus; }

  // Порядок цветов RGB/BGR — для подбора на живом модуле
  void setRgbOrder(bool rgb) {
    auto cfg = _panel.config();
    cfg.rgb_order = rgb;
    _panel.config(cfg);
    setRotation(getRotation());  // перезаписывает MADCTL
  }
  bool rgbOrder(void) { return _panel.config().rgb_order; }

 private:
  Bus_ParlioC6 _bus;
  lgfx::Panel_ILI9486 _panel;
};
