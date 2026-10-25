"""Источники кадров и подготовка под размер дисплея.

Источник отдаёт RGB numpy (H, W, 3) uint8.
  test  — анимированная тестовая таблица (для замеров, не зависит от экрана)
  test-heavy — то же + шум на каждом кадре (плохо сжимается, нагружает канал)
  mss   — захват экрана, Windows/macOS/Linux
  dxcam — DXGI Desktop Duplication, только Windows (быстрее mss)
"""

import time

import cv2
import numpy as np
from PIL import Image, ImageDraw, ImageFont


class TestSource:
    """Движущаяся полоса, счётчик кадров и миллисекундные часы — видно рывки и задержку."""

    order = "RGB"

    def __init__(self, w=640, h=512, heavy=False):
        self.w, self.h = w, h
        self.n = 0
        self.heavy = heavy  # шум на каждом кадре: JPEG почти не сжимается — проверка адаптации качества
        self._rng = np.random.default_rng(0)
        y, x = np.mgrid[0:h, 0:w]
        self._bg = np.stack([x * 255 // w, y * 255 // h, np.full_like(x, 128)], -1).astype(np.uint8)
        self._font = ImageFont.load_default(size=h // 6)

    def grab(self):
        bg = self._bg.copy()
        if self.heavy:
            bg ^= self._rng.integers(0, 256, bg.shape, dtype=np.uint8) & 0xF8
        img = Image.fromarray(bg)
        d = ImageDraw.Draw(img)
        bx = (self.n * 8) % self.w
        d.rectangle([bx, 0, bx + self.w // 16, self.h], fill=(255, 255, 0))
        d.text((10, self.h // 3), f"#{self.n}", fill=(255, 255, 255), font=self._font)
        d.text((10, self.h // 3 * 2), f"{int(time.time() * 1000) % 100000:05d}", fill=(0, 0, 0), font=self._font)
        self.n += 1
        return np.asarray(img)

    def close(self):
        pass


class MssSource:
    def __init__(self, monitor=1, region=None):
        import mss

        self._sct = mss.MSS()
        mon = self._sct.monitors[monitor]
        if region:
            x, y, w, h = region
            mon = {"left": mon["left"] + x, "top": mon["top"] + y, "width": w, "height": h}
        self._mon = mon

    order = "BGRA"  # отдаём как есть: перевод в RGB — уже после уменьшения (в fit_frame)

    def grab(self):
        return np.asarray(self._sct.grab(self._mon))

    def close(self):
        self._sct.close()


class DxcamSource:
    # BGRA без конвертации в dxcam: перевод в RGB — уже на уменьшенном кадре (в fit_frame)
    order = "BGRA"

    def __init__(self, monitor=0, region=None):
        import dxcam

        self._cam = dxcam.create(output_idx=monitor, output_color="BGRA")
        self._region = None
        if region:
            x, y, w, h = region
            self._region = (x, y, x + w, y + h)
        self._last = None
        self.changed = True  # изменился ли экран с прошлого grab()

    def grab(self):
        frame = self._cam.grab(region=self._region)
        self.changed = frame is not None  # None — DXGI: экран не менялся
        if frame is not None:
            self._last = frame
        while self._last is None:
            time.sleep(0.005)
            self._last = self._cam.grab(region=self._region)
            self.changed = True
        return self._last

    def close(self):
        self._cam.release()


def open_source(name, monitor=None, region=None):
    if name == "test":
        return TestSource()
    if name == "test-heavy":
        return TestSource(heavy=True)
    if name == "mss":
        return MssSource(monitor if monitor is not None else 1, region)
    if name == "dxcam":
        return DxcamSource(monitor if monitor is not None else 0, region)
    raise ValueError(f"неизвестный источник: {name}")


def _resize(rgb, w, h):
    # INTER_AREA — усреднение по площади: лучший вариант для сильного уменьшения и в разы быстрее Pillow
    return cv2.resize(rgb, (w, h), interpolation=cv2.INTER_AREA)


def fit_frame(frame, w, h, mode="fit", order="RGB"):
    """Привести кадр к w×h: fit — вписать с полями, fill — заполнить с обрезкой, stretch — растянуть.
    order — порядок каналов источника ("RGB" или "BGRA"). Возвращает PIL.Image RGB."""
    sh, sw = frame.shape[:2]
    if mode == "stretch":
        nw, nh = w, h
    else:
        scale = min(w / sw, h / sh) if mode == "fit" else max(w / sw, h / sh)
        nw, nh = max(1, round(sw * scale)), max(1, round(sh * scale))
    small = _resize(frame, nw, nh)
    if order == "BGRA":
        small = cv2.cvtColor(small, cv2.COLOR_BGRA2RGB)
    if mode == "stretch":
        return Image.fromarray(small)
    if mode == "fill":
        left, top = (nw - w) // 2, (nh - h) // 2
        return Image.fromarray(np.ascontiguousarray(small[top : top + h, left : left + w]))
    out = np.zeros((h, w, 3), np.uint8)
    ox, oy = (w - nw) // 2, (h - nh) // 2
    out[oy : oy + nh, ox : ox + nw] = small
    return Image.fromarray(out)


def to_rgb565_be(img) -> bytes:
    a = np.asarray(img, dtype=np.uint16)
    v = ((a[..., 0] >> 3) << 11) | ((a[..., 1] >> 2) << 5) | (a[..., 2] >> 3)
    return v.astype(">u2").tobytes()
