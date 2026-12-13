"""Протокол ESPD v2 — пара к include/proto.h и espdisp-web/web/espd.js (менять синхронно!).

Пакет = заголовок (24 Б) + payload + CRC32 (zlib, little-endian, по заголовку и payload).
v2: x/y/w/h — 16 бит, len — 32 бита (дисплеи больше 255 px).
На последовательном канале: COBS(пакет) + b"\\x00".
"""

import struct
import zlib
from dataclasses import dataclass

MAGIC = b"ED"
VERSION = 2

HELLO, CAPS, FRAME, ACK, STATS, CONFIG, PING, PONG = range(1, 9)
# Настройка Wi-Fi платы — только по USB
WIFI_SET, WIFI_STATUS, WIFI_GET, WIFI_SCAN, WIFI_SCAN_RESULT = range(9, 14)
DIAG = 14  # плата -> ПК раз в секунду (только по USB): диагностика канала и платы
# флаги WIFI_SET: стереть сеть из NVS / включить радио / выключить радио (без сети в пакете)
WIFI_FORGET, WIFI_START, WIFI_STOP = 1, 2, 4
(WIFI_OFF, WIFI_CONNECTING, WIFI_CONNECTED, WIFI_NO_AP, WIFI_AUTH_FAIL, WIFI_DISCONNECTED,
 WIFI_STOPPED) = range(7)
WIFI_STATE_NAMES = ["сеть не задана", "подключение…", "подключено", "сеть не найдена", "неверный пароль",
                    "связь потеряна, переподключение", "радио выключено"]
WIFI_SOURCE_NAMES = ["нет", "include/secrets.h", "NVS (задана по USB)"]
SCAN_LAST, SCAN_EMPTY = 1, 2
ENC_RAW565, ENC_JPEG = 0, 1
# Два JPEG шириной w (верх и низ): [u32 LE длина верхнего][верхний][нижний]; плата с двумя ядрами декодирует
# их параллельно (прошивка 0.6+, CAPS.enc_mask)
ENC_JPEG_SPLIT = 2
# FRAME.flags, биты 0–1 — s: кадр w×h растягивается платой в 2^s раз (меньше байт и декода; прошивка 0.5+)
FRAME_SCALE_MASK, FRAME_SCALE_MAX = 0x03, 2
# s = 3 — растяжение ×1.5 (480x320 из 320x213), если плата объявила CAPS_SCALE_3_2 в CAPS.enc_mask (бит 7 — не
# кодировка; прошивка 0.7+, ESP32-C6 + шилд 3.5")
FRAME_SCALE_3_2, CAPS_SCALE_3_2 = 3, 0x80
# Плата выводит 555 (зелёный 5 бит, как R и B): RAW565 и точные цвета — на сетке 555 без дизера (бит 6 enc_mask)
CAPS_555 = 0x40


def scaled_src(n, s):
    """Сторона кадра, который ПК шлёт для стороны экрана n при растяжении s (FRAME.flags)."""
    return n * 2 // 3 if s == FRAME_SCALE_3_2 else n >> s
ACK_OK, ACK_DECODE_ERROR, ACK_DROPPED, ACK_RX_ERROR = 0, 1, 2, 3
ACK_UNKNOWN_ID = 0xFFFF  # ACK_RX_ERROR: заголовок битого пакета не разобрать

HDR = struct.Struct("<2sBBHBBHHHHBBHI")  # 24 байта
CAPS_FMT = struct.Struct("<HHBBBBI24s16s")
ACK_FMT = struct.Struct("<HBBI")
STATS_FMT = struct.Struct("<IIIIIIIHH")
DIAG_FMT = struct.Struct("<10IBBBB")
WIFI_SET_FMT = struct.Struct("<B33s65s")
WIFI_STATUS_FMT = struct.Struct("<BBbB4sB3x33s")
WIFI_SCAN_FMT = struct.Struct("<BBBbBB33s")

assert HDR.size == 24
assert DIAG_FMT.size == 44  # = static_assert в proto.h
assert (WIFI_SET_FMT.size, WIFI_STATUS_FMT.size, WIFI_SCAN_FMT.size) == (99, 45, 39)  # = static_assert в proto.h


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
    udp_pace: int = 0  # биты 0–3 — датаграмм подряд, 4–7 — пауза после группы, мс; 0 — без пауз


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
    udp_lost: int = 0


@dataclass
class Diag:
    frames_rx: int  # накопительные — с загрузки платы
    decode_errors: int
    uart_fifo_ovf: int
    uart_ring_full: int
    uart_line_err: int
    nack_sent: int
    ring_peak: int  # за период (с прошлого DIAG)
    rx_proc_peak_us: int
    min_free_heap: int
    largest_block: int
    wifi_state: int
    buf_kb: int  # размер приёмного буфера платы, КБ
    buf_flags: int = 0  # последняя смена размера: 1 — нет памяти, 2 — не дождались, 4 — состоялась
    buf_largest_kb: int = 0  # самый большой свободный блок перед выделением, КБ


@dataclass
class WifiStatus:
    state: int
    source: int
    rssi: int
    channel: int
    ip: str  # "" — нет адреса
    reason: int
    ssid: str

    def describe(self):
        s = f"{WIFI_STATE_NAMES[self.state] if self.state < len(WIFI_STATE_NAMES) else self.state}"
        if self.ssid:
            s += f", сеть «{self.ssid}» ({WIFI_SOURCE_NAMES[self.source] if self.source < 3 else self.source})"
        if self.ip:
            s += f", IP {self.ip}, RSSI {self.rssi} дБм, канал {self.channel}"
        if self.reason and self.state != WIFI_CONNECTED:
            s += f", код {self.reason}"
        return s


@dataclass
class ScanResult:
    index: int
    count: int
    flags: int
    rssi: int
    channel: int
    secure: bool
    ssid: str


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


UDP_PORT = 5005
# Скорость последовательного канала: UART-мост платы (ESP32 + CP2102: ESPD_UART_BAUD в platformio.ini).
# USB Serial/JTAG (C6/C3) её не использует — работает с любой.
SERIAL_BAUD = 1500000
UDP_FRAG = 1400  # payload фрагмента FRAME по UDP (все, кроме последнего)


def build_raw(ptype, payload=b"", frame_id=0, x=0, y=0, w=0, h=0, enc=0, flags=0, frag_idx=0, frag_cnt=1) -> bytes:
    """Пакет без обрамления: hdr + payload + crc (для UDP — одна датаграмма)."""
    hdr = HDR.pack(MAGIC, VERSION, ptype, frame_id & 0xFFFF, frag_idx, frag_cnt, x, y, w, h, enc, flags, 0,
                   len(payload))
    body = hdr + payload
    return body + struct.pack("<I", zlib.crc32(body) & 0xFFFFFFFF)


def build(ptype, payload=b"", frame_id=0, x=0, y=0, w=0, h=0, enc=0, flags=0) -> bytes:
    """Пакет для последовательного канала: COBS(hdr + payload + crc) + 0x00."""
    return cobs_encode(build_raw(ptype, payload, frame_id, x, y, w, h, enc, flags)) + b"\x00"


def build_udp_frame(payload, frame_id, x, y, w, h, enc, flags=0):
    """FRAME, порезанный на датаграммы по UDP_FRAG байт payload."""
    cnt = max(1, -(-len(payload) // UDP_FRAG))
    if cnt > 255:
        raise ValueError("кадр слишком велик для UDP")
    return [
        build_raw(FRAME, payload[i * UDP_FRAG : (i + 1) * UDP_FRAG], frame_id, x, y, w, h, enc, flags, i, cnt)
        for i in range(cnt)
    ]


def parse(raw: bytes):
    """Разобрать декодированный (без COBS) пакет; None — битый."""
    if len(raw) < HDR.size + 4:
        return None
    body, crc = raw[:-4], struct.unpack("<I", raw[-4:])[0]
    if zlib.crc32(body) & 0xFFFFFFFF != crc:
        return None
    magic, ver, ptype, fid, _fi, _fc, x, y, w, h, enc, flags, _res, ln = HDR.unpack(body[: HDR.size])
    if magic != MAGIC or ver != VERSION or HDR.size + ln != len(body):
        return None
    return Packet(ptype, fid, x, y, w, h, enc, flags, body[HDR.size :])


def parse_caps(p: Packet) -> Caps:
    w, h, rot, mask, bufs, pace, maxp, prof, fw = CAPS_FMT.unpack(p.payload[: CAPS_FMT.size])
    return Caps(w, h, rot, mask, bufs, maxp, prof.split(b"\0")[0].decode(), fw.split(b"\0")[0].decode(), pace)


def parse_ack(p: Packet) -> Ack:
    return Ack(*ACK_FMT.unpack(p.payload[: ACK_FMT.size]))


def parse_stats(p: Packet) -> Stats:
    up, shown, drop, crc, frm, rxb, heap, fps, udp_lost = STATS_FMT.unpack(p.payload[: STATS_FMT.size])
    return Stats(up, shown, drop, crc, frm, rxb, heap, fps / 100, udp_lost)


def parse_diag(p: Packet) -> Diag:
    *v, wifi, buf_kb, flags, largest = DIAG_FMT.unpack(p.payload[: DIAG_FMT.size])
    return Diag(*v, wifi, buf_kb, flags, largest)


def _cstr(b: bytes) -> str:
    return b.split(b"\0")[0].decode("utf-8", "replace")


def wifi_set_payload(ssid: str, password: str = "", forget=False, flags=0) -> bytes:
    """flags — WIFI_START / WIFI_STOP: управление радио без сети (ssid пустой)."""
    sb, pb = ssid.encode("utf-8"), password.encode("utf-8")
    if flags:
        return WIFI_SET_FMT.pack(flags, b"", b"")
    if not forget and not 1 <= len(sb) <= 32:
        raise ValueError("имя сети: 1–32 байта UTF-8")
    if len(pb) > 64 or 0 < len(pb) < 8:
        raise ValueError("пароль WPA: 8–64 символа (пустой — открытая сеть)")
    return WIFI_SET_FMT.pack(WIFI_FORGET if forget else 0, sb, pb)


def parse_wifi_status(p: Packet) -> WifiStatus:
    st, src, rssi, ch, ip, reason, ssid = WIFI_STATUS_FMT.unpack(p.payload[: WIFI_STATUS_FMT.size])
    return WifiStatus(st, src, rssi, ch, ".".join(map(str, ip)) if any(ip) else "", reason, _cstr(ssid))


def parse_scan_result(p: Packet) -> ScanResult:
    i, n, fl, rssi, ch, sec, ssid = WIFI_SCAN_FMT.unpack(p.payload[: WIFI_SCAN_FMT.size])
    return ScanResult(i, n, fl, rssi, ch, bool(sec), _cstr(ssid))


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
