# ST7735 TFT + ESP32-C6 — Рабочая конфигурация

> Дата: 2026-10-21 | Проект: `esp3` | Плата: ESP32-C6-DevKitC-1

## Схема подключения (проверено, работает)

| Дисплей | GPIO ESP32-C6 | Примечание |
|---------|--------------|------------|
| SCL / SCK | **GPIO 6** | SPI2 Clock |
| SDA / MOSI | **GPIO 7** | SPI2 MOSI |
| RES / RST | **GPIO 3** | Сброс |
| DC / A0 | **GPIO 4** | Data/Command |
| CS | **GPIO 10** | НЕ GPIO 18/19 — они заняты USB! |
| BL / LED | **не подключён** | Подсветка работает и без него (запитана внутри модуля); управлять яркостью нельзя |
| VCC | **3.3V** | Ярче при 5V если есть LDO на плате |
| GND | **GND** | |

> ⚠️ Поправка (2026-10-25): на ESP32-C6 линии USB — **GPIO12 (D-) / GPIO13 (D+)**, а не 18/19
> (user guide DevKitC-1). Причина белого экрана с CS=GPIO18 была, вероятно, другой. CS оставляем на GPIO10.
> Логи `Serial` идут в UART0 → порт моста CH343 (COM8), а не в нативный USB (COM9).

## Ключевые настройки кода

```cpp
// Явная инициализация SPI2 — ОБЯЗАТЕЛЬНО перед initR()
SPI.begin(TFT_SCK, -1, TFT_MOSI, TFT_CS);

// Ручной аппаратный сброс — для надёжности
pinMode(TFT_RST, OUTPUT);
digitalWrite(TFT_RST, LOW);  delay(100);
digitalWrite(TFT_RST, HIGH); delay(100);

// Инициализация дисплея
tft.initR(INITR_BLACKTAB);   // 128x160, чёрная рамка

// Скорость SPI — ставить ПОСЛЕ initR()!
tft.setSPISpeed(27000000);   // 27 МГц (максимум ST7735)
```

> 🔑 КРИТИЧНО: SPI.begin() с явными пинами обязателен для ESP32-C6.
> Без него аппаратный SPI молча работает на дефолтных пинах, игнорируя твои.

## platformio.ini

```ini
[env:esp32c6-devkitc-1]
platform = espressif32
board = esp32-c6-devkitc-1
framework = arduino
upload_port = COM9
monitor_port = COM9
monitor_speed = 115200
upload_speed = 460800
upload_protocol = esptool
board_upload.before_reset = usb_reset
board_upload.after_reset = hard_reset
lib_deps =
    adafruit/Adafruit NeoPixel
    adafruit/Adafruit ST7735 and ST7789 Library
    adafruit/Adafruit GFX Library
```

## Версии библиотек (проверено)

| Библиотека | Версия |
|---|---|
| Adafruit ST7735 and ST7789 Library | 1.12.0 |
| Adafruit GFX Library | 1.13.0 |
| framework-arduinoespressif32 | 3.3.12 |
| platform espressif32 | 8.0.0 |

## Что НЕ работало и почему

| Симптом | Причина | Решение |
|---|---|---|
| Белый экран | CS на GPIO18 (USB конфликт) | Переключить CS на GPIO10 |
| Белый экран | Нет SPI.begin() с явными пинами | Добавить перед initR() |
| Все 3 initR() одинаковы | SPI не работает — дисплей не получает команды | Исправить пины |
| BL пин не управляет яркостью | Подсветка подключена к VCC внутри модуля | Управлять VCC или принять как есть |

## Характеристики модуля

- **Драйвер:** ST7735
- **Разрешение:** 128x160 пикселей
- **Интерфейс:** 4-wire SPI
- **Инициализация:** INITR_BLACKTAB
- **Ориентация:** setRotation(0) — портрет
- **Подсветка:** жёстко подключена к VCC (BL пин выведен, но не управляемый)

## Программный SPI (запасной вариант)

```cpp
// Медленнее, но всегда работает (не зависит от SPI hardware)
Adafruit_ST7735 tft = Adafruit_ST7735(TFT_CS, TFT_DC, TFT_MOSI, TFT_SCK, TFT_RST);
// SPI.begin() в этом случае НЕ нужен
```

## Полезные команды

```bash
pio run                   # Сборка
pio run --target upload   # Загрузка
pio device monitor        # Serial монитор 115200
```
