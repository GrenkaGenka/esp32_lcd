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
HELLO_T, CAPS_T = 1, 2


def build_hello():
    body = HDR.pack(b"ED", 2, HELLO_T, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0)
    return body + struct.pack("<I", zlib.crc32(body) & 0xFFFFFFFF)


def parse_caps(data):
    if len(data) < HDR.size + CAPS_FMT.size + 4:
        return None
    body, crc = data[:-4], struct.unpack("<I", data[-4:])[0]
    if zlib.crc32(body) & 0xFFFFFFFF != crc or body[:2] != b"ED" or body[3] != CAPS_T:
        return None
    w, h, rot, _m, _b, _r, _mp, prof, fw = CAPS_FMT.unpack(body[HDR.size: HDR.size + CAPS_FMT.size])
    cs = lambda b: b.split(b"\0")[0].decode("utf-8", "replace")  # noqa: E731
    return {"width": w, "height": h, "rotation": rot, "profile": cs(prof), "firmware": cs(fw)}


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
    t = threading.Thread(target=lambda: out.setdefault("ip", socket.gethostbyname(name)), daemon=True)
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
