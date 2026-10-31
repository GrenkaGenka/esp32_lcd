"""Этап 0 переноса на C6 (docs/c6_migration.md): набор JPEG 480×320 для замера декода на чипе (env:jpegbench480).

Кадры — из тех же источников, что у хоста (host/espdisp/capture.py), и кодируются так же, как в потоке
(stream._jpeg: 4:2:0, baseline, таблицы Хаффмана под кадр):
  test   — тестовая таблица (--source test)
  heavy  — она же с шумом (--source test-heavy): худший случай для декода
  text   — мелкий текст исходников (--source text), кадр без градиента
  textg  — тот же текст + градиент в нижней трети
  screen — снимок основного монитора (mss), если не задан --no-screen
Качество q20/40/60; плюс 240×160 (q40) — кадр для --scale 2.

Выход: data/jpegbench480/jpegs.bin (вшивается через board_build.embed_files; не в git — в нём снимок экрана)
  заголовок: b'JPG2', u16 count
  записи:    char name[12], u16 w, u16 h, u8 quality, u8 subsampling, u32 offset, u32 length, f32 psnr
  затем данные JPEG подряд.

Запуск из host/: .venv/Scripts/python.exe tools/make_bench480.py [--no-screen]
"""

import argparse
import io
import math
import pathlib
import struct
import sys

import numpy as np
from PIL import Image

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "host"))

from espdisp.capture import TestSource, TextScrollSource, fit_frame  # noqa: E402
from espdisp.stream import _jpeg  # noqa: E402

OUT = ROOT / "data" / "jpegbench480" / "jpegs.bin"
W, H = 480, 320


def grab_screen():
    import mss

    from espdisp.screens import set_dpi_aware

    set_dpi_aware()
    with mss.MSS() as s:
        return np.asarray(s.grab(s.monitors[1]))  # BGRA


def psnr(a, b):
    mse = np.mean((np.asarray(a, np.float32) - np.asarray(b, np.float32)) ** 2)
    return 99.0 if mse == 0 else 10 * math.log10(255**2 / mse)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--no-screen", action="store_true", help="без снимка монитора")
    args = ap.parse_args()

    text = TextScrollSource()
    t_plain = text.grab()  # кадр 0: только текст
    text.n = 40
    t_grad = text.grab()  # кадр 40: текст + градиент
    frames = {
        "test": (TestSource().grab(), "RGB"),
        "heavy": (TestSource(heavy=True).grab(), "RGB"),
        "text": (t_plain, "RGB"),
        "textg": (t_grad, "RGB"),
    }
    if not args.no_screen:
        frames["screen"] = (grab_screen(), "BGRA")

    items = []  # (name, img, q)
    for name, (fr, order) in frames.items():
        img = fit_frame(fr, W, H, "fill", order)
        for q in (20, 40, 60):
            items.append((name, img, q))
        items.append((name + "/2", fit_frame(fr, W // 2, H // 2, "fill", order), 40))

    entries, blobs = [], []
    print(f"{'name':<10} {'size':>8} {'q':>3} {'bytes':>6} {'PSNR':>6}")
    for name, img, q in items:
        data = _jpeg(img, q, 2, optimize=True)
        p = psnr(img, Image.open(io.BytesIO(data)).convert("RGB"))
        entries.append((name, img.width, img.height, q, len(data), p))
        blobs.append(data)
        print(f"{name:<10} {img.width:>4}x{img.height:<3} {q:>3} {len(data):>6} {p:6.1f}")

    hdr = b"JPG2" + struct.pack("<H", len(entries))
    rec = struct.Struct("<12sHHBBIIf")
    off = len(hdr) + rec.size * len(entries)
    recs = b""
    for (name, w, h, q, n, p), data in zip(entries, blobs):
        recs += rec.pack(name.encode(), w, h, q, 2, off, n, p)
        off += n
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_bytes(hdr + recs + b"".join(blobs))
    print(f"-> {OUT.relative_to(ROOT)}: {len(entries)} JPEG, {OUT.stat().st_size} B")


if __name__ == "__main__":
    main()
