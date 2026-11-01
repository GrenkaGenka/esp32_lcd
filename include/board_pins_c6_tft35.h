// ============================================================
// Пины ESP32-C6-DevKitC-1 + 3.5" TFT LCD Shield 320×480, 8 бит 8080 (PARLIO TX) — docs/c6_migration.md, раздел 4
//
// Не используем: 12/13 (нативный USB — канал данных с ПК), 16/17 (UART0 -> CH343, логи),
// strapping 8 (ещё и RGB-светодиод), 9 (BOOT), 15. В запасе — 20–23.
// ============================================================
#pragma once

// --- Шина данных 8080: PARLIO TXD[0..7] через матрицу GPIO ---
#define PIN_LCD_D0    5
#define PIN_LCD_D1    4
#define PIN_LCD_D2    10
#define PIN_LCD_D3    20
#define PIN_LCD_D4    1
#define PIN_LCD_D5    0
#define PIN_LCD_D6    7
#define PIN_LCD_D7    6

// --- Управление ---
#define PIN_LCD_WR    2   // такт PARLIO: данные меняются по спаду, панель защёлкивает по фронту
#define PIN_LCD_RS    11   // D/C — GPIO, переключается между передачами
#define PIN_LCD_CS    19  // valid PARLIO (TXD[15]), инвертирован: CS = 0 только во время передачи
#define PIN_LCD_RST   18
// LCD_RD — на 3.3V: буферы 74x245 на шилде однонаправленные, чтение из панели невозможно
#define PIN_LCD_RD    -1
