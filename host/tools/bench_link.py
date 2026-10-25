"""Фаза 2: бенчмарк каналов ПК -> ESP32-C6 (пара к src/linkbench/link_bench.cpp).

Примеры:
  python bench_link.py serial --port COM9 --label USB
  python bench_link.py uart --port COM8 --bauds 921600 2000000 3000000
  python bench_link.py tcp --host 192.168.1.50
  python bench_link.py udp --host 192.168.1.50
"""

import argparse
import os
import socket
import statistics
import struct
import time
import zlib

import serial

MB = 1024 * 1024


# ---------- общие части протокола потоковых каналов ----------


class LineIO:
    """Обёртка над serial/socket: write(bytes), readline() с таймаутом."""

    def __init__(self, write, read_some):
        self._write = write
        self._read_some = read_some
        self._buf = b""

    def write(self, data):
        self._write(data)

    def readline(self, timeout=5.0, prefix=None):
        """Строка ответа; если задан prefix — пропускает строки-логи до нужной."""
        end = time.time() + timeout
        while time.time() < end:
            if b"\n" in self._buf:
                line, self._buf = self._buf.split(b"\n", 1)
                text = line.decode("utf-8", "replace").strip()
                if prefix is None or text.startswith(prefix):
                    return text
                continue
            self._buf += self._read_some()
        raise TimeoutError(f"нет ответа (ждали {prefix or 'строку'})")

    def drain(self, seconds=0.3):
        end = time.time() + seconds
        while time.time() < end:
            self._read_some()
        self._buf = b""


def rtt_test(io, count=200, size=64):
    rtts = []
    for i in range(count):
        payload = os.urandom(size // 2).hex()
        t0 = time.perf_counter()
        io.write(f"PING {payload}\n".encode())
        reply = io.readline(prefix="PONG")
        rtts.append((time.perf_counter() - t0) * 1000)
        assert reply == f"PONG {payload}", f"неверный PONG: {reply[:40]}"
    rtts.sort()
    return {
        "rtt_mean_ms": statistics.mean(rtts),
        "rtt_p50_ms": rtts[len(rtts) // 2],
        "rtt_p99_ms": rtts[int(len(rtts) * 0.99) - 1],
        "rtt_max_ms": rtts[-1],
    }


def throughput_test(io, total, chunk):
    data = os.urandom(total)
    crc = zlib.crc32(data) & 0xFFFFFFFF
    io.write(f"RX {total}\n".encode())
    assert io.readline(prefix="OK") == "OK"
    t0 = time.perf_counter()
    for off in range(0, total, chunk):
        io.write(data[off : off + chunk])
    t_sent = time.perf_counter() - t0
    reply = io.readline(timeout=60, prefix="DONE").split()
    t_done = time.perf_counter() - t0
    got, dev_crc, dev_us = int(reply[1]), int(reply[2], 16), int(reply[3])
    return {
        "bytes": total,
        "chunk": chunk,
        "got": got,
        "crc_ok": got == total and dev_crc == crc,
        "host_s": t_done,
        "send_s": t_sent,
        "dev_KBps": got / (dev_us / 1e6) / 1024 if dev_us else 0,
        "host_KBps": got / t_done / 1024,
    }


def fmt_tp(name, r):
    return (
        f"{name:>14} | chunk {r['chunk']:>6} | {r['got']:>8}/{r['bytes']:<8} B | "
        f"crc {'OK ' if r['crc_ok'] else 'BAD'} | dev {r['dev_KBps']:8.1f} KB/s | "
        f"host {r['host_KBps']:8.1f} KB/s"
    )


def fmt_rtt(name, r):
    return (
        f"{name:>14} | RTT mean {r['rtt_mean_ms']:.2f} ms, p50 {r['rtt_p50_ms']:.2f}, "
        f"p99 {r['rtt_p99_ms']:.2f}, max {r['rtt_max_ms']:.2f}"
    )


# ---------- каналы ----------


def open_serial(port, baud=115200):
    s = serial.Serial()
    s.port, s.baudrate, s.timeout = port, baud, 0.02
    s.write_timeout = 5  # не висеть вечно, если драйвер моста перестал принимать данные
    s.dtr = False  # DTR/RTS моста заведены на EN/BOOT — не дёргать
    s.rts = False
    s.open()
    return s


def serial_io(s):
    return LineIO(s.write, lambda: s.read(s.in_waiting or 1))


def cmd_serial(args):
    s = open_serial(args.port)
    io = serial_io(s)
    io.drain()
    print(fmt_rtt(args.label, rtt_test(io)))
    for chunk in args.chunks:
        print(fmt_tp(args.label, throughput_test(io, args.size, chunk)))
    s.close()


def cmd_uart(args):
    s = open_serial(args.port, 115200)
    io = serial_io(s)
    io.drain()
    for baud in args.bauds:
        io.write(f"BAUD {baud}\n".encode())
        io.readline(prefix="OK")
        time.sleep(0.05)
        s.baudrate = baud
        time.sleep(0.05)
        io.drain(0.2)
        name = f"UART {baud / 1e6:.3g}M"
        try:
            print(fmt_rtt(name, rtt_test(io, count=50)))
            size = min(args.size, int(baud / 10 * 3))  # ~3 с передачи
            print(fmt_tp(name, throughput_test(io, size, 4096)))
        except (TimeoutError, AssertionError) as e:
            print(f"{name:>14} | ОШИБКА: {e}")
    # вернуть 115200 для логов
    try:
        io.write(b"BAUD 115200\n")
        io.readline(prefix="OK", timeout=2)
    except TimeoutError:
        pass
    s.close()


def cmd_tcp(args):
    sock = socket.create_connection((args.host, 5006), timeout=5)
    sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    def read_some():
        sock.settimeout(0.05)  # короткий таймаут только на чтение
        try:
            return sock.recv(4096)
        except socket.timeout:
            return b""

    def write_all(data):
        sock.settimeout(10)  # запись большого блока может ждать окна TCP
        sock.sendall(data)

    io = LineIO(write_all, read_some)
    io.write(b"INFO\n")
    print(io.readline(prefix="INFO"))
    print(fmt_rtt("TCP", rtt_test(io)))
    for chunk in args.chunks:
        print(fmt_tp("TCP", throughput_test(io, args.size, chunk)))
    sock.close()


def udp_query(sock, addr, test):
    sock.sendto(b"Q" + struct.pack("<H", test), addr)
    data, _ = sock.recvfrom(256)
    f = data.decode().split()
    return int(f[2]), int(f[3]), int(f[4]), int(f[5])


def cmd_udp(args):
    addr = (args.host, 5005)
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4 * MB)
    sock.settimeout(1.0)

    # RTT
    rtts = []
    for _ in range(200):
        p = b"P" + os.urandom(63)
        t0 = time.perf_counter()
        sock.sendto(p, addr)
        try:
            d, _ = sock.recvfrom(256)
            if d == p:
                rtts.append((time.perf_counter() - t0) * 1000)
        except socket.timeout:
            pass
    rtts.sort()
    if rtts:
        print(
            f"{'UDP':>14} | RTT p50 {rtts[len(rtts) // 2]:.2f} ms, p99 "
            f"{rtts[int(len(rtts) * 0.99) - 1]:.2f}, max {rtts[-1]:.2f}, "
            f"потеряно {200 - len(rtts)}/200"
        )

    test = int(time.time()) & 0xFFFF
    for size in args.sizes:
        # rate: 0 = без ограничения, иначе целевой поток КБ/с
        for rate in args.rates:
            test = (test + 1) & 0xFFFF
            payload = os.urandom(size - 8)
            n = int(args.seconds * (rate * 1024 / size)) if rate else 10**9
            t0 = time.perf_counter()
            seq = 0
            while seq < n and time.perf_counter() - t0 < args.seconds:
                sock.sendto(struct.pack("<2sHI", b"LB", test, seq) + payload, addr)
                seq += 1
                if rate:
                    target = t0 + seq * size / (rate * 1024)
                    while time.perf_counter() < target:
                        pass
            sent_s = time.perf_counter() - t0
            time.sleep(0.3)
            pkts, nbytes, maxseq, dev_us = udp_query(sock, addr, test)
            loss = 100 * (1 - pkts / seq) if seq else 0
            print(
                f"{'UDP':>14} | {size:>5} B | цель {('max' if not rate else f'{rate} KB/s'):>10} | "
                f"отправлено {seq / sent_s * size / 1024:8.1f} KB/s | "
                f"принято {nbytes / (dev_us / 1e6) / 1024 if dev_us else 0:8.1f} KB/s | "
                f"потери {loss:5.1f}%"
            )


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("serial", help="USB CDC (или UART на текущей скорости)")
    p.add_argument("--port", required=True)
    p.add_argument("--label", default="USB")
    p.add_argument("--size", type=int, default=2 * MB)
    p.add_argument("--chunks", type=int, nargs="+", default=[64, 512, 4096, 16384])
    p.set_defaults(fn=cmd_serial)

    p = sub.add_parser("uart", help="UART0 через мост, перебор скоростей")
    p.add_argument("--port", required=True)
    p.add_argument("--bauds", type=int, nargs="+", default=[921600, 2000000, 3000000, 4000000, 5000000])
    p.add_argument("--size", type=int, default=1 * MB)
    p.set_defaults(fn=cmd_uart)

    p = sub.add_parser("tcp")
    p.add_argument("--host", required=True)
    p.add_argument("--size", type=int, default=4 * MB)
    p.add_argument("--chunks", type=int, nargs="+", default=[1460, 16384])
    p.set_defaults(fn=cmd_tcp)

    p = sub.add_parser("udp")
    p.add_argument("--host", required=True)
    p.add_argument("--sizes", type=int, nargs="+", default=[512, 1024, 1400])
    p.add_argument("--rates", type=int, nargs="+", default=[0, 1200, 600],
                   help="КБ/с, 0 = максимум; 1200 ≈ сырые 30 fps 160x128")
    p.add_argument("--seconds", type=float, default=4.0)
    p.set_defaults(fn=cmd_udp)

    args = ap.parse_args()
    args.fn(args)


if __name__ == "__main__":
    main()
