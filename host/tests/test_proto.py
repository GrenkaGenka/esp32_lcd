"""Юнит-тесты host-части протокола ESPD (запуск из папки host: python -m unittest discover tests)."""

import os
import random
import struct
import unittest
import zlib

from espdisp import proto


def ref_cobs_encode(data: bytes) -> bytes:
    """Эталонный побайтовый COBS-кодер (как cobsEncode в src/proto/cobs.h)."""
    out = bytearray([0])
    code_pos, code = 0, 1
    for b in data:
        if b == 0:
            out[code_pos] = code
            code_pos = len(out)
            out.append(0)
            code = 1
        else:
            out.append(b)
            code += 1
            if code == 0xFF:
                out[code_pos] = code
                code_pos = len(out)
                out.append(0)
                code = 1
    out[code_pos] = code
    return bytes(out)


EDGE_CASES = [
    b"",
    b"\x00",
    b"\x00\x00",
    b"\x01",
    b"\xff" * 253,
    b"\xff" * 254,
    b"\xff" * 255,
    b"\xff" * 254 + b"\x00",
    b"\x00" + b"\x11" * 254 + b"\x00",
    b"\x00" * 1000,
    b"\xff" * 40960,  # белый кадр RGB565
    b"\x00" * 40960,  # чёрный кадр
]


class CobsTest(unittest.TestCase):
    def check(self, data):
        enc = proto.cobs_encode(data)
        self.assertNotIn(0, enc)
        self.assertEqual(enc, ref_cobs_encode(data), "быстрый кодер расходится с эталоном")
        self.assertEqual(proto.cobs_decode(enc), data)

    def test_edges(self):
        for d in EDGE_CASES:
            with self.subTest(n=len(d)):
                self.check(d)

    def test_random(self):
        rnd = random.Random(1)
        for _ in range(300):
            n = rnd.randrange(0, 3000)
            zeros = rnd.random()
            d = bytes(0 if rnd.random() < zeros * 0.2 else rnd.randrange(1, 256) for _ in range(n))
            self.check(d)


class PacketTest(unittest.TestCase):
    def test_roundtrip(self):
        payload = os.urandom(160 * 128 * 2)
        wire = proto.build(proto.FRAME, payload, 1234, 0, 0, 160, 128, proto.ENC_RAW565)
        self.assertEqual(wire[-1], 0)
        pkts = list(proto.StreamParser().feed(b"garbage\x00" + wire))
        self.assertEqual(len(pkts), 1)
        p = pkts[0]
        self.assertEqual((p.type, p.frame_id, p.w, p.h, p.enc), (proto.FRAME, 1234, 160, 128, 0))
        self.assertEqual(p.payload, payload)

    def test_large_display(self):
        # v2: координаты и размеры больше 255, payload больше 64 КБ
        payload = os.urandom(70000)
        p = proto.parse(proto.build_raw(proto.FRAME, payload, 7, 300, 200, 480, 320, proto.ENC_JPEG))
        self.assertEqual((p.x, p.y, p.w, p.h), (300, 200, 480, 320))
        self.assertEqual(p.payload, payload)

    def test_crc_detects_corruption(self):
        raw = proto.cobs_decode(proto.build(proto.PING, b"hello")[:-1])
        self.assertIsNotNone(proto.parse(raw))
        bad = bytearray(raw)
        bad[20] ^= 0x01
        self.assertIsNone(proto.parse(bytes(bad)))

    def test_split_feed(self):
        wire = proto.build(proto.PING, b"x" * 50) * 3
        parser = proto.StreamParser()
        got = []
        for i in range(0, len(wire), 7):  # по кусочкам, как из USB
            got += list(parser.feed(wire[i : i + 7]))
        self.assertEqual(len(got), 3)

    def test_udp_fragments(self):
        payload = os.urandom(proto.UDP_FRAG * 3 + 123)
        frags = proto.build_udp_frame(payload, 9, 0, 0, 160, 128, proto.ENC_JPEG)
        self.assertEqual(len(frags), 4)
        out = bytearray(len(payload))
        for i, f in enumerate(frags):
            self.assertLessEqual(len(f), proto.HDR.size + proto.UDP_FRAG + 4)  # без IP-фрагментации
            raw = proto.parse(f)
            self.assertIsNotNone(raw)
            _m, _v, _t, fid, fi, fc, *_ = proto.HDR.unpack(f[: proto.HDR.size])
            self.assertEqual((fid, fi, fc), (9, i, 4))
            if i < 3:
                self.assertEqual(len(raw.payload), proto.UDP_FRAG)
            out[fi * proto.UDP_FRAG : fi * proto.UDP_FRAG + len(raw.payload)] = raw.payload
        self.assertEqual(bytes(out), payload)

    def test_struct_sizes(self):
        # должны совпадать с include/proto.h
        self.assertEqual(proto.HDR.size, 24)
        self.assertEqual(proto.CAPS_FMT.size, 52)
        self.assertEqual(proto.ACK_FMT.size, 8)
        self.assertEqual(proto.STATS_FMT.size, 32)

    def test_crc_matches_zlib(self):
        body = b"\x45\x44\x02\x07" + bytes(20)
        wire = proto.build(proto.PING)
        raw = proto.cobs_decode(wire[:-1])
        self.assertEqual(struct.unpack("<I", raw[-4:])[0], zlib.crc32(raw[:-4]) & 0xFFFFFFFF)
        self.assertEqual(len(body), proto.HDR.size)


class ScaleTest(unittest.TestCase):
    def test_scaled_src(self):
        # ×1.5 — пара пикселей -> 3, непарный последний -> 2 (как outLen в прошивке): кадр должен лечь в экран
        def out_len(n, s):
            return 3 * (n >> 1) + 2 * (n & 1) if s == proto.FRAME_SCALE_3_2 else n << s

        self.assertEqual((proto.scaled_src(480, 3), proto.scaled_src(320, 3)), (320, 213))
        self.assertEqual((out_len(320, 3), out_len(213, 3)), (480, 320))
        for n in range(16, 600):
            self.assertLessEqual(out_len(proto.scaled_src(n, 3), 3), n)
        self.assertEqual([proto.scaled_src(480, s) for s in range(3)], [480, 240, 120])


class WifiProtoTest(unittest.TestCase):
    def test_set_payload(self):
        p = proto.wifi_set_payload("Дом-5G", "secret123")
        self.assertEqual(len(p), 99)
        self.assertEqual(p[0], 0)
        self.assertEqual(p[1:34].split(b"\0")[0].decode(), "Дом-5G")
        self.assertEqual(p[34:].split(b"\0")[0], b"secret123")
        self.assertEqual(proto.wifi_set_payload("", forget=True)[0], proto.WIFI_FORGET)

    def test_set_payload_limits(self):
        with self.assertRaises(ValueError):
            proto.wifi_set_payload("", "password1")  # пустое имя
        with self.assertRaises(ValueError):
            proto.wifi_set_payload("x" * 33, "password1")
        with self.assertRaises(ValueError):
            proto.wifi_set_payload("net", "short")  # WPA: от 8 символов
        self.assertEqual(len(proto.wifi_set_payload("net", "")), 99)  # открытая сеть

    def test_status_parse(self):
        raw = proto.WIFI_STATUS_FMT.pack(proto.WIFI_CONNECTED, 2, -51, 6, bytes([192, 168, 1, 77]), 0, b"Home")
        st = proto.parse_wifi_status(proto.parse(proto.build_raw(proto.WIFI_STATUS, raw)))
        self.assertEqual((st.state, st.source, st.rssi, st.channel, st.ip, st.ssid),
                         (proto.WIFI_CONNECTED, 2, -51, 6, "192.168.1.77", "Home"))
        self.assertIn("192.168.1.77", st.describe())

    def test_scan_parse(self):
        raw = proto.WIFI_SCAN_FMT.pack(2, 3, proto.SCAN_LAST, -70, 11, 1, "Сеть".encode())
        r = proto.parse_scan_result(proto.parse(proto.build_raw(proto.WIFI_SCAN_RESULT, raw)))
        self.assertEqual((r.index, r.count, r.rssi, r.channel, r.secure, r.ssid), (2, 3, -70, 11, True, "Сеть"))


if __name__ == "__main__":
    unittest.main()
