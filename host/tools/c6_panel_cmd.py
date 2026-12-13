"""Команда тестовой прошивке tft35c6test по COM8 (UART0 через CH343) и её ответ.

python host/tools/c6_panel_cmd.py "fill FFFFFF" [секунд ожидания ответа]
DTR/RTS снимаются до открытия порта: на COM8 они ведут EN и GPIO9 платы (сброс / режим прошивки).
"""
import sys
import time

import serial

PORT = "COM8"


def main():
    sys.stdout.reconfigure(encoding="utf-8")
    cmd = sys.argv[1] if len(sys.argv) > 1 else ""
    wait = float(sys.argv[2]) if len(sys.argv) > 2 else 1.5
    s = serial.Serial()
    s.port, s.baudrate, s.timeout = PORT, 115200, 0.1
    s.dtr = False
    s.rts = False
    s.open()
    try:
        s.reset_input_buffer()
        if cmd:
            s.write((cmd + "\n").encode())
        end = time.time() + wait
        buf = b""
        while time.time() < end:
            buf += s.read(4096)
        sys.stdout.write(buf.decode("utf-8", "replace"))
    finally:
        s.close()


if __name__ == "__main__":
    main()
