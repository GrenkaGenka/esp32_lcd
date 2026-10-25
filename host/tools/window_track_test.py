"""Проверка захвата окна без дисплея: окно с цветными четвертями двигается и меняет размер,
в том числе на другой монитор; захваченный кадр сверяется с ожидаемыми цветами.

  python tools/window_track_test.py [--source dxcam|mss]
"""

import argparse
import sys
import time
import tkinter as tk

sys.path.insert(0, __file__.rsplit("tools", 1)[0])

from espdisp.capture import open_source  # noqa: E402
from espdisp.screens import Target, list_monitors, set_dpi_aware  # noqa: E402

TITLE = "espdisp window-track test"
COLORS = {"tl": "#ff0000", "tr": "#00ff00", "bl": "#0000ff", "br": "#ffff00"}
RGB = {"tl": (255, 0, 0), "tr": (0, 255, 0), "bl": (0, 0, 255), "br": (255, 255, 0)}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--source", default="dxcam", choices=["dxcam", "mss"])
    args = ap.parse_args()
    set_dpi_aware()
    mons = list_monitors()

    root = tk.Tk()
    root.title(TITLE)
    root.attributes("-topmost", True)
    cv = tk.Canvas(root, highlightthickness=0)
    cv.pack(fill="both", expand=True)

    def paint():
        cv.delete("all")
        w, h = cv.winfo_width(), cv.winfo_height()
        cv.create_rectangle(0, 0, w // 2, h // 2, fill=COLORS["tl"], width=0)
        cv.create_rectangle(w // 2, 0, w, h // 2, fill=COLORS["tr"], width=0)
        cv.create_rectangle(0, h // 2, w // 2, h, fill=COLORS["bl"], width=0)
        cv.create_rectangle(w // 2, h // 2, w, h, fill=COLORS["br"], width=0)

    cv.bind("<Configure>", lambda e: paint())
    root.geometry("400x320+200+200")
    root.update()
    time.sleep(0.3)
    root.update()

    target = Target(window=TITLE, refresh=0.0)
    src = open_source(args.source, target)
    steps = [("start", "400x320+200+200")]
    steps.append(("сдвиг", "400x320+900+500"))
    steps.append(("размер", "640x200+900+500"))
    for i, m in mons[1:]:
        steps.append((f"монитор {i}", f"500x400+{m['left'] + 300}+{m['top'] + 300}"))
    steps.append(("назад", "400x320+300+300"))

    ok = True
    for name, geo in steps:
        root.geometry(geo)
        for _ in range(10):
            root.update()
            time.sleep(0.03)
        frame = None
        for _ in range(5):  # несколько захватов — DXGI может отдать кадр до перерисовки
            frame = src.grab()
            root.update()
            time.sleep(0.03)
        cur = target.current()
        h, w = frame.shape[:2]
        px = lambda y, x: tuple(int(v) for v in frame[y, x][:3][::-1]) if src.order == "BGRA" else tuple(frame[y, x][:3])  # noqa: E731
        got = {"tl": px(h // 4, w // 4), "tr": px(h // 4, 3 * w // 4), "bl": px(3 * h // 4, w // 4),
               "br": px(3 * h // 4, 3 * w // 4)}
        good = all(max(abs(a - b) for a, b in zip(got[k], RGB[k])) < 40 for k in RGB)
        size_ok = (w, h) == (cur[1][2], cur[1][3])
        ok &= good and size_ok
        print(f"{'OK ' if good and size_ok else 'FAIL'} {name:<10} геометрия {geo:<22} монитор {cur[0]} "
              f"кадр {w}x{h}" + ("" if good else f" цвета {got}"))
    src.close()
    root.destroy()
    print("ИТОГ:", "PASS" if ok else "FAIL")
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
