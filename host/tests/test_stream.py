"""Кодирование кадра: один JPEG и два (ENC_JPEG_SPLIT, верх и низ для двух ядер платы)."""

import io
import struct
import unittest

from PIL import Image

from espdisp import proto
from espdisp.stream import encode, split_row


def _gradient(w, h):
    img = Image.new("RGB", (w, h))
    img.putdata([(x * 255 // w, y * 255 // h, 128) for y in range(h) for x in range(w)])
    return img


class SplitTest(unittest.TestCase):
    def test_split_row_mcu_aligned(self):
        self.assertEqual(split_row(320), 192)
        self.assertEqual(split_row(160), 96)
        self.assertEqual(split_row(80), 48)
        self.assertEqual(split_row(20), 0)

    def test_split_payload(self):
        img = _gradient(480, 320)
        payload, enc = encode(img, "jpeg", 50, 2, split=True)
        self.assertEqual(enc, proto.ENC_JPEG_SPLIT)
        (len_a,) = struct.unpack_from("<I", payload)
        a = Image.open(io.BytesIO(payload[4 : 4 + len_a]))
        b = Image.open(io.BytesIO(payload[4 + len_a :]))
        self.assertEqual(a.size, (480, 192))
        self.assertEqual(b.size, (480, 128))

    def test_no_split_when_too_low(self):
        payload, enc = encode(_gradient(120, 20), "jpeg", 50, 2, split=True)
        self.assertEqual(enc, proto.ENC_JPEG)
        self.assertEqual(Image.open(io.BytesIO(payload)).size, (120, 20))

    def test_single(self):
        payload, enc = encode(_gradient(480, 320), "jpeg", 50, 2)
        self.assertEqual(enc, proto.ENC_JPEG)
        self.assertEqual(Image.open(io.BytesIO(payload)).size, (480, 320))


if __name__ == "__main__":
    unittest.main()
