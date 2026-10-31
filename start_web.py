#!/usr/bin/env python3
"""Запуск браузерной трансляции espdisp: раздаёт страницу на localhost и открывает страницу в браузере по умолчанию (--chromium — в Chrome/Edge).

  python start_web.py                # macOS/Linux: python3 start_web.py; в Windows — двойной щелчок по файлу
  python start_web.py --port 8800 --no-open

Файл самодостаточный: страница (web/index.html, espd.js, encoder.js) вшита внутрь. Нужен только Python 3.8+
(стандартная библиотека), venv, пакеты и папка web/ не нужны. Если рядом лежит web/ (разработка в проекте) —
берётся она; вшитую копию обновляет host/tools/embed_web.py.
Web Serial есть только в Chromium-браузерах (Chrome, Edge) и только на https/localhost; ES-модули страницы
не грузятся с file://, поэтому нужен локальный сервер. Если сервер на этом порту уже запущен — просто открываем страницу.

Wi-Fi: браузер не умеет UDP, поэтому сервер работает мостом — страница шлёт пакеты ESPD по WebSocket (/ws),
сервер пересылает их плате по UDP и возвращает ответы. /api/discover ищет платы в сети (широковещательный HELLO).
Мост принимает подключения только от этой страницы (Origin) и шлёт только на адреса локальной сети.
"""

import argparse
import base64
import hashlib
import http.server
import ipaddress
import json
import os
import pathlib
import select
import shutil
import socket
import struct
import subprocess
import sys
import threading
import time
import urllib.parse
import webbrowser
import zlib

WEB_DIR = pathlib.Path(__file__).resolve().parent / "web"  # если есть — приоритетнее вшитой копии
UDP_PORT = 5005  # = ESPD_UDP_PORT в include/proto.h
HOSTNAME = "espdisp.local"

# ---------- протокол ESPD: ровно столько, сколько нужно для поиска (пара к include/proto.h) ----------

HDR = struct.Struct("<2sBBHBBHHHHBBHI")  # ESPD v2, 24 байта
CAPS_FMT = struct.Struct("<HHBBBBI24s16s")
HELLO_T, CAPS_T, FRAME_T = 1, 2, 3


def build_hello():
    body = HDR.pack(b"ED", 2, HELLO_T, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0)
    return body + struct.pack("<I", zlib.crc32(body) & 0xFFFFFFFF)


def parse_caps(data):
    if len(data) < HDR.size + CAPS_FMT.size + 4:
        return None
    body, crc = data[:-4], struct.unpack("<I", data[-4:])[0]
    if zlib.crc32(body) & 0xFFFFFFFF != crc or body[:2] != b"ED" or body[3] != CAPS_T:
        return None
    w, h, rot, _m, _b, pace, _mp, prof, fw = CAPS_FMT.unpack(body[HDR.size: HDR.size + CAPS_FMT.size])
    cs = lambda b: b.split(b"\0")[0].decode("utf-8", "replace")  # noqa: E731
    return {"width": w, "height": h, "rotation": rot, "profile": cs(prof), "firmware": cs(fw), "udp_pace": pace}


def pause(s):
    """Пауза с точностью ~0.1 мс: sleep на основную часть, остаток — ожиданием (sleep на Windows ~1 мс)."""
    end = time.perf_counter() + s
    if s > 0.0015:
        time.sleep(s - 0.0015)
    while time.perf_counter() < end:
        pass


def is_lan(ip):
    try:
        a = ipaddress.ip_address(ip)
    except ValueError:
        return False
    return a.version == 4 and (a.is_private or a.is_link_local) and not a.is_loopback


def local_ipv4():
    ips = set()
    try:
        for info in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET):
            ips.add(info[4][0])
    except OSError:
        pass
    try:  # адрес интерфейса маршрута по умолчанию (пакеты не уходят — UDP connect только выбирает маршрут)
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.connect(("192.0.2.1", 9))
        ips.add(s.getsockname()[0])
        s.close()
    except OSError:
        pass
    return sorted(ip for ip in ips if is_lan(ip))


def resolve(name, timeout=1.5):
    """gethostbyname с ограничением времени (mDNS-имя может долго не разрешаться)."""
    out = {}

    def work():
        try:
            out.setdefault("ip", socket.gethostbyname(name))
        except OSError:  # имя не разрешается: плата не в сети или её радио выключено (режим USB)
            pass

    t = threading.Thread(target=work, daemon=True)
    t.start()
    t.join(timeout)
    return out.get("ip")


def discover(timeout=1.2):
    """Платы в локальной сети: HELLO на широковещательные адреса каждого интерфейса + espdisp.local.
    Возвращает [{ip, firmware, profile, width, height, rotation, name?}]."""
    hello, socks = build_hello(), []
    targets = ["255.255.255.255"]
    mdns_ip = resolve(HOSTNAME)
    for ip in local_ipv4() or ["0.0.0.0"]:
        try:
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
            s.bind((ip, 0))  # через этот интерфейс (Windows шлёт 255.255.255.255 только в один)
            dsts = targets + ([ip.rsplit(".", 1)[0] + ".255"] if ip != "0.0.0.0" else [])
            if mdns_ip and is_lan(mdns_ip):
                dsts.append(mdns_ip)
            for d in dsts:
                try:
                    s.sendto(hello, (d, UDP_PORT))
                except OSError:
                    pass
            socks.append(s)
        except OSError:
            continue
    found, end = {}, time.time() + timeout
    while socks and time.time() < end:
        r, _, _ = select.select(socks, [], [], max(0.0, end - time.time()))
        for s in r:
            try:
                data, (ip, _p) = s.recvfrom(2048)
            except OSError:
                continue
            caps = parse_caps(data)
            if caps and is_lan(ip):
                found[ip] = {"ip": ip, **caps, **({"name": HOSTNAME} if ip == mdns_ip else {})}
    for s in socks:
        s.close()
    return sorted(found.values(), key=lambda d: d["ip"])


# ---------- WebSocket (RFC 6455, только то, что нужно мосту) ----------

WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


class WsClosed(Exception):
    pass


def ws_read(rfile):
    """Одно сообщение: (opcode, payload). Склеивает продолжения, снимает маску клиента."""
    msg, op0 = b"", None
    while True:
        hdr = rfile.read(2)
        if len(hdr) < 2:
            raise WsClosed
        fin, op = hdr[0] & 0x80, hdr[0] & 0x0F
        n = hdr[1] & 0x7F
        if n == 126:
            n = struct.unpack(">H", rfile.read(2))[0]
        elif n == 127:
            n = struct.unpack(">Q", rfile.read(8))[0]
        mask = rfile.read(4) if hdr[1] & 0x80 else b""
        data = rfile.read(n)
        if len(data) < n:
            raise WsClosed
        if mask:  # XOR целым числом — в разы быстрее побайтового цикла
            k = (mask * (n // 4 + 1))[:n]
            data = (int.from_bytes(data, "little") ^ int.from_bytes(k, "little")).to_bytes(n, "little")
        if op >= 0x8:  # управляющие кадры не фрагментируются и могут идти между частями сообщения
            return op, data
        if op0 is None:
            op0 = op
        msg += data
        if fin:
            return op0, msg


def ws_frame(op, payload=b""):
    n = len(payload)
    if n < 126:
        hdr = struct.pack("!BB", 0x80 | op, n)
    elif n < 65536:
        hdr = struct.pack("!BBH", 0x80 | op, 126, n)
    else:
        hdr = struct.pack("!BBQ", 0x80 | op, 127, n)
    return hdr + payload


# ---------- вшитая страница (генерируется host/tools/embed_web.py, руками не править) ----------

# <<EMBED
ASSETS = {
    "index.html": (
        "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"
    ),
    "espd.js": (
        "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"
    ),
    "encoder.js": (
        "eNptks9u00AQxu9+iq85OZLrBE4oUZCaAhVICFSBOCAO22SdGBzbsTd1o9ZS2gCXIBCIt+ASVQlN/9BKfYLdV+BJmF0HaASS5R2P"
        "Z3/ftzNbqeDR0/tb6/JMXsqZXKgRrcdyKn/IhZxDHuNFlLzhSQ2UmUJeqkMKdIl+X0BeUeqIwjOqbkXhLk/Es6gZRDuQ3+VMfVZH"
        "uP4mrzRXHepK9en6HDqklJFR79XEsSoVEF+Nod4SrZC4lKfkgNDnVDmjdQFbC1I0NcryXH2QJ4VjYs/1N7HlhTZF/AWp0/+peldU"
        "qIk521xeqLH6WMZNX1prAYqm8pQAczVSE/wcfYXxeaJbQeS5PFNjsjdTY9d4/kJs6lwN+37bQeag66DvIPb3eJDWsJEkbNgceB5P"
        "sL3V3MjrBFKTlU2vY95ZqXTQS3PXsgIu0GLhLkvRQDgIAgctsbeM65aV8sBzo7DH05R1OOVZOgxbsPfRZoIRHf/xhBx5GY272Leg"
        "J5YKiCrtjXniRUmPhS3uhlFml+v03/dgry0tHBwszbiZ3xZdrDUayG5ku9zvdIVJd8uGjhvueYYnnpe2Es7DTZO1tTGjguWxlqAO"
        "F5tRKPiesEu32yWHzpH5QbDNWftBwvsDHopgWINIBpyOogG5ZRBuPBAPe9SKe3R8W0uufj33Q3FnM2C9mLdNu+2iJeWiSbRU6THE"
        "ojE7+h5TWzPm/56Eu3LJqdViGPMaSr5WquhRkuH+gAW+II99VHCrWl3aLKC65g9UK7js7+iLtpvBxlEqHhejtYtJ6p36btT+HRbW"
        "9RRzBy910Sui5HXrF8cMqhI="
    ),
}
# EMBED>>

CONTENT_TYPES = {".html": "text/html; charset=utf-8", ".js": "text/javascript; charset=utf-8"}


def load_asset(name):
    """Байты файла страницы: из web/ рядом (если есть), иначе вшитая копия. None — нет такого файла."""
    if (WEB_DIR / "index.html").is_file():
        f = (WEB_DIR / name).resolve()
        return f.read_bytes() if f.is_file() and WEB_DIR.resolve() in f.parents else None
    blob = ASSETS.get(name)
    return zlib.decompress(base64.b64decode(blob)) if blob else None


# ---------- HTTP ----------


class Server(http.server.ThreadingHTTPServer):
    # HTTPServer включает SO_REUSEADDR, а в Windows это даёт второму процессу слушать тот же порт —
    # повторный запуск не замечал работающий сервер. Без него занятый порт даёт OSError.
    allow_reuse_address = sys.platform != "win32"
    daemon_threads = True


class Handler(http.server.BaseHTTPRequestHandler):

    def end_headers(self):
        self.send_header("Cache-Control", "no-store")  # правки страницы видны без жёсткой перезагрузки
        super().end_headers()

    def log_message(self, fmt, *args):
        pass

    def _origin_ok(self):
        # WebSocket не ограничен CORS: без проверки любой открытый сайт мог бы слать UDP через этот мост
        port = self.server.server_address[1]
        return self.headers.get("Origin") in (f"http://localhost:{port}", f"http://127.0.0.1:{port}")

    def _json(self, code, obj):
        body = json.dumps(obj, ensure_ascii=False).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        url = urllib.parse.urlsplit(self.path)
        if url.path == "/api/discover":
            return self._json(200, {"devices": discover(), "local": local_ipv4()})
        if url.path == "/ws":
            return self._bridge(urllib.parse.parse_qs(url.query))
        name = urllib.parse.unquote(url.path).lstrip("/") or "index.html"
        data = load_asset(name)
        if data is None:
            return self.send_error(404)
        self.send_response(200)
        self.send_header("Content-Type", CONTENT_TYPES.get(pathlib.PurePosixPath(name).suffix, "application/octet-stream"))
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def _bridge(self, q):
        if not self._origin_ok() or self.headers.get("Upgrade", "").lower() != "websocket":
            # статус — только ASCII (строка статуса HTTP в latin-1), пояснение — в теле
            return self.send_error(403, "Forbidden", "мост принимает подключения только от страницы espdisp")
        host = (q.get("host") or [""])[0].strip()
        ip = host if is_lan(host) else (resolve(host) if host.endswith(".local") else None)
        if not ip or not is_lan(ip):
            return self.send_error(400, "Bad Request", f"не адрес локальной сети: {host!r}")

        key = self.headers.get("Sec-WebSocket-Key", "")
        accept = base64.b64encode(hashlib.sha1((key + WS_GUID).encode()).digest()).decode()
        self.send_response(101)
        self.send_header("Upgrade", "websocket")
        self.send_header("Connection", "Upgrade")
        self.send_header("Sec-WebSocket-Accept", accept)
        self.end_headers()
        self.wfile.flush()
        self.close_connection = True

        udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        udp.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 1 << 20)
        udp.connect((ip, UDP_PORT))
        udp.settimeout(0.5)
        lock, stop = threading.Lock(), threading.Event()
        # Темп фрагментов FRAME (CAPS.udp_pace) выдерживает мост, а не страница: таймеры фоновой вкладки
        # Chrome урезает до раза в секунду и реже — кадр уходил секундами, поток падал до 0 fps
        udp_pace = [0]

        def send_ws(op, payload=b""):
            with lock:
                self.connection.sendall(ws_frame(op, payload))

        def udp_to_ws():
            while not stop.is_set():
                try:
                    data = udp.recv(2048)
                except socket.timeout:
                    continue
                except OSError:  # ICMP «порт недоступен» и т. п. — плата перезагружается; не рвём мост
                    time.sleep(0.05)
                    continue
                caps = parse_caps(data)
                if caps:
                    udp_pace[0] = caps["udp_pace"]
                try:
                    send_ws(0x2, data)
                except OSError:
                    break
            stop.set()

        print(f"[web] Wi-Fi мост: страница <-> {ip}:{UDP_PORT}" + (f" ({host})" if host != ip else ""))
        send_ws(0x1, json.dumps({"ip": ip}).encode())  # первым сообщением — куда подключились
        th = threading.Thread(target=udp_to_ws, daemon=True)
        th.start()
        try:
            while not stop.is_set():
                op, data = ws_read(self.rfile)
                if op == 0x2:  # один бинарный кадр = одна датаграмма ESPD (страница сама режет кадры на фрагменты)
                    group, frag = udp_pace[0] & 0x0F, data[6] if len(data) >= HDR.size else 0
                    if group and frag and frag % group == 0 and data[3] == FRAME_T:
                        pause((udp_pace[0] >> 4) / 1000)
                    try:
                        udp.send(data)
                    except OSError:
                        pass
                elif op == 0x9:
                    send_ws(0xA, data)
                elif op == 0x8:
                    try:
                        send_ws(0x8, data[:2])
                    except OSError:
                        pass
                    break
        except (WsClosed, OSError, struct.error):
            pass
        finally:
            stop.set()
            th.join(1)
            udp.close()
            print(f"[web] Wi-Fi мост к {ip} закрыт")


# ---------- запуск ----------


def chromium_candidates():
    """Пути/команды Chrome и Edge для текущей ОС (в порядке предпочтения)."""
    if sys.platform == "win32":
        roots = [os.environ.get(k) for k in ("PROGRAMFILES", "PROGRAMFILES(X86)", "LOCALAPPDATA")]
        rel = [r"Google\Chrome\Application\chrome.exe", r"Microsoft\Edge\Application\msedge.exe"]
        return [os.path.join(r, p) for p in rel for r in roots if r]
    if sys.platform == "darwin":
        return ["/Applications/Google Chrome.app", "/Applications/Microsoft Edge.app", "/Applications/Chromium.app"]
    return [shutil.which(n) for n in ("google-chrome", "google-chrome-stable", "chromium", "chromium-browser",
                                      "microsoft-edge") if shutil.which(n)]


def open_page(url, chromium=False):
    """По умолчанию — браузер, выбранный в системе; chromium=True — принудительно Chrome/Edge."""
    if not chromium:
        print("[web] открываю в браузере по умолчанию")
        webbrowser.open(url)
        return
    for c in chromium_candidates():
        if not os.path.exists(c):
            continue
        try:
            if sys.platform == "darwin":
                subprocess.Popen(["open", "-a", c, url])
            else:
                subprocess.Popen([c, url])
            print(f"[web] открываю в {pathlib.Path(c).stem}")
            return
        except OSError:
            continue
    print("[web] Chrome/Edge не найдены — открываю браузер по умолчанию (Web Serial нужен Chromium)")
    webbrowser.open(url)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", type=int, default=8765)
    ap.add_argument("--no-open", action="store_true", help="не открывать браузер")
    ap.add_argument("--chromium", action="store_true",
                    help="открыть в Chrome/Edge, а не в браузере по умолчанию (USB через Web Serial есть только там)")
    ap.add_argument("--discover", action="store_true", help="только найти платы в сети и выйти")
    args = ap.parse_args()
    if args.discover:
        devs = discover()
        print(f"[web] интерфейсы: {', '.join(local_ipv4()) or 'нет'}")
        for d in devs:
            print(f"  {d['ip']:<15} {d['firmware']}, {d['profile']} {d['width']}x{d['height']}" + (f"  ({d['name']})" if "name" in d else ""))
        if not devs:
            print("  плат не найдено (плата в той же сети? Wi-Fi задан? — python -m espdisp.wifi)")
        return
    if not ASSETS and not (WEB_DIR / "index.html").is_file():
        sys.exit("[web] в файле нет вшитой страницы — запустите host/tools/embed_web.py")

    url = f"http://localhost:{args.port}/"
    try:
        srv = Server(("127.0.0.1", args.port), Handler)
    except OSError:
        # порт занят — скорее всего, сервер уже запущен из другого окна
        print(f"[web] порт {args.port} занят — сервер, видимо, уже работает; открываю {url}")
        if not args.no_open:
            open_page(url, args.chromium)
        return

    print(f"[web] {url}  ({'папка ' + str(WEB_DIR) if (WEB_DIR / 'index.html').is_file() else 'вшитая страница'})")
    print("[web] Не закрывайте это окно, пока идёт трансляция. Ctrl+C — выход.")
    if not args.no_open:
        open_page(url, args.chromium)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        print("\n[web] остановлено")
    finally:
        srv.server_close()


if __name__ == "__main__":
    main()
