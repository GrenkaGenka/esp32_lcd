"""Юнит-тесты подготовки кадра (режимы масштаба) и вырезки областей."""

import sys
import types
import unittest
from unittest import mock

import numpy as np

from espdisp.capture import fit_frame
from espdisp import screens
from espdisp.screens import _sub


def frame(w, h):
    # левая половина красная, правая синяя; по центру зелёный пиксель
    a = np.zeros((h, w, 3), np.uint8)
    a[:, : w // 2] = (255, 0, 0)
    a[:, w // 2 :] = (0, 0, 255)
    a[h // 2, w // 2] = (0, 255, 0)
    return a


class FitTest(unittest.TestCase):
    def test_sizes(self):
        for mode in ("fit", "fill", "crop", "stretch"):
            for sw, sh in ((2560, 1600), (100, 300), (160, 128), (50, 40)):
                img = fit_frame(frame(sw, sh), 160, 128, mode)
                self.assertEqual(img.size, (160, 128), (mode, sw, sh))

    def test_fit_pads_tall_source(self):
        a = np.asarray(fit_frame(frame(100, 300), 160, 128, "fit"))
        self.assertEqual(a[64, 0].tolist(), [0, 0, 0])  # поля слева/справа
        self.assertEqual(a[64, 159].tolist(), [0, 0, 0])

    def test_fill_has_no_padding(self):
        a = np.asarray(fit_frame(frame(100, 300), 160, 128, "fill"))
        self.assertEqual(a[64, 0].tolist(), [255, 0, 0])
        self.assertEqual(a[64, 159].tolist(), [0, 0, 255])

    def test_crop_is_pixel_exact(self):
        src = frame(400, 300)
        a = np.asarray(fit_frame(src, 160, 128, "crop"))
        np.testing.assert_array_equal(a, src[86:214, 120:280])
        self.assertEqual(a[64, 80].tolist(), [0, 255, 0])  # центр источника — центр дисплея

    def test_crop_small_source_centered(self):
        a = np.asarray(fit_frame(frame(50, 40), 160, 128, "crop"))
        self.assertEqual(a[0, 0].tolist(), [0, 0, 0])
        self.assertEqual(a[64, 80].tolist(), [0, 255, 0])

    def test_bgra_order(self):
        bgra = np.zeros((128, 160, 4), np.uint8)
        bgra[..., 0] = 255  # синий в BGRA
        a = np.asarray(fit_frame(bgra, 160, 128, "crop", "BGRA"))
        self.assertEqual(a[0, 0].tolist(), [0, 0, 255])


class SubTest(unittest.TestCase):
    def test_offsets_and_clip(self):
        self.assertEqual(_sub((0, -1440, 2560, 1440), (10, 20, 160, 128)), (10, -1420, 160, 128))
        self.assertEqual(_sub((100, 100, 300, 200), (250, 150, 160, 128)), (350, 250, 50, 50))

    def test_outside(self):
        with self.assertRaises(ValueError):
            _sub((0, 0, 100, 100), (100, 0, 10, 10))


def fake_quartz(windows):
    """Подделка pyobjc Quartz: CGWindowListCopyWindowInfo по списку словарей."""
    q = types.SimpleNamespace(kCGWindowListOptionOnScreenOnly=1, kCGWindowListExcludeDesktopElements=16,
                              kCGWindowListOptionIncludingWindow=8)

    def info(option, wid):
        if option == q.kCGWindowListOptionIncludingWindow:
            return [w for w in windows if w["kCGWindowNumber"] == wid]
        return [w for w in windows if w.get("kCGWindowIsOnscreen")]

    q.CGWindowListCopyWindowInfo = info
    return q


class MacWindowsTest(unittest.TestCase):
    """Ветка macOS (Quartz) без Mac: логика выбора и прямоугольника окна."""

    WINDOWS = [
        {"kCGWindowNumber": 7, "kCGWindowLayer": 25, "kCGWindowOwnerName": "Dock", "kCGWindowIsOnscreen": True,
         "kCGWindowBounds": {"X": 0, "Y": 0, "Width": 100, "Height": 10}},
        {"kCGWindowNumber": 42, "kCGWindowLayer": 0, "kCGWindowOwnerName": "VLC", "kCGWindowName": "movie.mkv",
         "kCGWindowIsOnscreen": True, "kCGWindowBounds": {"X": 100.0, "Y": 50.0, "Width": 640.0, "Height": 400.0}},
        {"kCGWindowNumber": 43, "kCGWindowLayer": 0, "kCGWindowOwnerName": "Safari", "kCGWindowIsOnscreen": False,
         "kCGWindowBounds": {"X": 0, "Y": 0, "Width": 800, "Height": 600}},
    ]

    def setUp(self):
        self.p1 = mock.patch.object(screens.sys, "platform", "darwin")
        self.p2 = mock.patch.dict(sys.modules, {"Quartz": fake_quartz(self.WINDOWS)})
        self.p1.start()
        self.p2.start()

    def tearDown(self):
        self.p2.stop()
        self.p1.stop()

    def test_list_skips_non_app_layers(self):
        self.assertEqual(screens.list_windows(), [(42, "movie.mkv", "VLC")])

    def test_find_and_rect(self):
        self.assertEqual(screens.find_window("vlc"), 42)
        self.assertEqual(screens.find_window("0x2a"), 42)
        self.assertEqual(screens.window_rect(42), (100, 50, 640, 400))
        self.assertIsNone(screens.window_rect(43))  # свёрнуто
        self.assertIsNone(screens.window_rect(99))  # закрыто
        self.assertFalse(screens.window_exists(99))
        self.assertEqual(screens.window_title(42), "movie.mkv")


if __name__ == "__main__":
    unittest.main()
