// ============================================================
// Профили дисплеев на контроллере ST7735 (сборки ESP32-C6, env espdisp/disptest/jpegbench)
// Выбор профиля — флагом сборки: -DDISPLAY_PROFILE_<ИМЯ>
// ============================================================
#pragma once

#include <stdint.h>

struct DisplayProfile {
  const char *name;
  uint16_t width;          // видимая область в rotation 0
  uint16_t height;
  uint16_t memory_width;   // размер GRAM, используемый модулем (≤ 132)
  uint16_t memory_height;  // (≤ 162)
  int16_t offset_x;        // смещение видимой области в GRAM
  int16_t offset_y;
  bool invert;             // инверсия цветов (INVON)
  bool rgb_order;          // true = RGB, false = BGR
  uint8_t rotation;        // поворот по умолчанию (0..3)
  uint32_t spi_hz;         // рабочая частота записи SPI
};

// Предел контроллера ST7735: GRAM 132×162
static constexpr uint16_t ST7735_MAX_W = 132;
static constexpr uint16_t ST7735_MAX_H = 162;

#if defined(DISPLAY_PROFILE_ST7735_128X160_TFT18)
// Текущий модуль: «1.8" 128x160 RGB TFT_LCD» (красный язычок плёнки).
// Откалиброван разметкой GRAM (фаза 1): видимая область = столбцы 2..129, строки 1..160
// памяти 132×162; цвета — MADCTL RGB (как у Adafruit BLACKTAB); SPI 40+ МГц сбоит.
static constexpr DisplayProfile DISPLAY_PROFILE = {
    "st7735_128x160_tft18", 128, 160, 132, 162, 2, 1, false, true, 1, 27000000};
#elif defined(DISPLAY_PROFILE_ST7735_128X160_BLACK)
// 1.8" 128×160, аналог Adafruit INITR_BLACKTAB (GRAM 128×160 без смещения)
static constexpr DisplayProfile DISPLAY_PROFILE = {
    "st7735_128x160_black", 128, 160, 128, 160, 0, 0, false, true, 1, 27000000};
#elif defined(DISPLAY_PROFILE_ST7735_128X160_GREEN)
static constexpr DisplayProfile DISPLAY_PROFILE = {
    "st7735_128x160_green", 128, 160, 132, 162, 2, 1, false, false, 1, 27000000};
#elif defined(DISPLAY_PROFILE_ST7735_128X128)
// 1.44" 128×128 (offset зависит от партии: 2/1 или 2/3)
static constexpr DisplayProfile DISPLAY_PROFILE = {
    "st7735_128x128", 128, 128, 132, 132, 2, 1, false, false, 0, 27000000};
#elif defined(DISPLAY_PROFILE_ST7735_80X160)
// 0.96" 80×160 IPS
static constexpr DisplayProfile DISPLAY_PROFILE = {
    "st7735_80x160", 80, 160, 132, 162, 26, 1, true, false, 1, 27000000};
#else
#error "Не выбран профиль дисплея: добавьте -DDISPLAY_PROFILE_<ИМЯ> в build_flags"
#endif

static_assert(DISPLAY_PROFILE.width + DISPLAY_PROFILE.offset_x <= DISPLAY_PROFILE.memory_width &&
                  DISPLAY_PROFILE.height + DISPLAY_PROFILE.offset_y <= DISPLAY_PROFILE.memory_height,
              "видимая область с offset не помещается в memory_width/height");
static_assert(DISPLAY_PROFILE.memory_width <= ST7735_MAX_W &&
                  DISPLAY_PROFILE.memory_height <= ST7735_MAX_H,
              "memory_width/height больше GRAM ST7735");
