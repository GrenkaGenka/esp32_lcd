"""Wi-Fi платы по USB: задать сеть и пароль, посмотреть состояние, найти сети, забыть сеть.

  python -m espdisp.wifi --port COM9                       # состояние
  python -m espdisp.wifi --port COM9 --scan                # сети вокруг платы
  python -m espdisp.wifi --port COM9 --ssid MyNet          # пароль спросит скрыто (не попадёт в историю)
  python -m espdisp.wifi --port COM9 --ssid Guest --open   # открытая сеть без пароля
  python -m espdisp.wifi --port COM9 --forget              # стереть сеть из платы (останется include/secrets.h, если есть)
  python -m espdisp.wifi --port COM9 --on                  # включить радио (до следующего подключения по USB)
  python -m espdisp.wifi --port COM9 --off                 # выключить радио и не включать само

По USB плата Wi-Fi не использует: после HELLO радио выключено (мешает потоку), без HELLO ~3 с после включения платы
оно стартует само. Настройка сети и поиск включают радио на время работы с платой.

Сеть хранится в NVS платы и переживает перепрошивку приложения; она важнее include/secrets.h.
Команды принимаются только по USB. Пароль плата обратно не отдаёт.
"""

import argparse
import getpass
import sys
import time

from . import proto
from .link import SerialLink


def wait_result(dev, timeout):
    """Ждать успеха или устойчивой ошибки: «нет сети»/«неверный пароль» подтверждаем двумя попытками подряд
    (плата повторяет попытку раз в 5 с — одна неудача бывает случайной)."""
    end = time.time() + timeout
    st, last, fails = dev.wifi, None, 0
    while time.time() < end:
        st = dev.wifi_status()
        if st.state != last:
            print(f"  … {st.describe()}")
            if st.state in (proto.WIFI_NO_AP, proto.WIFI_AUTH_FAIL):
                fails += 1
            last = st.state
        if st.state in (proto.WIFI_CONNECTED, proto.WIFI_OFF) or fails >= 2:
            return st
        time.sleep(0.5)
    return st


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", required=True, help="USB-порт платы (COM9, /dev/tty.usbmodem…)")
    g = ap.add_mutually_exclusive_group()
    g.add_argument("--ssid", help="задать сеть (имя)")
    g.add_argument("--scan", action="store_true", help="найти сети вокруг платы")
    g.add_argument("--forget", action="store_true", help="стереть сеть из NVS платы")
    g.add_argument("--on", action="store_true", help="включить радио платы (до следующего HELLO по USB)")
    g.add_argument("--off", action="store_true", help="выключить радио платы и не включать его само")
    ap.add_argument("--password", help="пароль (лучше не указывать — спросит скрыто)")
    ap.add_argument("--open", action="store_true", help="открытая сеть без пароля")
    ap.add_argument("--timeout", type=float, default=20, help="сколько ждать подключения, с")
    ap.add_argument("--baud", type=int, default=proto.SERIAL_BAUD, help="скорость UART платы (ESP32 + CP2102)")
    args = ap.parse_args()
    sys.stdout.reconfigure(errors="replace")

    dev = SerialLink(args.port, args.baud)
    try:
        caps = dev.connect()
        print(f"[wifi] плата {caps.firmware} на {args.port}")
        if args.scan:
            print("[wifi] поиск сетей (несколько секунд)…")
            nets = dev.wifi_scan()
            if not nets:
                print("  сетей не найдено")
            for r in nets:
                print(f"  {r.rssi:4d} дБм  кан {r.channel:2d}  {'WPA ' if r.secure else 'откр'}  {r.ssid or '(скрытая)'}")
            return 0
        if args.on or args.off:
            st = dev.wifi_ctl(start=args.on)
            print(f"[wifi] {st.describe()}")
            return 0
        if args.forget:
            st = dev.wifi_set("", forget=True)
            print(f"[wifi] сеть стёрта; теперь: {st.describe()}")
            st = wait_result(dev, args.timeout) if st.state != proto.WIFI_OFF else st
            print(f"[wifi] итог: {st.describe()}")
            return 0
        if args.ssid:
            if args.open:
                password = ""
            elif args.password is not None:
                password = args.password
            else:
                password = getpass.getpass(f"Пароль сети «{args.ssid}» (ввод скрыт): ")
            dev.wifi_set(args.ssid, password)
            print(f"[wifi] сеть «{args.ssid}» сохранена в плате, подключение…")
            st = wait_result(dev, args.timeout)
            print(f"[wifi] итог: {st.describe()}")
            if st.state == proto.WIFI_CONNECTED:
                print(f"[wifi] трансляция по Wi-Fi: python -m espdisp --host espdisp.local   (или --host {st.ip})")
                return 0
            return 1
        print(f"[wifi] {dev.wifi_status().describe()}")
        return 0
    except ValueError as e:
        print(f"[wifi] {e}")
        return 2
    except TimeoutError as e:
        print(f"[wifi] {e}")
        return 1
    finally:
        dev.close()


if __name__ == "__main__":
    sys.exit(main())
