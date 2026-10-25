"""Связь с устройством по последовательному порту (USB Serial/JTAG): пакеты ESPD, ACK-окно, переподключение."""

import threading
import time

import serial

from . import proto


class Device:
    def __init__(self, port):
        self.port = port
        self.ser = None
        self.caps = None
        self.stats = None
        self.parser = proto.StreamParser()
        self.inflight = {}  # frame_id -> время отправки
        self.acks = []  # (Ack, задержка от отправки, с; время прихода perf_counter) — забирает вызывающий
        self.pongs = []
        self._lock = threading.Lock()
        self._caps_evt = threading.Event()
        self._alive = False
        self._thread = None

    # ---------- соединение ----------

    @property
    def connected(self):
        return self._alive

    def connect(self, timeout=5.0):
        """Открыть порт и получить CAPS. Возвращает Caps или бросает TimeoutError/SerialException."""
        s = serial.Serial()
        s.port, s.baudrate, s.timeout, s.write_timeout = self.port, 115200, 0.05, 2
        s.dtr = False  # линии управляют сбросом чипа — не трогать
        s.rts = False
        s.open()
        self.ser = s
        self.parser = proto.StreamParser()
        self.inflight.clear()
        self._caps_evt.clear()
        self._alive = True
        self._thread = threading.Thread(target=self._reader, daemon=True)
        self._thread.start()
        end = time.time() + timeout
        while time.time() < end:
            self.send(proto.build(proto.HELLO))
            if self._caps_evt.wait(0.5):
                return self.caps
        self.close()
        raise TimeoutError("устройство не ответило CAPS")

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

    # ---------- приём ----------

    def _reader(self):
        try:
            while self._alive:
                data = self.ser.read(self.ser.in_waiting or 1)
                if data:
                    for pkt in self.parser.feed(data):
                        self._handle(pkt)
        except (serial.SerialException, OSError, TypeError):
            pass
        self._alive = False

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
        elif pkt.type == proto.PONG:
            with self._lock:
                self.pongs.append((pkt.payload, time.perf_counter()))

    # ---------- кадры ----------

    def wait_window(self, window, expire_s=0.5):
        """Ждать, пока «в полёте» меньше window кадров; ACK старше expire_s считаем потерянным."""
        while self._alive:
            now = time.perf_counter()
            with self._lock:
                for fid in [f for f, t in self.inflight.items() if now - t > expire_s]:
                    del self.inflight[fid]
                if len(self.inflight) < window:
                    return True
            time.sleep(0.0005)
        return False

    def send_frame(self, frame_id, payload, w, h, enc, x=0, y=0):
        pkt = proto.build(proto.FRAME, payload, frame_id, x, y, w, h, enc)
        with self._lock:
            self.inflight[frame_id & 0xFFFF] = time.perf_counter()
        self.send(pkt)
        return len(pkt)

    def take_acks(self):
        with self._lock:
            a, self.acks = self.acks, []
        return a
