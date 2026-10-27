# ESP32-C3 SuperMini — адаптация проекта

> Ветка `esp32c3-supermini`. Дисплей тот же: ST7735 1.8" 128×160 (профиль `ST7735_128X160_TFT18`).
> Почему C3 SuperMini и оценки скорости — `docs/hardware_scaling.md`.
> Статус: все окружения собираются; **на железе не проверено** (платы пока нет) — см. «Проверить на плате».

## Плата

| | ESP32-C6-DevKitC-1 (было) | ESP32-C3 SuperMini (стало) |
|---|---|---|
| Чип | ESP32-C6, RISC-V 160 МГц | ESP32-C3FH4, RISC-V 160 МГц |
| SRAM | 512 КБ | 400 КБ |
| Flash | 8 МБ | 4 МБ (в корпусе чипа) |
| USB к ПК | USB Serial/JTAG (COM9) + мост CH343 → UART0 (COM8) | **только** USB Serial/JTAG (один USB-C) |
| Wi-Fi | 6 (11ax) | 4 (b/g/n) |
| Светодиод | WS2812 на GPIO8 | синий на GPIO8, горит при LOW |
| PlatformIO board | `esp32-c6-devkitc-1` | `esp32-c3-devkitm-1` + `board_build.flash_mode = dio` |

## Подключение дисплея — без изменений

Номера GPIO те же, что на C6: SPI2 на C3 тоже выведен через IO_MUX на 6/7/10.

| Дисплей | GPIO | Сторона SuperMini (USB-C сверху) |
|---|---|---|
| SCL / SCK | 6 | правая |
| SDA / MOSI | 7 | правая |
| CS | 10 | правая |
| DC / A0 | 4 | левая |
| RES / RST | 3 | левая |
| VCC | 3V3 | левая |
| GND | GND | левая |
| BL | не подключён | — |

Не занимать: GPIO2, 8, 9 — strapping (8 — светодиод, 9 — кнопка BOOT); 18/19 — USB (не выведены);
20/21 — UART0 (логи). Свободны под тач/джойстик: 0, 1, 5 (ADC1 — только GPIO0–4).

## Порты и логи

- **USB-C** — прошивка, JTAG и канал кадров ESPD. Порт в `platformio.ini` не зафиксирован: PlatformIO
  находит его по VID 303A:1001. Хост: `python -m espdisp --port COMx` (номер — в Диспетчере устройств).
- **Логи** (`Serial0`, ESP-IDF) идут в UART0: **GPIO21 = TX**, GPIO20 = RX. Моста на плате нет — чтобы
  их видеть, нужен внешний USB-UART адаптер 3.3 В (RX адаптера → GPIO21, GND → GND):
  `pio device monitor -e espdisp --port COMy`. Без адаптера всё работает, логов просто не видно.
- В USB-канал логи не пишутся (`esp_log_set_vprintf` → UART), как и на C6.
- `jpegbench` пишет в USB, `diag` — в оба порта; `disptest` и канал UART в `linkbench` требуют адаптер.

## Что изменено

| Что | Было (C6) | Стало (C3 SuperMini) | Зачем |
|---|---|---|---|
| `board` | `esp32-c6-devkitc-1` | `esp32-c3-devkitm-1`, flash DIO | отдельного board-файла SuperMini нет; часть плат не стартует в QIO |
| Разделы `espdisp` | `default_8MB.csv` | `min_spiffs.csv` (app 1.9 МБ ×2, OTA) | flash 4 МБ; прошивка с Wi-Fi ~1.1 МБ |
| Буферы приёма `espdisp` | 4 × 42.8 КБ (RAW + JPEG) | **3 × 24 КБ, только JPEG** (`ESPD_NUM_BUFS`, `ESPD_BUF_PAYLOAD`) | RAM меньше; 4 × 42.8 КБ с Wi-Fi не помещаются |
| CAPS | `enc_mask` RAW+JPEG, `max_payload` = W·H·2 | RAW только если кадр влезает в буфер; `max_payload` = размер буфера | ПК знает реальный предел платы |
| Мощность Wi-Fi | 11 дБм | 8.5 дБм (`ESPD_WIFI_TX_POWER`) | у SuperMini антенна у стабилизатора; на большей мощности плата часто не подключается |
| `board_pins.h` | DevKitC-1, RGB LED | SuperMini: LED (active LOW), BOOT, UART0 | |
| `diag` | `rgbLedWrite` WS2812 | `digitalWrite` синего LED; OpenOCD `esp32c3-builtin.cfg` | |
| `jpegbench` | `esp32c6/rom/tjpgd.h` | `esp32c3/rom/tjpgd.h` (ROM C3 тоже содержит tjpgd) | |
| `env:esp32c3-supermini` | `+<*> -<diag/>` (не собирался: нет библиотек для app/) | `+<main.cpp>` | отладочный скетч Adafruit |
| Хост `stream.py` | JPEG любого размера | JPEG > `max_payload` → q −10 до 40; `--enc raw` без RAW в CAPS → ошибка | раньше превышение давало framing error на плате |

Веб-страница уже учитывала `maxPayload` — изменений не потребовалось.

### Память (оценка до замера)

Статическая RAM `espdisp` — 59 КБ из 320 КБ. Ожидаемо: heap после старта ~260 КБ, Wi-Fi + стек LwIP/mDNS +
задачи ~100–130 КБ, буферы 72 КБ → свободно порядка 60–90 КБ. Реальное значение печатается в логе при
старте (`heap=`) и каждую секунду в `[stats]`. Если запас большой — можно `-DESPD_NUM_BUFS=4`;
вернуть RAW — `-DESPD_BUF_PAYLOAD=42768` (только с 3 буферами и при достаточном heap).

Худший JPEG 160×128 (q95, 4:4:4) — 22.6 КБ, по умолчанию (4:2:0) — ~10 КБ: в 24 КБ помещается.

## Сборка и прошивка

```
pio run -e espdisp -t upload
pio run -e disptest -t upload
```

Если плата не входит в загрузчик автоматически: зажать BOOT, нажать RESET, отпустить BOOT.

## Проверить на плате

- [ ] Плата стартует (DIO), `diag`: чип ESP32-C3, flash 4 МБ, heap.
- [ ] `disptest`: картинка и цвета как на C6 (профиль тот же), SPI 26.67 МГц.
- [ ] `espdisp`: свободный heap с Wi-Fi (`[stats] heap=`) — решить, хватает ли на 4 буфера.
- [ ] Поток по USB: fps и `dec` против C6 (ожидание ~0.8× скорости декода, 30 fps по USB).
- [ ] Wi-Fi на 8.5 дБм: подключение и RSSI; если стабильно — попробовать 11 дБм.
- [ ] `jpegbench`: замер декодеров на C3 для `docs/measurements.md`.
