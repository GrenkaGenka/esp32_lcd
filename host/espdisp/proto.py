"""Протокол ESPD v1 — пара к include/proto.h (менять синхронно!).

Пакет = заголовок (16 Б) + payload + CRC32 (zlib, little-endian, по заголовку и payload).
На последовательном канале: COBS(пакет) + b"\\x00".
"""

import struct
import zlib
from dataclasses import dataclass

MAGIC = b"ED"
VERSION = 1

HELLO, CAPS, FRAME, ACK, STATS, CONFIG, PING, PONG = range(1, 9)
ENC_RAW565, ENC_JPEG = 0, 1
ACK_OK, ACK_DECODE_ERROR, ACK_DROPPED = 0, 1, 2

HDR = struct.Struct("<2sBBHBBBBBBBBH")  # 16 байт
CAPS_FMT = struct.Struct("<HHBBBBI24s16s")
ACK_FMT = struct.Struct("<HBBI")
STATS_FMT = struct.Struct("<IIIIIIIHH")

assert HDR.size == 16


@dataclass
class Packet:
    type: int
    frame_id: int
    x: int
    y: int
    w: int
    h: int
    enc: int
    flags: int
    payload: bytes


@dataclass
class Caps:
    width: int
    height: int
    rotation: int
    enc_mask: int
    rx_buffers: int
    max_payload: int
    profile: str
    firmware: str


@dataclass
class Ack:
    frame_id: int
    status: int
    free_bufs: int
    decode_us: int


@dataclass
class Stats:
    uptime_ms: int
    frames_shown: int
    frames_dropped: int
    crc_errors: int
    framing_errors: int
    rx_bytes: int
    free_heap: int
    fps: float


# ---------- COBS ----------


def cobs_encode(data: bytes) -> bytes:
    out = bytearray()
    mv = memoryview(data)
    start = 0
    n = len(data)
    while True:
        z = data.find(b"\x00", start)
        end = n if z < 0 else z
        # блок без нулей [start, end) режется на куски по 254 байта
        pos = start
        while end - pos >= 254:
            out.append(0xFF)
            out += mv[pos : pos + 254]
            pos += 254
        out.append(end - pos + 1)
        out += mv[pos:end]
        if z < 0:
            return bytes(out)
        start = z + 1


def cobs_decode(enc: bytes):
    out = bytearray()
    i, n = 0, len(enc)
    while i < n:
        code = enc[i]
        i += 1
        if code == 0 or i + code - 1 > n:
            return None
        out += enc[i : i + code - 1]
        i += code - 1
        if code < 0xFF and i < n:
            out.append(0)
    return bytes(out)


# ---------- Пакеты ----------


def build(ptype, payload=b"", frame_id=0, x=0, y=0, w=0, h=0, enc=0, flags=0) -> bytes:
    """Готовый к отправке пакет: COBS(hdr + payload + crc) + 0x00."""
    hdr = HDR.pack(MAGIC, VERSION, ptype, frame_id & 0xFFFF, 0, 1, x, y, w, h, enc, flags, len(payload))
    body = hdr + payload
    return cobs_encode(body + struct.pack("<I", zlib.crc32(body) & 0xFFFFFFFF)) + b"\x00"


def parse(raw: bytes):
    """Разобрать декодированный (без COBS) пакет; None — битый."""
    if len(raw) < HDR.size + 4:
        return None
    body, crc = raw[:-4], struct.unpack("<I", raw[-4:])[0]
    if zlib.crc32(body) & 0xFFFFFFFF != crc:
        return None
    magic, ver, ptype, fid, _fi, _fc, x, y, w, h, enc, flags, ln = HDR.unpack(body[: HDR.size])
    if magic != MAGIC or ver != VERSION or HDR.size + ln != len(body):
        return None
    return Packet(ptype, fid, x, y, w, h, enc, flags, body[HDR.size :])


def parse_caps(p: Packet) -> Caps:
    w, h, rot, mask, bufs, _r, maxp, prof, fw = CAPS_FMT.unpack(p.payload[: CAPS_FMT.size])
    return Caps(w, h, rot, mask, bufs, maxp, prof.split(b"\0")[0].decode(), fw.split(b"\0")[0].decode())


def parse_ack(p: Packet) -> Ack:
    return Ack(*ACK_FMT.unpack(p.payload[: ACK_FMT.size]))


def parse_stats(p: Packet) -> Stats:
    up, shown, drop, crc, frm, rxb, heap, fps, _r = STATS_FMT.unpack(p.payload[: STATS_FMT.size])
    return Stats(up, shown, drop, crc, frm, rxb, heap, fps / 100)


class StreamParser:
    """Режет входящий байтовый поток по 0x00 и отдаёт разобранные пакеты."""

    def __init__(self):
        self._buf = bytearray()
        self.bad = 0

    def feed(self, data: bytes):
        self._buf += data
        while True:
            z = self._buf.find(0)
            if z < 0:
                return
            chunk = bytes(self._buf[:z])
            del self._buf[: z + 1]
            if not chunk:
                continue
            raw = cobs_decode(chunk)
            pkt = parse(raw) if raw is not None else None
            if pkt is None:
                self.bad += 1  # мусор: например, лог ESP-IDF в USB-консоли
                continue
            yield pkt
