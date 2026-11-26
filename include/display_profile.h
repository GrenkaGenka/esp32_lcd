// ============================================================
// Профили дисплеев на контроллере ST7789 (env espdisp / disptest)
// Выбор профиля — флагом сборки: -DDISPLAY_PROFILE_<ИМЯ>
// ============================================================
#pragma once

#include <stdint.h>

struct DisplayProfile {
  const char *name;
  uint16_t width;          // видимая область в rotation 0
  uint16_t height;
  uint16_t memory_width;   // размер GRAM, используемый модулем (≤ 240)
  uint16_t memory_height;  // (≤ 320)
  int16_t offset_x;        // смещение видимой области в GRAM (rotation 0); для других поворотов LovyanGFX считает сама
  int16_t offset_y;
  bool invert;             // инверсия цветов (INVON)
  bool rgb_order;          // true = RGB, false = BGR (бит MADCTL)
  uint8_t rotation;        // поворот по умолчанию (0..3)
  uint32_t spi_hz;         // рабочая частота записи SPI
  uint8_t spi_mode;        // 0 — у модулей с выводом CS; 3 — у модулей без CS (CS на GND внутри)
};

// Предел контроллера ST7789: GRAM 240×320
static constexpr uint16_t ST7789_MAX_W = 240;
static constexpr uint16_t ST7789_MAX_H = 320;

#if defined(ST7789_HAS_CS)
static constexpr uint8_t ST7789_SPI_MODE = 0;
#else
static constexpr uint8_t ST7789_SPI_MODE = 3;
#endif

#if defined(DISPLAY_PROFILE_ST7789_240X240)
// IPS 1.3" / 1.54" / 1.69"-квадрат 240×240: GRAM 240×320, видимы строки 0..239 (при поворотах 2 и 3 LovyanGFX
// сдвигает окно на 80 сама). Цвета — с инверсией (INVON), порядок RGB (MADCTL 0). 40 МГц — осторожный старт;
// паспортный максимум записи ST7789 — 62.5 МГц, делитель C3 даёт 80 / N: 40 или 80 (80 — за паспортом, проверять `spi 80`)
static constexpr DisplayProfile DISPLAY_PROFILE = {
    "st7789_240x240", 240, 240, 240, 320, 0, 0, true, false, 3, 40000000, ST7789_SPI_MODE};
#else
#error "Не выбран профиль дисплея: добавьте -DDISPLAY_PROFILE_ST7789_240X240 в build_flags"
#endif

static_assert(DISPLAY_PROFILE.width + DISPLAY_PROFILE.offset_x <= DISPLAY_PROFILE.memory_width &&
                  DISPLAY_PROFILE.height + DISPLAY_PROFILE.offset_y <= DISPLAY_PROFILE.memory_height,
              "видимая область с offset не помещается в memory_width/height");
static_assert(DISPLAY_PROFILE.memory_width <= ST7789_MAX_W && DISPLAY_PROFILE.memory_height <= ST7789_MAX_H,
              "memory_width/height больше GRAM ST7789");
