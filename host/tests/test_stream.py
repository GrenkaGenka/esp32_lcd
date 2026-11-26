"""Кодирование кадра в JPEG и RAW565."""

import io
import unittest

from PIL import Image

from espdisp import proto
from espdisp.stream import encode


def _gradient(w, h):
    img = Image.new("RGB", (w, h))
    img.putdata([(x * 255 // w, y * 255 // h, 128) for y in range(h) for x in range(w)])
    return img


class EncodeTest(unittest.TestCase):
    def test_jpeg(self):
        payload, enc = encode(_gradient(240, 240), "jpeg", 50, 2)
        self.assertEqual(enc, proto.ENC_JPEG)
        self.assertEqual(Image.open(io.BytesIO(payload)).size, (240, 240))

    def test_raw(self):
        payload, enc = encode(_gradient(240, 240), "raw", 50, 2)
        self.assertEqual(enc, proto.ENC_RAW565)
        self.assertEqual(len(payload), 240 * 240 * 2)


if __name__ == "__main__":
    unittest.main()
