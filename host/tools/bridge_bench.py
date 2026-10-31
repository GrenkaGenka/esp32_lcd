"""Мост ESP32-C6: USB Serial/JTAG -> UART1 — замер скорости (пара к src/c6bridge/bridge_bench.cpp, env:c6bridge).

Подготовка: перемычка GPIO18 (UART1 TX) <-> GPIO19 (UART1 RX) на C6, EN не замкнут на GND.
  python tools/bridge_bench.py --port COM9
  python tools/bridge_bench.py --port COM9 --bauds 4000000 5000000 --size 2097152 --chunks 65536

На каждую скорость два замера:
  gen — данные генерирует C6 сама: потолок UART1 и приёма без USB;
  usb — данные с ПК по USB -> UART1: то, что получит ESP32-WROOM, если C6 станет мостом.
Скорость — по времени первого и последнего принятого в UART1 байта.
"""

import argparse
import os
import time
import zlib

from bench_link import LineIO, open_serial, rtt_test, fmt_rtt

DEFAULT_BAUDS = [921600, 2000000, 3000000, 4000000, 5000000]


def parse_done(line):
    f = line.split()
    return dict(n_in=int(f[1]), rx=int(f[2]), crc_in=int(f[3], 16), crc_rx=int(f[4], 16), us_in=int(f[5]),
                us_rx=int(f[6]), ovf=int(f[7]), full=int(f[8]), line=int(f[9]))


def fmt(name, baud, d, host_crc=None):
    ok_rx = d["rx"] == d["n_in"] and d["crc_rx"] == d["crc_in"]
    ok_usb = host_crc is None or d["crc_in"] == host_crc
    rate = d["rx"] / (d["us_rx"] / 1e6) / 1024 if d["us_rx"] else 0
    rate_in = d["n_in"] / (d["us_in"] / 1e6) / 1024 if d["us_in"] else 0
    theory = baud / 10 / 1024
    return (f"{baud:>8} {name:<4} | {d['rx']:>8}/{d['n_in']:<8} Б | UART {rate:7.1f} КБ/с (теория {theory:6.1f}, "
            f"{100 * rate / theory:3.0f}%) | вход {rate_in:7.1f} КБ/с | crc {'OK' if ok_rx and ok_usb else 'BAD'}"
            f"{'' if ok_usb else ' (USB)'} | ovf {d['ovf']} full {d['full']} line {d['line']}")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", required=True, help="COM нативного USB C6 (COM9)")
    ap.add_argument("--bauds", type=int, nargs="+", default=DEFAULT_BAUDS)
    ap.add_argument("--size", type=int, default=1 << 20, help="байт на замер")
    ap.add_argument("--chunks", type=int, nargs="+", default=[65536], help="блок записи на ПК (usb)")
    args = ap.parse_args()

    s = open_serial(args.port)
    io = LineIO(s.write, lambda: s.read(s.in_waiting or 1))
    io.drain()
    print(fmt_rtt("USB", rtt_test(io, count=50)))
    for baud in args.bauds:
        io.write(f"BAUD {baud}\n".encode())
        real = int(io.readline(prefix="OK").split()[1])
        if real != baud:
            print(f"{baud:>8}      | реальная скорость UART1 {real}")
        try:
            io.write(f"GEN {args.size}\n".encode())
            print(fmt("gen", real, parse_done(io.readline(timeout=60, prefix="DONE"))), flush=True)
            for chunk in args.chunks:
                data = os.urandom(args.size)
                io.write(f"TX {args.size}\n".encode())
                io.readline(prefix="OK")
                for off in range(0, len(data), chunk):
                    io.write(data[off:off + chunk])
                d = parse_done(io.readline(timeout=60, prefix="DONE"))
                print(fmt(f"usb{chunk // 1024}K" if chunk >= 1024 else f"usb{chunk}", real, d,
                          zlib.crc32(data) & 0xFFFFFFFF), flush=True)
        except TimeoutError as e:
            print(f"{baud:>8}      | ОШИБКА: {e}")
            io.drain(1.0)
    s.close()


if __name__ == "__main__":
    main()
