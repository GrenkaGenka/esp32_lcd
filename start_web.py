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
        "BT/X4s4u/+iNNwf04/8DGu5e8g=="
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
