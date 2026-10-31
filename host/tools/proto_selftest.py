"""Сквозной самотест протокола на устройстве (прошивка env:espdisp).

Запуск из папки host: python tools/proto_selftest.py --port COM9
Проверяет: CAPS, PING, RAW/JPEG кадры, нули и 0xFF в данных, битый CRC, мусор между пакетами,
неверный размер, «залп» кадров без ожидания (вытеснение свежими), счётчики в STATS.
"""

import argparse
import io
import os
import sys
import time

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))

from PIL import Image  # noqa: E402

from espdisp import proto  # noqa: E402
from espdisp.link import Device  # noqa: E402

results = []


def check(name, cond, info=""):
    results.append(cond)
    print(f"[{'PASS' if cond else 'FAIL'}] {name}" + (f" — {info}" if info else ""))


nacks = []  # ACK_RX_ERROR (прошивка 0.6+): плата сообщает о битом пакете — не ответ на кадр


def wait_acks(dev, n, timeout=3.0):
    got, end = [], time.time() + timeout
    while len(got) < n and time.time() < end:
        for a in dev.take_acks():
            (nacks if a[0].status == proto.ACK_RX_ERROR else got).append(a)
        time.sleep(0.01)
    return got


def wait_stats(dev, after_ms, timeout=3.0):
    end = time.time() + timeout
    while time.time() < end:
        s = dev.stats
        if s and s.uptime_ms > after_ms:
            return s
        time.sleep(0.05)
    return dev.stats


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", required=True)
    args = ap.parse_args()

    dev = Device(args.port)
    caps = dev.connect()
    W, H = caps.width, caps.height
    check("HELLO -> CAPS", W > 0 and H > 0, f"{caps.firmware}, {caps.profile}, {W}x{H}, mask {caps.enc_mask:#x}")
    # RAW — весь экран, если он помещается в буфер платы, иначе полоса на всю ширину (3.5" 480x320 = 300 КБ при
    # буферах 48 КБ: CAPS без RAW565, но кадр RAW меньшего размера плата выводит)
    RH = H if W * H * 2 <= caps.max_payload else caps.max_payload // (2 * W)
    RAW = W * RH * 2
    if RH != H:
        print(f"[info] RAW-кадры — полоса {W}x{RH}: весь экран {W * H * 2} Б больше буфера {caps.max_payload} Б")

    payload = bytes(range(1, 60)) + b"\x00\x00"
    dev.send(proto.build(proto.PING, payload, frame_id=77))
    time.sleep(0.3)
    check("PING -> PONG (эхо с нулями)", any(p[0] == payload for p in dev.pongs))

    def frame(fid, data, enc=proto.ENC_RAW565, w=W, h=RH):
        dev.send_frame(fid, data, w, h, enc)

    for fid, name, data in [
        (1, "RAW чёрный (все нули)", b"\x00" * RAW),
        (2, "RAW белый (все 0xFF)", b"\xff" * RAW),
        (3, "RAW случайный", os.urandom(RAW)),
    ]:
        frame(fid, data)
        acks = wait_acks(dev, 1)
        check(name + " -> ACK OK", len(acks) == 1 and acks[0][0].status == proto.ACK_OK and acks[0][0].frame_id == fid,
              f"lat {acks[0][1] * 1000:.0f} мс, decode {acks[0][0].decode_us / 1000:.1f} мс" if acks else "нет ACK")

    img = Image.new("RGB", (W, H), (200, 30, 30))
    buf = io.BytesIO()
    img.save(buf, "JPEG", quality=95, subsampling=2)
    frame(4, buf.getvalue(), proto.ENC_JPEG, h=H)
    acks = wait_acks(dev, 1)
    check("JPEG кадр -> ACK OK", len(acks) == 1 and acks[0][0].status == proto.ACK_OK,
          f"decode {acks[0][0].decode_us / 1000:.1f} мс" if acks else "нет ACK")

    s0 = wait_stats(dev, 0)
    # Битый CRC: портим байт данных до COBS-кодирования
    good = proto.build(proto.FRAME, b"\x12" * RAW, 5, 0, 0, W, RH, proto.ENC_RAW565)
    raw = bytearray(proto.cobs_decode(good[:-1]))
    raw[100] ^= 0x40
    dev.send(proto.cobs_encode(bytes(raw)) + b"\x00")
    n0 = len(nacks)
    acks = wait_acks(dev, 1, 1.0)
    s1 = wait_stats(dev, s0.uptime_ms + 900)
    check("битый CRC -> без ACK OK (NACK можно), crc_errors+1", not acks and s1.crc_errors == s0.crc_errors + 1,
          f"crc {s0.crc_errors}->{s1.crc_errors}, NACK {len(nacks) - n0}")

    # Мусор (как лог IDF в USB-консоли) + валидный кадр: ресинхронизация по 0x00
    dev.send(b"I (1234) wifi: garbage log line\r\n\x00")
    frame(6, os.urandom(RAW))
    acks = wait_acks(dev, 1)
    s2 = wait_stats(dev, s1.uptime_ms + 900)
    check("мусор + кадр -> ресинхронизация, ACK OK", len(acks) == 1 and acks[0][0].status == proto.ACK_OK)
    check("мусор посчитан в framing_errors", s2.framing_errors > s1.framing_errors,
          f"frm {s1.framing_errors}->{s2.framing_errors}")

    # Неверный размер RAW
    frame(7, b"\x55" * 100)
    acks = wait_acks(dev, 1)
    check("RAW неверного размера -> ACK DECODE_ERROR", len(acks) == 1 and acks[0][0].status == proto.ACK_DECODE_ERROR)

    # Залп 8 кадров без ожидания: каждый должен получить ACK (OK или DROPPED), лишние вытесняются
    for fid in range(100, 108):
        frame(fid, os.urandom(RAW))
    acks = wait_acks(dev, 8, 6.0)
    st = [a[0].status for a in acks]
    ids = sorted(a[0].frame_id for a in acks)
    check("залп 8 кадров -> 8 ACK, без потерь", ids == list(range(100, 108)),
          f"OK {st.count(proto.ACK_OK)}, DROPPED {st.count(proto.ACK_DROPPED)}")
    check("последний кадр залпа показан", any(a[0].frame_id == 107 and a[0].status == proto.ACK_OK for a in acks))

    dev.close()
    print(f"\nИтог: {sum(results)}/{len(results)} PASS")
    sys.exit(0 if all(results) else 1)


if __name__ == "__main__":
    main()
