"""Источники кадров и подготовка под размер дисплея.

Источник отдаёт RGB numpy (H, W, 3) uint8.
  test  — анимированная тестовая таблица (для замеров, не зависит от экрана)
  test-heavy — то же + шум на каждом кадре (плохо сжимается, нагружает канал)
  mss   — захват экрана, Windows/macOS/Linux
  dxcam — DXGI Desktop Duplication, только Windows (быстрее mss)
Что именно захватывать (монитор, область, окно) — screens.Target.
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


class TextScrollSource:
    """Воспроизводимый «экран»: плотный мелкий текст исходников прокручивается по 6 px за кадр, нижняя треть —
    плавный градиент. Содержимое не зависит от того, что на мониторе, а размер JPEG меняется по кадру так же, как
    у настоящего экрана (текст — худший случай для JPEG, градиент — лучший)."""

    order = "RGB"

    def __init__(self, w=960, h=640, step=6):
        self.w, self.h, self.step = w, h, step
        self.n = 0
        self.changed = True
        import pathlib

        root = pathlib.Path(__file__).resolve().parents[2]
        lines = []
        for f in ("src/app/espdisp_main.cpp", "host/espdisp/stream.py", "host/espdisp/link.py"):
            try:
                lines += (root / f).read_text(encoding="utf-8").splitlines()
            except OSError:
                pass
        lines = [ln.replace("	", "    ")[:150] for ln in lines] or ["text"] * 400
        try:
            font = ImageFont.truetype("consola.ttf", 13)
        except OSError:
            font = ImageFont.load_default(size=13)
        lh = 15
        self._tall = Image.new("RGB", (w, lh * len(lines) + h), (255, 255, 255))
        d = ImageDraw.Draw(self._tall)
        for i, ln in enumerate(lines):
            d.text((6, i * lh), ln, fill=(20, 20, 20), font=font)
        # нижняя часть кадра — градиент (ровная картинка), чтобы размер JPEG менялся с прокруткой
        yy, xx = np.mgrid[0 : h // 3, 0:w]
        self._grad = np.stack([xx * 255 // w, yy * 255 // (h // 3), (xx + yy) % 256], -1).astype(np.uint8)
        self._span = max(1, self._tall.height - h)

    def grab(self):
        # Кадры идут по кругу: чередуем «весь текст» и «текст + градиент» по 40 кадров
        y = (self.n * self.step) % self._span
        win = np.asarray(self._tall.crop((0, y, self.w, y + self.h))).copy()
        if (self.n // 40) % 2:
            win[self.h - self._grad.shape[0] :] = self._grad
        self.n += 1
        return win

    def close(self):
        pass


class MssSource:
    """Захват через mss: работает везде, прямоугольник может пересекать мониторы."""

    order = "BGRA"  # отдаём как есть: перевод в RGB — уже после уменьшения (в fit_frame)

    def __init__(self, target):
        import mss

        self.target = target
        self._sct = mss.MSS()
        self._last = None
        self.changed = True

    def grab(self):
        cur = self.target.current()
        if cur is None:  # окно свёрнуто/закрыто — держим последний кадр
            self.changed = False
            return self._last if self._last is not None else _BLANK
        x, y, w, h = cur[1]
        self._last = np.asarray(self._sct.grab({"left": x, "top": y, "width": w, "height": h}))
        self.changed = True
        return self._last

    def close(self):
        self._sct.close()


class DxcamSource:
    """DXGI Desktop Duplication (Windows). Для статичной области захватывается только она;
    для окна — весь его монитор с вырезкой (DXGI не отдаёт кадр, пока экран не менялся,
    а окно при этом могли сдвинуть). Окно переехало на другой монитор — переключаемся на его выход."""

    # BGRA без конвертации в dxcam: перевод в RGB — уже на уменьшенном кадре (в fit_frame)
    order = "BGRA"

    def __init__(self, target):
        import dxcam
        from .screens import list_monitors

        self.target = target
        self._dxcam = dxcam
        self._mons = dict(list_monitors())
        self._outs = _dxcam_outputs(dxcam)
        self._cams = {}
        self._full = {}  # монитор -> последний полный кадр (режим окна)
        self._last = None
        self._last_rect = None
        self.changed = True  # изменился ли кадр с прошлого grab()

    def _cam(self, mi):
        if mi not in self._cams:
            m = self._mons[mi]
            key = (m["left"], m["top"])
            if key not in self._outs:
                raise RuntimeError(f"монитор {mi} не найден среди выходов DXGI: {self._outs}")
            dev, out = self._outs[key]
            self._cams[mi] = self._dxcam.create(device_idx=dev, output_idx=out, output_color="BGRA")
        return self._cams[mi]

    def grab(self):
        cur = self.target.current()
        if cur is None:
            self.changed = False
            return self._last if self._last is not None else _BLANK
        mi, (x, y, w, h) = cur
        m = self._mons[mi]
        # в координаты монитора, с обрезкой по его краям (окно может частично выходить за монитор)
        x0, y0 = max(x - m["left"], 0), max(y - m["top"], 0)
        x1, y1 = min(x - m["left"] + w, m["width"]), min(y - m["top"] + h, m["height"])
        if x1 <= x0 or y1 <= y0:
            self.changed = False
            return self._last if self._last is not None else _BLANK
        cam = self._cam(mi)
        if self.target.static:
            frame = cam.grab(region=(x0, y0, x1, y1))
            self.changed = frame is not None  # None — DXGI: экран не менялся
            while frame is None and self._last is None:
                time.sleep(0.005)
                frame = cam.grab(region=(x0, y0, x1, y1))
            if frame is not None:
                self._last = frame
            return self._last
        full = cam.grab()
        rect = (mi, x0, y0, x1, y1)
        if full is not None:
            self._full[mi] = full
        while mi not in self._full:
            time.sleep(0.005)
            full = cam.grab()
            if full is not None:
                self._full[mi] = full
        self.changed = full is not None or rect != self._last_rect
        self._last_rect = rect
        self._last = self._full[mi][y0:y1, x0:x1]
        return self._last

    def close(self):
        for cam in self._cams.values():
            cam.release()


def _dxcam_outputs(dxcam):
    """(left, top) монитора на рабочем столе -> (device_idx, output_idx) dxcam."""
    fac = dxcam.__dict__["__factory"]
    out = {}
    for di, outs in enumerate(fac.outputs):
        for oi, o in enumerate(outs):
            o.update_desc()
            c = o.desc.DesktopCoordinates
            out[(c.left, c.top)] = (di, oi)
    return out


_BLANK = np.zeros((16, 20, 4), np.uint8)  # BGRA  # пока ничего не захвачено (окно свёрнуто с самого начала)


def open_source(name, target=None):
    if name == "test":
        return TestSource()
    if name == "test-heavy":
        return TestSource(heavy=True)
    if name == "text":
        return TextScrollSource()
    if name == "mss":
        return MssSource(target)
    if name == "dxcam":
        return DxcamSource(target)
    raise ValueError(f"неизвестный источник: {name}")


def _resize(img, w, h):
    # INTER_AREA — усреднение по площади: лучший вариант для сильного уменьшения и в разы быстрее Pillow.
    # У OpenCV быстрый путь только для целого коэффициента; при дробном (2560→218) — в 2+ раза дольше.
    # Поэтому сначала целое уменьшение в k раз (источник обрезаем до кратного k), затем точное с малого.
    sh, sw = img.shape[:2]
    k = min(sw // w, sh // h)
    if k >= 2 and (sw % w or sh % h or sw // w != sh // h):
        img = img[: sh - sh % k, : sw - sw % k]
        img = cv2.resize(img, (sw // k, sh // k), interpolation=cv2.INTER_AREA)
    if img.shape[1] == w and img.shape[0] == h:
        return img
    return cv2.resize(img, (w, h), interpolation=cv2.INTER_AREA)


def fit_frame(frame, w, h, mode="fit", order="RGB"):
    """Привести кадр к w×h. Режимы:
      fit — вписать целиком с чёрными полями; fill — заполнить экран, лишнее обрезать по краям;
      stretch — растянуть без сохранения пропорций.
    order — порядок каналов источника ("RGB" или "BGRA"). Возвращает PIL.Image RGB."""
    sh, sw = frame.shape[:2]
    if mode == "fill":
        # обрезать источник до пропорций дисплея ещё до масштаба — не уменьшать то, что выкинем
        if sw * h > sh * w:
            cw, ch = max(1, round(sh * w / h)), sh
        else:
            cw, ch = sw, max(1, round(sw * h / w))
        left, top = (sw - cw) // 2, (sh - ch) // 2
        small = _resize(frame[top : top + ch, left : left + cw], w, h)
        nw, nh = w, h
    else:
        if mode == "stretch":
            nw, nh = w, h
        else:
            scale = min(w / sw, h / sh)
            nw, nh = max(1, round(sw * scale)), max(1, round(sh * scale))
        small = _resize(frame, nw, nh)
    if order == "BGRA":
        small = cv2.cvtColor(small, cv2.COLOR_BGRA2RGB)
    if (nw, nh) == (w, h):
        return Image.fromarray(np.ascontiguousarray(small))
    out = np.zeros((h, w, 3), np.uint8)  # fit: источник меньше экрана — поля
    ox, oy = (w - nw) // 2, (h - nh) // 2
    out[oy : oy + nh, ox : ox + nw] = small
    return Image.fromarray(out)


def to_rgb565_be(img) -> bytes:
    a = np.asarray(img, dtype=np.uint16)
    v = ((a[..., 0] >> 3) << 11) | ((a[..., 1] >> 2) << 5) | (a[..., 2] >> 3)
    return v.astype(">u2").tobytes()
