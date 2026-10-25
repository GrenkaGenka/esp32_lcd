"""Связь с устройством: пакеты ESPD, ACK-окно, переподключение.

SerialLink — USB Serial/JTAG (COBS-поток), UdpLink — Wi-Fi (датаграммы, кадр фрагментами).
Общий интерфейс: connect() -> Caps, connected, send_packet(), send_frame(), wait_window(), take_acks(), stats.
"""

import socket
import threading
import time

import serial

from . import proto


class BaseLink:
    expire_s = 0.5  # ACK старше считаем потерянным

    def __init__(self):
        self.caps = None
        self.stats = None
        self.stats_t = 0.0
        self.inflight = {}  # frame_id -> время отправки
        self.acks = []  # (Ack, задержка от отправки, с; время прихода perf_counter)
        self.pongs = []
        self.bad = 0  # битых входящих пакетов
        self._lock = threading.Lock()
        self._caps_evt = threading.Event()
        self._alive = False
        self._thread = None

    @property
    def connected(self):
        return self._alive

    def _start(self, timeout):
        self.inflight.clear()
        self._caps_evt.clear()
        self._alive = True
        self._thread = threading.Thread(target=self._reader, daemon=True)
        self._thread.start()
        end = time.time() + timeout
        while time.time() < end:
            self.send_packet(proto.HELLO)
            if self._caps_evt.wait(0.5):
                return self.caps
        self.close()
        raise TimeoutError("устройство не ответило CAPS")

    def config_rotation(self, rot, timeout=2.0):
        self._caps_evt.clear()
        self.send_packet(proto.CONFIG, bytes([rot, 0, 0, 0]))
        self._caps_evt.wait(timeout)
        return self.caps

    def _handle(self, pkt):
        if pkt.type == proto.CAPS:
            self.caps = proto.parse_caps(pkt)
            self._caps_evt.set()
        elif pkt.type == proto.ACK:
            ack = proto.parse_ack(pkt)
            now = time.perf_counter()
            with self._lock:
                t = self.inflight.pop(ack.frame_id, None)
                self.acks.append((ack, now - t if t else None, now))
        elif pkt.type == proto.STATS:
            self.stats = proto.parse_stats(pkt)
            self.stats_t = time.perf_counter()
        elif pkt.type == proto.PONG:
            with self._lock:
                self.pongs.append((pkt.payload, time.perf_counter()))

    def wait_window(self, window):
        """Ждать, пока «в полёте» меньше window кадров; ACK старше expire_s считаем потерянным."""
        while self._alive:
            now = time.perf_counter()
            with self._lock:
                for fid in [f for f, t in self.inflight.items() if now - t > self.expire_s]:
                    del self.inflight[fid]
                if len(self.inflight) < window:
                    return True
            time.sleep(0.0005)
        return False

    def _mark_sent(self, frame_id):
        with self._lock:
            self.inflight[frame_id & 0xFFFF] = time.perf_counter()

    def take_acks(self):
        with self._lock:
            a, self.acks = self.acks, []
        return a


class SerialLink(BaseLink):
    def __init__(self, port):
        super().__init__()
        self.port = port
        self.name = port
        self.ser = None
        self.parser = proto.StreamParser()

    def connect(self, timeout=5.0):
        s = serial.Serial()
        s.port, s.baudrate, s.timeout, s.write_timeout = self.port, 115200, 0.05, 2
        s.dtr = False  # линии управляют сбросом чипа — не трогать
        s.rts = False
        s.open()
        self.ser = s
        self.parser = proto.StreamParser()
        return self._start(timeout)

    def close(self):
        self._alive = False
        try:
            if self.ser:
                self.ser.close()
        except Exception:
            pass

    def send(self, data: bytes):
        try:
            self.ser.write(data)
        except (serial.SerialException, OSError):
            self._alive = False
            raise

    def send_packet(self, ptype, payload=b"", frame_id=0):
        self.send(proto.build(ptype, payload, frame_id))

    def send_frame(self, frame_id, payload, w, h, enc, x=0, y=0):
        pkt = proto.build(proto.FRAME, payload, frame_id, x, y, w, h, enc)
        self._mark_sent(frame_id)
        self.send(pkt)
        return len(pkt)

    def _reader(self):
        try:
            while self._alive:
                data = self.ser.read(self.ser.in_waiting or 1)
                if data:
                    for pkt in self.parser.feed(data):
                        self._handle(pkt)
                    self.bad = self.parser.bad
        except (serial.SerialException, OSError, TypeError):
            pass
        self._alive = False


Device = SerialLink  # прежнее имя (proto_selftest)


class UdpLink(BaseLink):
    expire_s = 0.25  # по Wi-Fi потерянный ACK ждать дольше незачем
    silence_s = 3.0  # нет ни STATS, ни ACK — считать связь потерянной и переподключиться

    def __init__(self, host, port=proto.UDP_PORT):
        super().__init__()
        self.host, self.udp_port = host, port
        self.name = f"{host}:{port}"
        self.addr = None
        self.sock = None
        self._last_rx = 0.0

    def connect(self, timeout=5.0):
        ip = socket.gethostbyname(self.host)  # espdisp.local — mDNS резолвит Windows 10+/macOS
        self.addr = (ip, self.udp_port)
        self.name = f"{self.host} ({ip}:{self.udp_port})"
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 1 << 20)
        s.settimeout(0.1)
        self.sock = s
        self._last_rx = time.perf_counter()
        return self._start(timeout)

    def close(self):
        self._alive = False
        try:
            if self.sock:
                self.sock.close()
        except Exception:
            pass

    def _sendto(self, data):
        try:
            self.sock.sendto(data, self.addr)
        except OSError:
            self._alive = False
            raise

    def send_packet(self, ptype, payload=b"", frame_id=0):
        self._sendto(proto.build_raw(ptype, payload, frame_id))

    def send_frame(self, frame_id, payload, w, h, enc, x=0, y=0):
        frags = proto.build_udp_frame(payload, frame_id, x, y, w, h, enc)
        self._mark_sent(frame_id)
        for f in frags:
            self._sendto(f)
        return sum(len(f) for f in frags)

    def _reader(self):
        while self._alive:
            try:
                data, _ = self.sock.recvfrom(2048)
            except socket.timeout:
                if time.perf_counter() - self._last_rx > self.silence_s:
                    self._alive = False  # устройство пропало (перезагрузка, сеть)
                continue
            except OSError:
                break
            pkt = proto.parse(data)
            if pkt is None:
                self.bad += 1
                continue
            self._last_rx = time.perf_counter()
            self._handle(pkt)
        self._alive = False


def open_link(port=None, host=None):
    if host:
        return UdpLink(host)
    return SerialLink(port)
