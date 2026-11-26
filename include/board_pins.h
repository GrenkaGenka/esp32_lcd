// ============================================================
// Пины ESP32-C3 SuperMini + модуль ST7789 240×240 (SPI) — docs/c3_st7789.md
//
// Выведены GPIO0–10, 20, 21. Strapping: 2, 8, 9 (8 — светодиод, 9 — кнопка BOOT); GPIO18/19 — USB (не выведены);
// GPIO20/21 — UART0 (логи, внешний адаптер). SPI2 на C3 выведен через IO_MUX на 6/7/10: быстрый путь без матрицы GPIO.
// ============================================================
#pragma once

// --- Дисплей (SPI2) ---
#define PIN_TFT_SCK   6   // IO_MUX FSPICLK;  вывод модуля SCL / SCK
#define PIN_TFT_MOSI  7   // IO_MUX FSPID;    вывод модуля SDA / MOSI
#define PIN_TFT_DC    4   // вывод модуля DC / A0 / RS
#define PIN_TFT_RST   3   // вывод модуля RES / RST
// CS: у 7-выводных модулей 240×240 (GND VCC SCL SDA RES DC BLK) вывода CS нет — он сидит на GND внутри модуля,
// тогда нужен SPI mode 3 (профиль) и PIN_TFT_CS = -1. У 8-выводных (есть CS) — -DST7789_HAS_CS: CS на GPIO10, mode 0
#if defined(ST7789_HAS_CS)
#define PIN_TFT_CS    10  // IO_MUX FSPICS0
#else
#define PIN_TFT_CS    -1
#endif
// Подсветка (вывод BLK / BL): по умолчанию на 3V3 (горит всегда). Можно на GPIO — яркость ШИМ, тогда задать номер
#ifndef PIN_TFT_BL
#define PIN_TFT_BL    -1
#endif

// --- Плата ---
#define PIN_LED       8   // синий светодиод, горит при LOW; strapping (при загрузке должен быть HIGH)
#define PIN_BOOT_BTN  9   // кнопка BOOT, к GND; strapping
#define PIN_UART0_TX  21  // логи Serial0 — внешний USB-UART адаптер (RX адаптера)
#define PIN_UART0_RX  20
