"""Отладка Wi-Fi платы: выполнить команды espdisp.wifi и параллельно писать строки [wifi] из UART (COM8)
с отметками времени — видно, в каком порядке плата получает события и что видит ПК.

  python tools/wifi_uart_trace.py --usb COM9 --uart COM8 -- --ssid test-net --password dummypass123 -- --forget
Каждая группа аргументов после "--" — отдельный запуск python -m espdisp.wifi.
"""

import argparse
import os
import subprocess
import sys
import threading
import time

import serial


def main():
    argv = sys.argv[1:]
    groups, cur = [], None
    for a in argv:
        if a == "--":
            cur = []
            groups.append(cur)
        elif cur is not None:
            cur.append(a)
    own = argv[: argv.index("--")] if "--" in argv else argv
    ap = argparse.ArgumentParser()
    ap.add_argument("--usb", default="COM9")
    ap.add_argument("--uart", default="COM8")
    args = ap.parse_args(own)

    log, stop, t0 = [], threading.Event(), time.time()
    u = serial.Serial()
    u.port, u.baudrate, u.timeout, u.dtr, u.rts = args.uart, 115200, 0.1, False, False
    u.open()

    def reader():
        buf = b""
        while not stop.is_set():
            buf += u.read(512)
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                line = line.decode("utf-8", "replace").strip()
                if "[wifi]" in line:
                    log.append((time.time() - t0, "UART", line))

    th = threading.Thread(target=reader, daemon=True)
    th.start()
    env = {**os.environ, "PYTHONIOENCODING": "utf-8", "PYTHONUNBUFFERED": "1"}
    for g in groups:
        p = subprocess.Popen([sys.executable, "-m", "espdisp.wifi", "--port", args.usb, *g], stdout=subprocess.PIPE,
                             text=True, encoding="utf-8", env=env)
        for line in p.stdout:
            log.append((time.time() - t0, "HOST", line.rstrip()))
        p.wait()
    time.sleep(1)
    stop.set()
    th.join(1)
    u.close()
    for t, src, line in sorted(log):
        print(f"{t:6.2f} {src} {line}")


if __name__ == "__main__":
    main()
