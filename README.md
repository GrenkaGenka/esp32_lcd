# espdisp — экран ПК на ESP32

Поток изображения с ПК (монитор, область, окно) на маленький дисплей: ПК → JPEG → USB или Wi-Fi → ESP32 → дисплей.

**Ветка `c3-st7789-240`:** ESP32-C3 SuperMini + ST7789 240×240 (SPI). Статус: код и документация написаны,
сборка и железо не проверялись — чек-лист в [docs/c3_st7789.md](docs/c3_st7789.md).

## Быстрый старт

1. Подключить дисплей (SCL→6, SDA→5, DC→4, RES→3, VCC/BLK→3V3, GND; у 8-выводного модуля CS→10 и `-DST7789_HAS_CS`) —
   таблица и режим SPI в [docs/c3_st7789.md](docs/c3_st7789.md).
2. Проверить дисплей: `pio run -e disptest -t upload`, монитор — `pio device monitor -e disptest --port COM12`.
3. Прошить поток: `pio run -e espdisp -t upload`.
4. На ПК, из папки `host`: `.venv\Scripts\python -m espdisp --port COM12`.

`pio` — `%USERPROFILE%\.platformio\penv\Scripts\pio.exe`, если не в PATH. Порт `COM12` — у этой платы SuperMini; свой — в `platformio.ini` или `--upload-port`.

## Устройство репозитория

| Путь | Что |
|---|---|
| `src/app/espdisp_main.cpp` | прошивка: приём кадров (USB/Wi-Fi), декод JPEG, вывод |
| `src/display/` | драйверы дисплеев (ST7789 — `lgfx_st7789.hpp`) |
| `src/disptest/` | проверка дисплея с командами по Serial |
| `include/` | протокол `proto.h`, пины и профили дисплеев |
| `lib/JPEGDEC/` | JPEGDEC 1.8.4 с дизерингом |
| `host/` | ПК-приложение `python -m espdisp` (захват, JPEG, отправка) |
| `docs/` | документация: [c3_st7789.md](docs/c3_st7789.md) — железо и проверка, [PLAN.md](docs/PLAN.md), [sources.md](docs/sources.md), [wifi.md](docs/wifi.md) |

Браузерная страница-пульт — отдельный проект рядом: `..\espdisp-web` (свой git, ветка `c3-st7789-240`).
