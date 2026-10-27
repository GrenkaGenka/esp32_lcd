// ============================================================
// Пины ESP32-C3 SuperMini (см. docs/esp32c3_supermini.md)
// Выведены GPIO0–10, 20, 21. Strapping: 2, 8, 9. USB D-/D+ = GPIO18/19 (на гребёнку не выведены).
// Дисплей — на тех же номерах GPIO, что и на ESP32-C6-DevKitC-1: шлейф переносится без изменений.
// ============================================================
#pragma once

// --- Дисплей (SPI2) ---
#define PIN_TFT_SCK   6   // IO_MUX FSPICLK
#define PIN_TFT_MOSI  7   // IO_MUX FSPID
#define PIN_TFT_DC    4   // MTMS — пин JTAG только при выборе JTAG через eFuse, по умолчанию свободен
#define PIN_TFT_CS    10  // IO_MUX FSPICS0
#define PIN_TFT_RST   3
// BL не подключён: подсветка модуля запитана внутри

// --- Плата ---
#define PIN_LED       8   // синий светодиод, горит при LOW; strapping (при загрузке должен быть HIGH)
#define PIN_BOOT_BTN  9   // кнопка BOOT, к GND; strapping
#define PIN_UART0_TX  21  // логи Serial0 — внешний USB-UART адаптер (RX адаптера)
#define PIN_UART0_RX  20
