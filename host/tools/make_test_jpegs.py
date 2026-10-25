"""Фаза 3: набор тестовых JPEG под размер дисплея для бенчмарка декодеров на чипе.

Синтетические сцены (без снимков реального экрана), детерминированные:
  ui    — «рабочий стол»: окно, заголовок, мелкий текст, иконки
  photo — плавные градиенты, мягкие формы (как фото)
  video — мелкая текстура и резкие края (тяжёлый кадр)
Для каждой: q = 50/70/85/95, субдискретизация 4:2:0 и 4:4:4, baseline.

Выход: data/jpegbench/jpegs.bin (вшивается в прошивку через board_build.embed_files)
  заголовок: b'JPGS', u16 count, u16 w, u16 h
  записи:    char name[12], u8 quality, u8 subsampling(0=444, 2=420), u32 offset, u32 length, f32 psnr
  затем данные JPEG подряд.

Запуск: host/.venv/Scripts/python host/tools/make_test_jpegs.py [--w 160 --h 128]
"""

import argparse
import io
import math
import pathlib
import struct

import numpy as np
from PIL import Image, ImageDraw, ImageFont

ROOT = pathlib.Path(__file__).resolve().parents[2]
OUT = ROOT / "data" / "jpegbench" / "jpegs.bin"


def scene_ui(w, h):
    img = Image.new("RGB", (w, h), (32, 96, 160))
    d = ImageDraw.Draw(img)
    font = ImageFont.load_default(size=9)
    # панель задач
    d.rectangle([0, h - 12, w, h], fill=(24, 24, 32))
    for i, c in enumerate([(220, 60, 60), (60, 200, 90), (240, 200, 40), (90, 140, 255)]):
        d.rectangle([3 + i * 12, h - 10, 11 + i * 12, h - 2], fill=c)
    d.text((w - 30, h - 11), "12:34", fill=(230, 230, 230), font=font)
    # окно
    x0, y0, x1, y1 = 8, 8, w - 10, h - 20
    d.rectangle([x0, y0, x1, y1], fill=(245, 245, 245), outline=(80, 80, 80))
    d.rectangle([x0, y0, x1, y0 + 11], fill=(50, 70, 120))
    d.text((x0 + 3, y0), "Editor - main.cpp", fill=(255, 255, 255), font=font)
    lines = [
        ("void setup() {", (0, 0, 160)),
        ("  Serial.begin(115200);", (30, 30, 30)),
        ("  tft.init();  // DMA", (0, 120, 0)),
        ("  fps = 30.0f;", (30, 30, 30)),
        ("}", (0, 0, 160)),
        ("// RGB565 160x128", (0, 120, 0)),
        ("int x = 0xF800;", (160, 0, 0)),
    ]
    for i, (t, c) in enumerate(lines):
        d.text((x0 + 4, y0 + 14 + i * 10), t, fill=c, font=font)
    return img


def scene_photo(w, h):
    y, x = np.mgrid[0:h, 0:w].astype(np.float32)
    sky = np.stack([90 + 80 * y / h, 150 + 60 * y / h, 240 - 40 * y / h], -1)
    img = sky.copy()
    # солнце с мягким ореолом
    r = np.hypot(x - w * 0.72, y - h * 0.28)
    glow = np.clip(1 - r / (h * 0.35), 0, 1)[..., None] ** 2
    img = img * (1 - glow) + np.array([255, 230, 150]) * glow
    # холмы
    for k, (amp, base, col) in enumerate([(10, 0.62, (70, 130, 60)), (14, 0.75, (40, 100, 40))]):
        ridge = h * base + amp * np.sin(x / w * math.pi * (2 + k) + k)
        mask = (y > ridge)[..., None]
        shade = (1 - 0.3 * (y - ridge).clip(0) / h)[..., None]
        img = np.where(mask, np.array(col) * shade, img)
    rng = np.random.default_rng(1)
    img = img + rng.normal(0, 3, img.shape)  # лёгкое «зерно»
    return Image.fromarray(np.clip(img, 0, 255).astype(np.uint8))


def scene_video(w, h):
    y, x = np.mgrid[0:h, 0:w].astype(np.float32)
    v = (
        np.sin(x * 0.35) + np.sin(y * 0.27 + x * 0.11) + np.sin(np.hypot(x - w / 2, y - h / 2) * 0.45)
    )
    img = np.stack([128 + 120 * np.sin(v), 128 + 120 * np.sin(v + 2.1), 128 + 120 * np.sin(v + 4.2)], -1)
    im = Image.fromarray(np.clip(img, 0, 255).astype(np.uint8))
    d = ImageDraw.Draw(im)
    for i in range(0, w, 16):  # резкие края: шахматные блоки и тонкие линии
        d.line([(i, 0), (i, h)], fill=(255, 255, 255))
    d.rectangle([w // 4, h // 4, w // 2, h // 2], fill=(0, 0, 0))
    d.text((w // 4 + 3, h // 4 + 3), "LIVE", fill=(255, 255, 0), font=ImageFont.load_default(size=11))
    return im


def psnr(a, b):
    mse = np.mean((np.asarray(a, np.float32) - np.asarray(b, np.float32)) ** 2)
    return 99.0 if mse == 0 else 10 * math.log10(255**2 / mse)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--w", type=int, default=160)
    ap.add_argument("--h", type=int, default=128)
    args = ap.parse_args()

    scenes = {"ui": scene_ui, "photo": scene_photo, "video": scene_video}
    entries, blobs = [], []
    print(f"{'name':<8} {'q':>3} {'ss':>4} {'bytes':>6} {'PSNR':>6}")
    for name, fn in scenes.items():
        src = fn(args.w, args.h)
        for q in (50, 70, 85, 95):
            for ss in (2, 0):
                buf = io.BytesIO()
                src.save(buf, "JPEG", quality=q, subsampling=ss, progressive=False, optimize=False)
                data = buf.getvalue()
                p = psnr(src, Image.open(io.BytesIO(data)).convert("RGB"))
                entries.append((name, q, ss, len(data), p))
                blobs.append(data)
                print(f"{name:<8} {q:>3} {'420' if ss == 2 else '444':>4} {len(data):>6} {p:6.1f}")

    hdr = b"JPGS" + struct.pack("<HHH", len(entries), args.w, args.h)
    rec_size = 12 + 1 + 1 + 4 + 4 + 4
    off = len(hdr) + rec_size * len(entries)
    recs = b""
    for (name, q, ss, n, p), data in zip(entries, blobs):
        recs += struct.pack("<12sBBIIf", name.encode(), q, ss, off, n, p)
        off += n
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_bytes(hdr + recs + b"".join(blobs))
    print(f"-> {OUT.relative_to(ROOT)}: {len(entries)} JPEG, {OUT.stat().st_size} B")


if __name__ == "__main__":
    main()
