// ============================================================
// Пины ESP32-C6-DevKitC-1 (проверено, см. ST7735_ESP32C6_config.md)
// ============================================================
#pragma once

// --- Дисплей (SPI2) ---
#define PIN_TFT_SCK   6   // IO_MUX FSPICLK
#define PIN_TFT_MOSI  7   // IO_MUX FSPID
#define PIN_TFT_DC    4   // strapping MTMS — только выход
#define PIN_TFT_CS    10
#define PIN_TFT_RST   3
// BL не подключён: подсветка модуля запитана внутри

// --- Плата ---
#define PIN_RGB_LED   8   // WS2812, strapping
