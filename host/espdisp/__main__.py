"""Стриминг изображения с ПК на дисплей ESP32 (C6/C3 по USB, ESP32 + CP2102 по UART, любая — по Wi-Fi).

Что показывать (по умолчанию — главный монитор целиком):
  --list                         мониторы и окна
  --monitor 2                    другой монитор (номера из --list)
  --region 0,0,800,640           область монитора x,y,w,h
  --pick                         выбрать область мышью (пропорции дисплея, Shift — свободно)
  --window "Chrome"              окно по заголовку/процессу/hwnd (0x1A2B); --region — область внутри окна
Примеры (из папки host):
  python -m espdisp --port COM9 --window vlc --mode fill
  python -m espdisp --port COM9 --pick --mode fill
  python -m espdisp --port COM9 --source test --enc raw
  python -m espdisp --port COM13 --baud 1500000                      (ESP32 + CP2102, 3.5" 480x320)
  python -m espdisp --host espdisp.local --monitor 2 --rotate 0      (Wi-Fi, портрет)
  python -m espdisp --find                                           (платы в сети)
  python -m espdisp --host auto                                      (Wi-Fi, первая найденная плата)
Замер задержки «экран -> дисплей»: python -m espdisp.latency --port COM9 | --host espdisp.local
"""

import argparse
import sys

from . import proto
from .capture import open_source
from .link import open_link
from .runlog import RunLog
from .screens import Target, list_monitors, list_windows, primary_monitor, set_dpi_aware
from .stream import Streamer


def print_list():
    print("Мониторы (--monitor N):")
    for i, m in list_monitors():
        print(f"  {i}: {m['width']}x{m['height']} @ {m['left']},{m['top']}" + ("  главный" if m.get("is_primary") else ""))
    if sys.platform in ("win32", "darwin"):
        print("Окна (--window <часть заголовка | процесс | hwnd>), сверху вниз:")
        for hwnd, title, proc in list_windows():
            print(f"  0x{hwnd:08X}  {proc:<24} {title[:70]}")


def pick_aspect(dev, rotate):
    """Пропорции рамки выбора — по экрану платы (CAPS); нет связи — 160x128."""
    try:
        caps = dev.connect()
        if rotate is not None and caps.rotation != rotate:
            caps = dev.config_rotation(rotate)
        w, h = caps.width, caps.height
    except (OSError, TimeoutError) as e:
        print(f"[host] нет связи с платой ({e}) — рамка 160x128")
        w, h = (128, 160) if rotate in (0, 2) else (160, 128)
    finally:
        dev.close()
    return w / h


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    tgt = ap.add_mutually_exclusive_group()
    tgt.add_argument("--port", help="USB: COM-порт (Windows) или /dev/tty...")
    tgt.add_argument("--host", help="Wi-Fi: espdisp.local, IP или auto — найти плату в сети")
    ap.add_argument("--baud", type=int, default=proto.SERIAL_BAUD,
                    help=f"скорость UART платы (ESP32 + CP2102), по умолчанию {proto.SERIAL_BAUD}")
    ap.add_argument("--list", action="store_true", help="показать мониторы и окна и выйти")
    ap.add_argument("--find", action="store_true", help="найти платы в локальной сети и выйти")
    ap.add_argument("--source", default="dxcam" if sys.platform == "win32" else "mss",
                    choices=["test", "test-heavy", "text", "mss", "dxcam"],
                    help="text — воспроизводимый экран: прокрутка текста исходников + градиент (для замеров)")
    ap.add_argument("--monitor", type=int, help="номер монитора с 1 (см. --list), по умолчанию главный")
    ap.add_argument("--region", help="x,y,w,h — область монитора (или окна при --window)")
    ap.add_argument("--window", help="захват окна: часть заголовка, имя процесса или hwnd 0x...")
    ap.add_argument("--window-frame", action="store_true", help="с рамкой и заголовком окна (по умолчанию — только содержимое)")
    ap.add_argument("--pick", action="store_true", help="выбрать область мышью")
    ap.add_argument("--mode", default="fit", choices=["fit", "fill", "stretch"],
                    help="fit — вписать с полями, fill — заполнить с обрезкой, stretch — растянуть")
    ap.add_argument("--rotate", type=int, choices=[0, 1, 2, 3],
                    help="поворот дисплея: 1 — ландшафт (по умолчанию у профиля), 3 — ландшафт 180°, 0/2 — портрет")
    ap.add_argument("--enc", default="jpeg", choices=["raw", "jpeg"])
    ap.add_argument("--quality", type=int, default=95, help="стартовое и максимальное качество JPEG")
    ap.add_argument("--no-adaptive", action="store_true", help="не менять качество автоматически")
    ap.add_argument("--subsampling", type=int, default=2, choices=[0, 2], help="2 = 4:2:0, 0 = 4:4:4")
    ap.add_argument("--scale", type=float, default=1, choices=[1, 1.5, 2, 4],
                    help="кадр в N раз меньше по стороне, плата растягивает сама (меньше байт и декода); "
                         "1.5 — только ESP32-C6 + шилд 3.5\" (прошивка 0.7+)")
    ap.add_argument("--no-optimize", action="store_true",
                    help="стандартные таблицы Хаффмана (по умолчанию — под кадр: на 5–20%% меньше байт)")
    ap.add_argument("--split", action="store_true",
                    help="кадр двумя JPEG (верх и низ): плата декодирует их на двух ядрах (прошивка 0.6+)")
    ap.add_argument("--fps", type=float, default=30)
    ap.add_argument("--inflight", type=int, default=2, help="кадров без ACK «в полёте»")
    ap.add_argument("--duration", type=float, default=0, help="секунд, 0 = бесконечно")
    ap.add_argument("--log-dir", help="куда писать журнал прогона (.log и .csv), по умолчанию logs/ в корне проекта")
    ap.add_argument("--tag", default="", help="метка в имени файлов журнала")
    ap.add_argument("--no-log", action="store_true", help="не писать журнал в файлы")
    args = ap.parse_args()

    sys.stdout.reconfigure(errors="replace")  # заголовки окон бывают с символами вне кодировки консоли
    set_dpi_aware()  # до любого захвата и окон: всё в физических пикселях
    if args.list:
        print_list()
        return
    if args.find:
        from .link import discover

        devs = discover()
        for ip, c in devs:
            print(f"  {ip:<15} {c.firmware}, {c.profile} {c.width}x{c.height}   →  --host {ip}")
        if not devs:
            print("  плат не найдено (та же сеть? Wi-Fi задан? — python -m espdisp.wifi --port COMx)")
        return
    if not (args.port or args.host):
        ap.error("нужен --port или --host")
    if args.window and args.pick:
        ap.error("--window и --pick вместе не используются")

    region = tuple(int(v) for v in args.region.split(",")) if args.region else None
    dev = open_link(args.port, args.host, args.baud)
    target = None
    if args.source in ("mss", "dxcam"):
        if args.pick:
            from .pick import pick_region

            aspect = pick_aspect(dev, args.rotate)
            rect, mi = pick_region(args.monitor or primary_monitor(), aspect)
            if rect is None:
                print("[host] отменено")
                return
            m = dict(list_monitors())[mi]
            print(f"[host] выбрано: --monitor {mi} --region {rect[0] - m['left']},{rect[1] - m['top']},{rect[2]},{rect[3]}")
            target = Target(rect=rect)
        else:
            target = Target(args.monitor, region, args.window, client=not args.window_frame)
        print(f"[host] захват: {target.describe()}")
    src = open_source(args.source, target)
    rl = None if args.no_log else RunLog(args.log_dir, args.tag or (f"c{args.port}" if args.port else "udp"))
    if rl:
        print(f"[host] журнал: {rl.path_log} и {rl.path_csv}")
    st = Streamer(dev, src, args.enc, args.quality, args.subsampling, args.fps, args.inflight, args.mode,
                  not args.no_adaptive, args.rotate, log=rl.log if rl else print, scale={1: 0, 2: 1, 4: 2, 1.5: proto.FRAME_SCALE_3_2}[args.scale],
                  split=args.split, optimize=not args.no_optimize, on_row=rl.row if rl else None)
    try:
        st.run(args.duration)
    except KeyboardInterrupt:
        pass
    finally:
        dev.close()
        src.close()
        if rl:
            rl.close()


if __name__ == "__main__":
    main()
