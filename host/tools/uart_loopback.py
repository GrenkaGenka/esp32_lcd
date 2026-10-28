"""Проверка моста USB-UART петлёй: какие скорости тянет сам мост, без прошивки ESP32.

Подготовка (DevKit с CP2102, docs/tests_tft35.md, тест T3):
  1. ESP32 держать в сбросе: перемычка EN -> GND (или зажать кнопку EN/RST) — выводы чипа отпущены.
  2. Перемычка TX0 (GPIO1) <-> RX0 (GPIO3) на штырьках платы: мост получает назад всё, что отправил.
Запуск (из папки host, порт не занят другой программой):
  python tools/uart_loopback.py --port COM13
  python tools/uart_loopback.py --port COM13 --bauds 921600 1000000 1500000 2000000 --size 262144
"""

import argparse
import os
import time
import zlib

import serial

DEFAULT_BAUDS = [115200, 460800, 921600, 1000000, 1500000, 2000000, 3000000]


def run_one(port, baud, size, chunk):
    data = os.urandom(size)
    try:
        s = serial.Serial(port, baud, timeout=0.2, write_timeout=5)
    except (serial.SerialException, ValueError) as e:
        return f"порт не открылся: {e}"
    # DTR/RTS на DevKit ведут в схему автосброса; при EN на GND это неважно, но линии лучше не дёргать
    s.dtr = False
    s.rts = False
    s.reset_input_buffer()
    rx = bytearray()
    t0 = time.perf_counter()
    try:
        for i in range(0, size, chunk):
            s.write(data[i:i + chunk])
            rx += s.read(s.in_waiting)
        end = time.perf_counter() + 2.0
        while len(rx) < size and time.perf_counter() < end:
            got = s.read(max(1, s.in_waiting))
            if got:
                rx += got
                end = time.perf_counter() + 0.5
    except serial.SerialTimeoutException:
        s.close()
        return "запись не проходит (write timeout)"
    dt = time.perf_counter() - t0
    s.close()
    errors = sum(1 for a, b in zip(data, rx) if a != b) if len(rx) == size else None
    ok = len(rx) == size and zlib.crc32(rx) == zlib.crc32(data)
    rate = len(rx) / dt / 1024
    theory = baud / 10 / 1024
    status = "OK" if ok else (f"ошибок в байтах: {errors}" if errors is not None else "потеря данных")
    return f"{len(rx):>8}/{size} Б  {rate:7.1f} КБ/с (теория {theory:6.1f})  {status}"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", required=True)
    ap.add_argument("--bauds", type=int, nargs="+", default=DEFAULT_BAUDS)
    ap.add_argument("--size", type=int, default=131072, help="байт на каждую скорость")
    ap.add_argument("--chunk", type=int, default=4096, help="блок записи")
    args = ap.parse_args()
    print(f"петля {args.port}: {args.size} Б на скорость (EN на GND, TX0-RX0 замкнуты)")
    for b in args.bauds:
        print(f"{b:>8} бод: {run_one(args.port, b, args.size, args.chunk)}", flush=True)


if __name__ == "__main__":
    main()
