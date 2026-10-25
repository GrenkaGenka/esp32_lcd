"""Выбор области мышью: полупрозрачный слой поверх монитора, тянуть прямоугольник.

Пропорции закреплены под дисплей (по умолчанию 5:4 — 160×128), Shift — свободный прямоугольник.
Отпустить кнопку — готово, Esc — отмена, колесо — следующий монитор.
"""

import tkinter as tk

from .screens import list_monitors, set_dpi_aware


def pick_region(monitor, aspect=160 / 128):
    """Возвращает ((left, top, w, h) в координатах стола, номер монитора) или (None, None) — отмена."""
    set_dpi_aware()
    mons = list_monitors()
    idx = [i for i, _ in mons].index(monitor)
    result = {}

    root = tk.Tk()
    root.overrideredirect(True)
    root.attributes("-topmost", True)
    root.attributes("-alpha", 0.35)
    cv = tk.Canvas(root, bg="black", highlightthickness=0, cursor="crosshair")
    cv.pack(fill="both", expand=True)
    state = {"start": None, "rect": None, "mon": None}

    def place(i):
        _, m = mons[i]
        state["mon"] = m
        root.geometry(f"{m['width']}x{m['height']}+{m['left']}+{m['top']}")
        cv.delete("all")
        cv.create_text(m["width"] // 2, 40, fill="white", font=("Segoe UI", 20),
                       text=f"Монитор {mons[i][0]}: тяните рамку · Shift — свободно · колесо — монитор · Esc — отмена")
        state["rect"] = None

    def box(e):
        x0, y0 = state["start"]
        w, h = e.x - x0, e.y - y0
        if not e.state & 0x1 and aspect:  # Shift не нажат — держим пропорции дисплея
            if abs(w) / aspect > abs(h):
                h = (1 if h >= 0 else -1) * abs(w) / aspect
            else:
                w = (1 if w >= 0 else -1) * abs(h) * aspect
        return x0, y0, x0 + int(w), y0 + int(h)

    def down(e):
        state["start"] = (e.x, e.y)

    def move(e):
        if not state["start"]:
            return
        b = box(e)
        if state["rect"]:
            cv.coords(state["rect"], *b)
        else:
            state["rect"] = cv.create_rectangle(*b, outline="#00ff00", width=3, fill="white")
        cv.delete("size")
        cv.create_text(b[2] + 8, b[3] + 8, anchor="nw", fill="white", font=("Segoe UI", 14), tags="size",
                       text=f"{abs(b[2] - b[0])}×{abs(b[3] - b[1])}")

    def up(e):
        if not state["start"]:
            return
        x0, y0, x1, y1 = box(e)
        x0, x1 = sorted((x0, x1))
        y0, y1 = sorted((y0, y1))
        if x1 - x0 >= 8 and y1 - y0 >= 8:
            m = state["mon"]
            result["rect"] = (m["left"] + x0, m["top"] + y0, x1 - x0, y1 - y0)
            result["monitor"] = mons[idx_of(m)][0]
            root.destroy()
        state["start"] = None

    def idx_of(m):
        return [mm for _, mm in mons].index(m)

    def wheel(e):
        nonlocal idx
        idx = (idx + (1 if e.delta < 0 else -1)) % len(mons)
        place(idx)

    cv.bind("<ButtonPress-1>", down)
    cv.bind("<B1-Motion>", move)
    cv.bind("<ButtonRelease-1>", up)
    root.bind("<MouseWheel>", wheel)
    root.bind("<Escape>", lambda e: root.destroy())
    place(idx)
    root.focus_force()
    root.mainloop()
    return result.get("rect"), result.get("monitor")
