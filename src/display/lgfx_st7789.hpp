// ============================================================
// LovyanGFX: ST7789 (240×240 и др.) на SPI2 с DMA, параметры — из профиля дисплея (display_profile.h)
// ============================================================
#pragma once

#define LGFX_USE_V1
#include <LovyanGFX.hpp>

#include "board_pins.h"
#include "display_profile.h"

class LGFX_ST7789 : public lgfx::LGFX_Device {
 public:
  LGFX_ST7789(void) {
    {
      auto cfg = _bus.config();
      cfg.spi_host = SPI2_HOST;
      cfg.spi_mode = DISPLAY_PROFILE.spi_mode;
      cfg.freq_write = DISPLAY_PROFILE.spi_hz;
      cfg.freq_read = 8000000;
      cfg.spi_3wire = false;
      cfg.use_lock = true;
      cfg.dma_channel = SPI_DMA_CH_AUTO;
      cfg.pin_sclk = PIN_TFT_SCK;
      cfg.pin_mosi = PIN_TFT_MOSI;
      cfg.pin_miso = -1;  // MISO на модуле нет
      cfg.pin_dc = PIN_TFT_DC;
      _bus.config(cfg);
      _panel.setBus(&_bus);
    }
    {
      auto cfg = _panel.config();
      cfg.pin_cs = PIN_TFT_CS;
      cfg.pin_rst = PIN_TFT_RST;
      cfg.pin_busy = -1;
      cfg.panel_width = DISPLAY_PROFILE.width;
      cfg.panel_height = DISPLAY_PROFILE.height;
      cfg.memory_width = DISPLAY_PROFILE.memory_width;
      cfg.memory_height = DISPLAY_PROFILE.memory_height;
      cfg.offset_x = DISPLAY_PROFILE.offset_x;
      cfg.offset_y = DISPLAY_PROFILE.offset_y;
      cfg.offset_rotation = 0;
      cfg.readable = false;
      cfg.invert = DISPLAY_PROFILE.invert;
      cfg.rgb_order = DISPLAY_PROFILE.rgb_order;
      cfg.dlen_16bit = false;
      cfg.bus_shared = false;
      _panel.config(cfg);
    }
    setPanel(&_panel);
#if PIN_TFT_BL >= 0
    {
      auto cfg = _light.config();
      cfg.pin_bl = PIN_TFT_BL;
      cfg.invert = false;
      cfg.freq = 12000;
      cfg.pwm_channel = 0;
      _light.config(cfg);
      _panel.setLight(&_light);
    }
#endif
  }

  // Частота записи SPI, применяется со следующей транзакции
  void setSpiClock(uint32_t hz) { _bus.setClock(hz); }
  uint32_t spiClock(void) const { return _bus.getClock(); }

  // Режим SPI (0…3) на лету: шину освободить, сменить режим, снова init() панели — для подбора на живом модуле
  void setSpiMode(uint8_t mode) {
    _bus.release();
    auto cfg = _bus.config();
    cfg.spi_mode = mode;
    _bus.config(cfg);
  }

  // Отпустить SPI-шину: пины можно использовать как обычные GPIO; вернуть — init()
  void releaseBus(void) { _bus.release(); }

  // Порядок цветов RGB/BGR — для подбора профиля на живом модуле
  void setRgbOrder(bool rgb) {
    auto cfg = _panel.config();
    cfg.rgb_order = rgb;
    _panel.config(cfg);
    setRotation(getRotation());  // перезаписывает MADCTL
  }
  bool rgbOrder(void) { return _panel.config().rgb_order; }

  // Временная геометрия панели (для разметки всей GRAM); restoreGeometry() — вернуть профиль
  void setGeometry(uint16_t w, uint16_t h, uint16_t mw, uint16_t mh, int16_t ox, int16_t oy) {
    auto cfg = _panel.config();
    cfg.panel_width = w;
    cfg.panel_height = h;
    cfg.memory_width = mw;
    cfg.memory_height = mh;
    cfg.offset_x = ox;
    cfg.offset_y = oy;
    _panel.config(cfg);
    setRotation(getRotation());  // пересчитать размеры и окно
  }
  void restoreGeometry(void) {
    setGeometry(DISPLAY_PROFILE.width, DISPLAY_PROFILE.height, DISPLAY_PROFILE.memory_width,
                DISPLAY_PROFILE.memory_height, DISPLAY_PROFILE.offset_x, DISPLAY_PROFILE.offset_y);
  }

 private:
  lgfx::Panel_ST7789 _panel;
  lgfx::Bus_SPI _bus;
#if PIN_TFT_BL >= 0
  lgfx::Light_PWM _light;
#endif
};
