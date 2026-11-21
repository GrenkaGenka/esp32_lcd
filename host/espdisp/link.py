"""Связь с устройством: пакеты ESPD, ACK-окно, переподключение.

SerialLink — USB Serial/JTAG (COBS-поток), UdpLink — Wi-Fi (датаграммы, кадр фрагментами).
Общий интерфейс: connect() -> Caps, connected, send_packet(), send_frame(), wait_window(), take_acks(), stats.
"""

import socket
import sys
import threading
import time

import serial

from . import proto


class BaseLink:
    expire_s = 0.5  # ACK старше считаем потерянным (нижняя граница, см. _expire)
    EXPIRE_LAT_K = 2.5  # и не раньше, чем через 2.5 × средней задержки ACK
    # Канал без перестановок (UART): плата отвечает на кадры по порядку, поэтому ACK кадра X означает, что более
    # старые кадры, чей ACK не пришёл, потеряны — слот окна освобождаем сразу, не ждём тайм-аута
    ordered = False

    def __init__(self):
        self.caps = None
        self.stats = None
        self.stats_t = 0.0
        self.diag = None  # последний Diag (только USB)
        self.diag_t = 0.0
        # Накопительные счётчики потерь кадров (для строки статистики хоста; take_counters() отдаёт приращение)
        self.cnt = dict(expired=0, lost_order=0, nack=0, nack_unmatched=0)
        self._cnt_prev = dict(self.cnt)
        self.inflight = {}  # frame_id -> время отправки
        self.acks = []  # (Ack, задержка от отправки, с; время прихода perf_counter)
        self._lat = None  # средняя задержка ACK, с (EWMA) — для порога «ACK потерян»
        self.pongs = []
        self.bad = 0  # битых входящих пакетов
        self._lock = threading.Lock()
        self._caps_evt = threading.Event()
        self.wifi = None  # последний WifiStatus
        self._wifi_evt = threading.Event()
        self._scan = []
        self._scan_evt = threading.Event()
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

    # ---- Wi-Fi платы (только по USB) ----

    def wifi_status(self, timeout=2.0):
        self._wifi_evt.clear()
        self.send_packet(proto.WIFI_GET)
        if not self._wifi_evt.wait(timeout):
            raise TimeoutError("нет ответа WIFI_STATUS (прошивка старше 0.3?)")
        return self.wifi

    def wifi_set(self, ssid, password="", forget=False, timeout=2.0):
        """Сохранить сеть в NVS платы и подключиться (forget — стереть). Возвращает статус сразу после команды."""
        payload = proto.wifi_set_payload(ssid, password, forget)
        self._wifi_evt.clear()
        self.send_packet(proto.WIFI_SET, payload)
        if not self._wifi_evt.wait(timeout):
            raise TimeoutError("нет ответа на WIFI_SET")
        return self.wifi

    def wifi_ctl(self, start, timeout=2.0):
        """Включить (start=True) или выключить радио платы. По USB плата сама выключает Wi-Fi на HELLO;
        START возвращает его до следующего HELLO."""
        self._wifi_evt.clear()
        self.send_packet(proto.WIFI_SET, proto.wifi_set_payload("", flags=proto.WIFI_START if start else proto.WIFI_STOP))
        if not self._wifi_evt.wait(timeout):
            raise TimeoutError("нет ответа на WIFI_SET")
        return self.wifi

    def wifi_scan(self, timeout=15.0):
        self._scan, self._scan_evt = [], threading.Event()
        self.send_packet(proto.WIFI_SCAN)
        if not self._scan_evt.wait(timeout):
            raise TimeoutError("поиск сетей не завершился")
        return sorted(self._scan, key=lambda r: -r.rssi)

    def _safe_handle(self, pkt):
        # Пакет с верным CRC, но неожиданным содержимым (другая версия прошивки, мусор после перезагрузки)
        # не должен ронять поток чтения — иначе связь «молча» умирает
        try:
            self._handle(pkt)
        except Exception as e:
            self.bad += 1
            print(f"[link] пропущен пакет типа {pkt.type} ({len(pkt.payload)} Б): {e!r}", file=sys.stderr)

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
                if t and ack.status == proto.ACK_OK:
                    self._lat = now - t if self._lat is None else 0.9 * self._lat + 0.1 * (now - t)
                if ack.status == proto.ACK_RX_ERROR:
                    # Плата получила битый пакет: слот освобождаем сразу. Заголовок битого не разобрать
                    # (0xFFFF) — по порядку канала это самый старый кадр в полёте
                    if t is not None:
                        self.cnt["nack"] += 1
                    elif ack.frame_id == proto.ACK_UNKNOWN_ID and self.inflight:
                        del self.inflight[min(self.inflight, key=self.inflight.get)]
                        self.cnt["nack_unmatched"] += 1
                elif self.ordered and t is not None and ack.status in (proto.ACK_OK, proto.ACK_DECODE_ERROR):
                    # ACK_DROPPED шлётся при вытеснении, мимо очереди показа — порядка не нарушает только OK/ошибка декода
                    old = [f for f, ts in self.inflight.items() if ts < t]
                    for f in old:
                        del self.inflight[f]
                    self.cnt["lost_order"] += len(old)
        elif pkt.type == proto.STATS:
            self.stats = proto.parse_stats(pkt)
            self.stats_t = time.perf_counter()
        elif pkt.type == proto.DIAG:
            self.diag = proto.parse_diag(pkt)
            self.diag_t = time.perf_counter()
        elif pkt.type == proto.WIFI_STATUS:
            self.wifi = proto.parse_wifi_status(pkt)
            self._wifi_evt.set()
        elif pkt.type == proto.WIFI_SCAN_RESULT:
            r = proto.parse_scan_result(pkt)
            if not r.flags & proto.SCAN_EMPTY:
                self._scan.append(r)
            if r.flags & proto.SCAN_LAST:
                self._scan_evt.set()
        elif pkt.type == proto.PONG:
            with self._lock:
                self.pongs.append((pkt.payload, time.perf_counter()))

    def wait_window(self, window):
        """Ждать, пока «в полёте» меньше window кадров; ACK старше expire_s считаем потерянным."""
        while self._alive:
            now = time.perf_counter()
            with self._lock:
                expire = self._expire()
                for fid in [f for f, t in self.inflight.items() if now - t > expire]:
                    del self.inflight[fid]
                    self.cnt["expired"] += 1
                if len(self.inflight) < window:
                    return True
            time.sleep(0.0005)
        return False

    def _expire(self):
        """Порог «ACK потерян». Медленной плате (ESP32 + 480x320: ACK ~200 мс) фиксированных 250 мс мало:
        хост досылал кадры, которые плата не успевала принять, — лавина сбросов и потерь UDP."""
        return max(self.expire_s, self.EXPIRE_LAT_K * self._lat) if self._lat else self.expire_s

    def _mark_sent(self, frame_id):
        with self._lock:
            self.inflight[frame_id & 0xFFFF] = time.perf_counter()

    def take_acks(self):
        with self._lock:
            a, self.acks = self.acks, []
        return a

    def take_counters(self):
        """Приращение счётчиков потерь с прошлого вызова: expired — ACK не пришёл за порог (слот освобождён по
        тайм-ауту), lost_order — старше полученного ACK (канал по порядку), nack — плата сообщила о битом пакете."""
        with self._lock:
            cur = dict(self.cnt)
        d = {k: cur[k] - self._cnt_prev[k] for k in cur}
        self._cnt_prev = cur
        return d


class SerialLink(BaseLink):
    ordered = True
    # По проводу задержка ACK — десятки миллисекунд (кадр ~100 мс), а потеря — редкость: ждать 0.5 с незачем
    expire_s = 0.35
    EXPIRE_LAT_K = 2.0

    def __init__(self, port, baud=proto.SERIAL_BAUD):
        super().__init__()
        self.port = port
        self.baud = baud
        self.name = port
        self.ser = None
        self.parser = proto.StreamParser()

    def connect(self, timeout=5.0):
        s = serial.Serial()
        s.port, s.baudrate, s.timeout, s.write_timeout = self.port, self.baud, 0.05, 2
        s.dtr = False  # линии управляют сбросом чипа (USB Serial/JTAG и автосброс DevKit на CP2102) — не трогать
        s.rts = False
        s.open()
        self.ser = s
        self.parser = proto.StreamParser()
        return self._start(timeout)

    def close(self):
        self._alive = False
        # дать потоку чтения выйти из read() (таймаут 50 мс) до закрытия порта — иначе он падает
        # на закрытом порту, и при выходе программы печатается обрывок «Exception in thread»
        t = self._thread
        if t and t.is_alive() and t is not threading.current_thread():
            t.join(0.5)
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

    def send_frame(self, frame_id, payload, w, h, enc, x=0, y=0, flags=0):
        pkt = proto.build(proto.FRAME, payload, frame_id, x, y, w, h, enc, flags)
        self._mark_sent(frame_id)
        self.send(pkt)
        return len(pkt)

    def _reader(self):
        try:
            while self._alive:
                data = self.ser.read(self.ser.in_waiting or 1)
                if data:
                    for pkt in self.parser.feed(data):
                        self._safe_handle(pkt)
                    self.bad += self.parser.bad
                    self.parser.bad = 0
        except (serial.SerialException, OSError, TypeError):
            pass
        self._alive = False


Device = SerialLink  # прежнее имя (proto_selftest)


def _pause(s):
    """Пауза с точностью ~0.1 мс: sleep на основную часть, остаток — ожиданием (sleep на Windows ~1 мс)."""
    end = time.perf_counter() + s
    if s > 0.0015:
        time.sleep(s - 0.0015)
    while time.perf_counter() < end:
        pass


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

    def send_frame(self, frame_id, payload, w, h, enc, x=0, y=0, flags=0):
        frags = proto.build_udp_frame(payload, frame_id, x, y, w, h, enc, flags)
        pace = self.caps.udp_pace if self.caps else 0
        group, gap = pace & 0x0F, (pace >> 4) / 1000  # темп, который просит плата (CAPS.udp_pace)
        self._mark_sent(frame_id)
        for i, f in enumerate(frags):
            if group and i and i % group == 0:
                _pause(gap)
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
            self._safe_handle(pkt)
        self._alive = False


def _local_ipv4():
    ips = set()
    try:
        ips.update(i[4][0] for i in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET))
    except OSError:
        pass
    try:  # интерфейс маршрута по умолчанию (UDP connect пакетов не шлёт)
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.connect(("192.0.2.1", 9))
        ips.add(s.getsockname()[0])
        s.close()
    except OSError:
        pass
    return sorted(ip for ip in ips if not ip.startswith("127."))


def discover(timeout=1.2):
    """Платы в локальной сети: широковещательный HELLO с каждого интерфейса, ответ — CAPS.
    Возвращает [(ip, Caps)]. Пара к discover() в espdisp-web/start_web.py."""
    hello, socks = proto.build_raw(proto.HELLO), []
    for ip in _local_ipv4() or ["0.0.0.0"]:
        try:
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
            s.bind((ip, 0))  # Windows шлёт 255.255.255.255 только в один интерфейс — шлём с каждого
            for d in ["255.255.255.255"] + ([ip.rsplit(".", 1)[0] + ".255"] if ip != "0.0.0.0" else []):
                try:
                    s.sendto(hello, (d, proto.UDP_PORT))
                except OSError:
                    pass
            s.settimeout(0.05)
            socks.append(s)
        except OSError:
            continue
    found, end = {}, time.time() + timeout
    while time.time() < end:
        for s in socks:
            try:
                data, (ip, _p) = s.recvfrom(2048)
            except (socket.timeout, OSError):
                continue
            pkt = proto.parse(data)
            if pkt and pkt.type == proto.CAPS:
                found[ip] = proto.parse_caps(pkt)
    for s in socks:
        s.close()
    return sorted(found.items())


def open_link(port=None, host=None, baud=proto.SERIAL_BAUD):
    if host == "auto":
        devs = discover()
        if not devs:
            raise SystemExit("[host] плат в сети не найдено (та же сеть? Wi-Fi задан? — python -m espdisp.wifi)")
        host = devs[0][0]
        print(f"[host] найдена плата {host}: {devs[0][1].firmware}" + (f" (ещё {len(devs) - 1})" if len(devs) > 1 else ""))
    if host:
        return UdpLink(host)
    return SerialLink(port, baud)
