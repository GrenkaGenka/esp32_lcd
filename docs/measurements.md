# Журнал замеров

## Фаза 0 — ревизия окружения и железа (2026-10-25)

Прошивка: `env:diag` (`src/diag/diag_info.cpp`), сборка debug.

### Порты

| COM | Устройство | VID:PID | Назначение |
|---|---|---|---|
| COM9 | USB Serial/JTAG (нативный, GPIO12/13) | 303A:1001 | прошивка, JTAG (MI_02, драйвер есть), **канал данных** |
| COM8 | мост **CH343** → UART0 (GPIO16/17) | 1A86:55D3 | `Serial`, **логи** |

- В сборке `ARDUINO_USB_MODE=1`, `ARDUINO_USB_CDC_ON_BOOT=0` (по умолчанию в `platformio-build.py`):
  `Serial` = UART0 (COM8), нативный USB — отдельным объектом `HWCDC`.
  ⚠️ В `env:esp32c6-devkitc-1` указан `monitor_port = COM9`, но `Serial.print` из `main.cpp` уходит в **COM8**.
- Мост — CH343 (а не CP2102N): сам чип умеет до 6 Мбод. Сколько реально тянет UART0 C6 + CH343 — замерим в фазе 2.
- Оба порта работают одновременно и независимо: команды `info/ping/echo` отвечают по каждому, логи UART не мешают USB.
- Прошивка по COM9 (`usb_reset`): 315 КБ за 1.3 с (~1.9 Мбит/с со сжатием).

### Чип и память

| Параметр | Значение |
|---|---|
| Чип | ESP32-C6 (QFN40) rev **v0.2**, 1 ядро + LP, 160 МГц, кварц 40 МГц |
| Flash | 8 МБ (ID 20/4017), 80 МГц, QIO |
| PSRAM | нет |
| MAC (STA) | 98:A3:16:9B:11:F8 |
| ESP-IDF / Arduino | **v5.5.5** / **3.3.12**, platform espressif32 8.0.0 |
| Heap всего / свободно | 465 676 / 424 456 Б |
| Наибольший блок (в т.ч. DMA-capable) | 401 396 Б |
| Приложение | 315 КБ, раздел app = **1.25 МБ** (дефолтная таблица разделов) |

Выводы:
- Под буферы кадров (40 КБ ×N) и JPEG места с большим запасом; вся куча DMA-capable.
- Таблица разделов использует 1.25 МБ из 8 МБ — когда прошивка с Wi-Fi вырастет, перейти на `board_build.partitions` с большим app (например, `default_8MB.csv`).

### JTAG-отладка

- Установленный по умолчанию `tool-openocd-esp32` 2.1100.20220706 (OpenOCD v0.11.0-esp32-20220706) **не знает ESP32-C6**
  (в `scripts/target` есть только esp32/c2/c3/s2/s3). Платформа требует `~2.1100.0`.
- В `env:diag` закреплён `platformio/tool-openocd-esp32@2.1200.20230419` (v0.12.0-esp32-20230419): в нём есть `board/esp32c6-builtin.cfg`.
- Драйвер USB-JTAG в Windows уже стоит (интерфейс MI_02 «USB JTAG/serial debug unit», статус OK).
- ✅ OpenOCD видит чип: TAP `0x0000dc25` (Espressif), 2 харта (HP + LP), JTAG 24 МГц.
- ❌ При подключении GDB flasher-stub OpenOCD 2023 падает на прошивке IDF 5.5: `PMP Load access fault`,
  `Failed to probe flash` → GDB-соединение отклонено. Обход: `-c "set ESP_FLASH_SIZE 0"` (без поддержки flash,
  только аппаратные брейкпоинты; прошиваем всё равно через esptool).
- ⚠️ После падения stub'а Debug Module остался в `busy` (`Failed to read MISA`); не помогают ни сброс через esptool (RTS), ни
  перезапуск OpenOCD → помогло только переподключение USB (сброс по питанию).
- ✅ После переподключения, с `ESP_FLASH_SIZE 0`: GDB подключается, `monitor reset halt`, аппаратный брейкпоинт на `setup()`
  срабатывает, backtrace до `loopTask`/`vPortTaskWrapper`, список FreeRTOS-задач (IDLE, loopTask, Tmr Svc, esp_timer, main),
  чтение переменных и памяти работают.
- ⚠️ **Ограничение:** после остановки на брейкпоинте `continue` приводит к панике `Interrupt wdt timeout on CPU0` —
  сторожевой таймер прерываний тикает, пока CPU стоит. Вызов функций из GDB (`print f()`) тоже ломается (semihosting в panic-handler).
  Т.е. JTAG пригоден для «остановиться и посмотреть» и для разбора паник, но не для пошаговой отладки с продолжением.
  Отключить IWDT через sdkconfig в Arduino нельзя (библиотеки IDF прекомпилированы).
  Варианты: новый OpenOCD с GitHub Espressif (v0.12.0-esp32-2025xxxx), либо `framework = espidf` с `CONFIG_ESP_INT_WDT=n` в debug-сборке.
- Обход записан в `env:diag` (`debug_server` с `set ESP_FLASH_SIZE 0`, `debug_load_mode = manual`).
  Проверен только ручной запуск OpenOCD + GDB; `pio debug` в пакетном режиме пропускает свой init — проверить из VS Code.
- После отладочной сессии чип может остаться в halt → `esptool --port COM9 chip-id` (hard reset) возвращает его в работу.

Ручной запуск (рабочий рецепт):

```bash
openocd -s <pkg>/share/openocd/scripts -c "set ESP_FLASH_SIZE 0" -f board/esp32c6-builtin.cfg
riscv32-esp-elf-gdb-no-python .pio/build/diag/firmware.elf -ex "target extended-remote :3333" -ex "monitor reset halt" -ex "thbreak setup" -ex "continue"
```
