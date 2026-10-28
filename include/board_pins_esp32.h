// ============================================================
// Пины ESP32-WROOM-32 DevKit (CP2102 -> UART0) + 3.5" TFT LCD Shield 320×480, 8 бит 8080
// Схема подключения и обоснование — docs/tft35_esp32.md
//
// Не используем: GPIO6–11 (flash), 1/3 (UART0 = CP2102, прошивка и логи),
// strapping 0, 2, 5, 12, 15 (12 = MTDI задаёт напряжение flash — подтяжка в 1 = 1.8 V, не загрузится).
// GPIO34–39 — только вход. 18/19/23/5 оставлены под SD-карту на VSPI.
// ============================================================
#pragma once

// --- Шина данных 8080 (I2S0 в режиме LCD, любые выходные GPIO через матрицу) ---
#define PIN_LCD_D0    16
#define PIN_LCD_D1    4
#define PIN_LCD_D2    23
#define PIN_LCD_D3    22
#define PIN_LCD_D4    21
#define PIN_LCD_D5    19
#define PIN_LCD_D6    18
#define PIN_LCD_D7    17

// --- Управление ---
#define PIN_LCD_WR    26
#define PIN_LCD_RS    25  // D/C
#define PIN_LCD_CS    33
#define PIN_LCD_RST   32
// LCD_RD — на 3.3V: буферы 74x245 на шилде однонаправленные, чтение из панели невозможно
#define PIN_LCD_RD    -1
// F_CS — выбор SPI-flash шрифтов на шилде (микросхемы нет) — не подключается

// --- Логи espdisp: UART1 (UART0 занят каналом данных с ПК через CP2102) ---
// Читать — внешним USB-UART адаптером (его RX -> GPIO2, GND -> GND), 115200.
// GPIO2 — strapping, но TX включается после загрузки; на многих DevKit на нём синий светодиод — мигает от логов.
#define PIN_LOG_TX    2
#define PIN_LOG_RX    -1  // без RX: висящий вход (например, GPIO34 без подтяжки) ловит наводки от антенны

// --- SD-карта на шилде (VSPI, пока не используется) ---
#define PIN_SD_SCK    18
#define PIN_SD_MISO   19  // SD_DO
#define PIN_SD_MOSI   23  // SD_DI
#define PIN_SD_CS     5   // SD_SS; strapping, но подтяжка вверх на модуле совпадает с неактивным CS
