"""Стриминг изображения с ПК на дисплей ESP32-C6.

Примеры (из папки host):
  python -m espdisp --port COM9 --source test --enc raw
  python -m espdisp --port COM9 --source dxcam --region 0,0,800,640 --enc jpeg
  python -m espdisp --port COM9 --source mss --monitor 1 --mode fill
"""

import argparse
import io
import time

import serial

from . import proto
from .capture import fit_frame, open_source, to_rgb565_be
from .link import Device


def encode(img, enc, quality, subsampling):
    if enc == "raw":
        return to_rgb565_be(img), proto.ENC_RAW565
    buf = io.BytesIO()
    img.save(buf, "JPEG", quality=quality, subsampling=subsampling, optimize=False, progressive=False)
    return buf.getvalue(), proto.ENC_JPEG


def connect_loop(dev, rotate):
    while True:
        try:
            caps = dev.connect()
            if rotate is not None and caps.rotation != rotate:
                dev.send(proto.build(proto.CONFIG, bytes([rotate, 0, 0, 0])))
                dev._caps_evt.clear()
                dev._caps_evt.wait(2)
                caps = dev.caps
            print(
                f"[host] подключено {dev.port}: {caps.firmware}, {caps.profile}, "
                f"{caps.width}x{caps.height} rot {caps.rotation}, буферов {caps.rx_buffers}"
            )
            return caps
        except (serial.SerialException, OSError, TimeoutError) as e:
            print(f"[host] нет связи с {dev.port}: {e}; повтор через 1 с")
            dev.close()
            time.sleep(1)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", required=True)
    ap.add_argument("--source", default="dxcam", choices=["test", "mss", "dxcam"])
    ap.add_argument("--monitor", type=int)
    ap.add_argument("--region", help="x,y,w,h в пикселях монитора")
    ap.add_argument("--mode", default="fit", choices=["fit", "fill", "stretch"])
    ap.add_argument("--enc", default="raw", choices=["raw", "jpeg"])
    ap.add_argument("--quality", type=int, default=95)
    ap.add_argument("--subsampling", type=int, default=2, choices=[0, 2], help="2 = 4:2:0, 0 = 4:4:4")
    ap.add_argument("--fps", type=float, default=30)
    ap.add_argument("--window", type=int, default=2, help="кадров без ACK «в полёте»")
    ap.add_argument("--rotate", type=int, choices=[0, 1, 2, 3])
    ap.add_argument("--duration", type=float, default=0, help="секунд, 0 = бесконечно")
    args = ap.parse_args()

    region = tuple(int(v) for v in args.region.split(",")) if args.region else None
    src = open_source(args.source, args.monitor, region)
    dev = Device(args.port)
    caps = connect_loop(dev, args.rotate)

    fid = 0
    t_start = t_report = time.perf_counter()
    period = 1.0 / args.fps if args.fps > 0 else 0
    next_t = t_start
    acc = {"sent": 0, "bytes": 0, "cap": 0.0, "conv": 0.0, "enc": 0.0, "send": 0.0}
    try:
        while not args.duration or time.perf_counter() - t_start < args.duration:
            if not dev.connected:
                print("[host] связь потеряна, переподключение…")
                dev.close()
                caps = connect_loop(dev, args.rotate)

            t0 = time.perf_counter()
            rgb = src.grab()
            t1 = time.perf_counter()
            img = fit_frame(rgb, caps.width, caps.height, args.mode, src.order)
            t2 = time.perf_counter()
            payload, enc = encode(img, args.enc, args.quality, args.subsampling)
            t3 = time.perf_counter()
            if not dev.wait_window(args.window):
                continue
            try:
                n = dev.send_frame(fid, payload, caps.width, caps.height, enc)
            except (serial.SerialException, OSError):
                continue
            t4 = time.perf_counter()
            fid = (fid + 1) & 0xFFFF
            acc["sent"] += 1
            acc["bytes"] += n
            acc["cap"] += t1 - t0
            acc["conv"] += t2 - t1
            acc["enc"] += t3 - t2
            acc["send"] += t4 - t3

            now = time.perf_counter()
            if now - t_report >= 1.0:
                dt = now - t_report
                acks = dev.take_acks()
                ok = [a for a in acks if a[0].status == proto.ACK_OK]
                lat = [a[1] for a in ok if a[1] is not None]
                dec = [a[0].decode_us for a in ok]
                s = dev.stats
                k = max(acc["sent"], 1)
                print(
                    f"[host] sent {acc['sent'] / dt:5.1f} fps {acc['bytes'] / dt / 1024:6.1f} KB/s | "
                    f"ack ok {len(ok) / dt:5.1f} drop {sum(1 for a in acks if a[0].status == proto.ACK_DROPPED)} "
                    f"err {sum(1 for a in acks if a[0].status == proto.ACK_DECODE_ERROR)} | "
                    f"lat {1000 * sum(lat) / max(len(lat), 1):5.1f} ms dec {sum(dec) / max(len(dec), 1) / 1000:5.1f} ms | "
                    f"cap {1000 * acc['cap'] / k:4.1f} conv {1000 * acc['conv'] / k:4.1f} "
                    f"enc {1000 * acc['enc'] / k:4.1f} send {1000 * acc['send'] / k:5.1f} ms"
                    + (
                        f" | dev {s.fps:5.1f} fps crc {s.crc_errors} frm {s.framing_errors} heap {s.free_heap}"
                        if s
                        else ""
                    )
                    + (f" | bad {dev.parser.bad}" if dev.parser.bad else "")
                )
                acc = dict.fromkeys(acc, 0)
                acc["cap"] = acc["conv"] = acc["enc"] = acc["send"] = 0.0
                t_report = now

            if period:
                next_t = max(next_t + period, time.perf_counter() - period)
                delay = next_t - time.perf_counter()
                if delay > 0:
                    time.sleep(delay)
    except KeyboardInterrupt:
        pass
    finally:
        dev.close()
        src.close()


if __name__ == "__main__":
    main()
