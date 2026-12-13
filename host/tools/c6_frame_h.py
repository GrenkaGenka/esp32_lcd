"""Кадр, снятый со страницы, -> src/tft35c6test/frame_jpg.h для тестовой прошивки tft35c6test (jshow, jcmp, jdump).

Снять кадр: на странице espdisp-web, когда на экране платы виден дефект, остановить трансляцию и в консоли DevTools
вызвать espdSaveFrame() — скачается espd_x0_y0_320x213_e1_f3.jpg (место на экране, размер, кодировка, флаги FRAME).
Место и флаги берутся из имени файла; без них — --x --y --flags. Подробности — docs/c6_pixel_accuracy.md, раздел 8.

  python host/tools/c6_frame_h.py espd_x0_y0_320x213_e1_f3.jpg
  python host/tools/c6_frame_h.py кадр.jpg --flags 3          # 320x213, растянуть платой x1.5
  python host/tools/c6_frame_h.py кадр.jpg --row 100 --x0 200 --n 24   # ещё и значения строки по декоду Pillow

--row печатает R G B строки после декода libjpeg-turbo (Pillow): для сверки с jdump на плате (JPEGDEC). Сглаживание
цвета при 4:2:0 у них разное (у libjpeg — «fancy upsampling»), поэтому цифры у края могут немного расходиться.
"""
import argparse
import pathlib
import re
import struct
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
OUT = ROOT / "src" / "tft35c6test" / "frame_jpg.h"
NAME_RE = re.compile(r"x(\d+)_y(\d+)_(\d+)x(\d+)_e(\d+)_f(\d+)")


def jpeg_info(data):
    """(ширина, высота, выборка цвета 'HxV' по компонентам) из маркера SOF."""
    if data[:2] != b"\xff\xd8":
        raise ValueError("не JPEG (нет SOI)")
    i = 2
    while i + 4 <= len(data):
        if data[i] != 0xFF:
            raise ValueError(f"битый маркер на {i}")
        m = data[i + 1]
        seg = struct.unpack(">H", data[i + 2:i + 4])[0]
        if m in (0xC0, 0xC1, 0xC2):
            h, w, n = struct.unpack(">HHB", data[i + 5:i + 10])
            comps = [data[i + 10 + 3 * k + 1] for k in range(n)]
            return w, h, " ".join(f"{c >> 4}x{c & 15}" for c in comps), m == 0xC2
        i += 2 + seg
    raise ValueError("нет SOF")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("jpeg", type=pathlib.Path)
    ap.add_argument("--x", type=int, help="место на экране, px (по умолчанию из имени файла, иначе 0)")
    ap.add_argument("--y", type=int)
    ap.add_argument("--flags", type=int, help="FRAME.flags: 0 — 1:1, 3 — x1.5 (по умолчанию из имени файла)")
    ap.add_argument("-o", "--out", type=pathlib.Path, default=OUT)
    ap.add_argument("--row", type=int, help="строка кадра: напечатать значения по декоду Pillow")
    ap.add_argument("--x0", type=int, default=0)
    ap.add_argument("--n", type=int, default=32)
    a = ap.parse_args()

    data = a.jpeg.read_bytes()
    w, h, sampling, progressive = jpeg_info(data)
    if progressive:
        sys.exit("progressive JPEG: JPEGDEC его не декодирует как кадр espdisp")
    m = NAME_RE.search(a.jpeg.name)
    x, y, flags = (int(m[1]), int(m[2]), int(m[6])) if m else (0, 0, 0)
    if m and (int(m[3]), int(m[4])) != (w, h):
        print(f"внимание: в имени {m[3]}x{m[4]}, в JPEG {w}x{h} — беру из JPEG")
    if m and int(m[5]) != 1:
        sys.exit(f"кодировка {m[5]}: нужен JPEG (e1)")
    x = a.x if a.x is not None else x
    y = a.y if a.y is not None else y
    flags = a.flags if a.flags is not None else flags

    rows = [", ".join(f"0x{b:02X}" for b in data[i:i + 16]) for i in range(0, len(data), 16)]
    a.out.write_text(
        "// Создан host/tools/c6_frame_h.py из " + a.jpeg.name + " — не править руками\n"
        "// Кадр со страницы для jshow / jcmp / jdump (docs/c6_pixel_accuracy.md, раздел 8)\n"
        "#pragma once\n#include <stdint.h>\n\n"
        f'static const char FRAME_NAME[] = "{a.jpeg.name}";\n'
        f"static constexpr int FRAME_W = {w}, FRAME_H = {h}, FRAME_X = {x}, FRAME_Y = {y}, FRAME_FLAGS = {flags};\n"
        f'static const char FRAME_SAMPLING[] = "{sampling}";  // выборка Y Cb Cr\n'
        f"static constexpr uint32_t FRAME_JPG_LEN = {len(data)};\n"
        "alignas(4) static const uint8_t FRAME_JPG[] = {\n    " + ",\n    ".join(rows) + "\n};\n",
        encoding="utf-8", newline="\n")
    print(f"{a.out}: {a.jpeg.name} {w}x{h} в ({x}, {y}), flags {flags}, выборка {sampling}, {len(data)} Б")

    if a.row is not None:
        from PIL import Image
        import io
        img = Image.open(io.BytesIO(data)).convert("RGB")
        print(f"Pillow, строка {a.row}:  x: R G B")
        for xx in range(a.x0, min(w, a.x0 + a.n)):
            r, g, b = img.getpixel((xx, a.row))
            print(f"  {xx:4d}: {r:3d} {g:3d} {b:3d}")


if __name__ == "__main__":
    main()
