"""Замер задержки «экран ПК -> дисплей ESP» (glass-to-glass).

Открывает окно с миллисекундными часами и транслирует его область на устройство.
Сфотографируйте монитор и дисплей одним кадром (лучше с короткой выдержкой):
задержка = показание на мониторе − показание на дисплее. Сделайте 5–10 снимков, возьмите среднее.

  python -m espdisp.latency --port COM9 [--enc jpeg --quality 95 --fps 30]
"""

import argparse
import ctypes
import sys
import threading
import time
import tkinter as tk
import tkinter.font as tkfont

from . import proto
from .capture import DxcamSource, MssSource
from .screens import Target
from .link import open_link
from .stream import Streamer


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    tgt = ap.add_mutually_exclusive_group(required=True)
    tgt.add_argument("--port", help="USB: COM-порт (Windows) или /dev/tty...")
    tgt.add_argument("--host", help="Wi-Fi: espdisp.local или IP")
    ap.add_argument("--baud", type=int, default=proto.SERIAL_BAUD, help="скорость UART платы (ESP32 + CP2102)")
    ap.add_argument("--enc", default="jpeg", choices=["raw", "jpeg"])
    ap.add_argument("--quality", type=int, default=95)
    ap.add_argument("--fps", type=float, default=30)
    ap.add_argument("--no-adaptive", action="store_true")
    args = ap.parse_args()

    if sys.platform == "win32":
        # координаты Tk в физических пикселях — как у DXGI-захвата
        ctypes.windll.shcore.SetProcessDpiAwareness(2)  # noqa: до Target (тот вызывает повторно — без вреда)

    root = tk.Tk()
    root.title("espdisp latency")
    root.geometry("500x400+60+60")  # 5:4 — как 160×128, без полей
    root.attributes("-topmost", True)
    root.configure(bg="black")
    clock = tk.Label(root, text="00000", font=("Consolas", 110, "bold"), fg="#00ff00", bg="black")
    clock.pack(expand=True, fill="both")
    hint = tk.Label(root, text="Снимите монитор и дисплей одним кадром", fg="white", bg="black",
                    font=("Segoe UI", 11))
    hint.pack(side="bottom")

    # Подогнать шрифт, чтобы влезли все 5 цифр (при масштабе Windows 150–200% 110 pt не помещается
    # и видны только 3 средние цифры — точность чтения падает до 10 мс)
    root.update_idletasks()
    font = tkfont.Font(family="Consolas", size=110, weight="bold")
    while font.measure("00000") > 480 and font.cget("size") > 20:
        font.configure(size=font.cget("size") - 4)
    clock.config(font=font)

    t0 = time.perf_counter()

    def tick():
        clock.config(text=f"{int((time.perf_counter() - t0) * 1000) % 100000:05d}")
        root.after(1, tick)

    tick()
    root.update()
    x, y = clock.winfo_rootx(), clock.winfo_rooty()
    w, h = clock.winfo_width(), clock.winfo_height()
    print(f"[latency] область часов: {x},{y} {w}x{h} (физ. пиксели)")

    stop = threading.Event()

    def worker():
        try:
            target = Target(rect=(x, y, w, h))
            src = DxcamSource(target) if sys.platform == "win32" else MssSource(target)
        except Exception as e:  # dxcam недоступен — запасной путь
            print(f"[latency] dxcam: {e}; использую mss")
            src = MssSource(Target(rect=(x, y, w, h)))
        dev = open_link(args.port, args.host, args.baud)
        st = Streamer(dev, src, args.enc, args.quality, 2, args.fps, 2, "stretch", not args.no_adaptive)
        try:
            st.run(stop=stop)
        finally:
            dev.close()
            src.close()

    th = threading.Thread(target=worker, daemon=True)
    th.start()
    root.protocol("WM_DELETE_WINDOW", lambda: (stop.set(), root.destroy()))
    try:
        root.mainloop()
    except KeyboardInterrupt:
        pass
    stop.set()
    th.join(timeout=3)


if __name__ == "__main__":
    main()
