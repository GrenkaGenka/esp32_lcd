"""Цикл стриминга: захват -> масштаб -> кодек -> отправка с ACK-окном, адаптивное качество, статистика."""

import io
import os
import time

import serial

from . import proto
from .adapt import AdaptiveQuality
from .capture import fit_frame, to_rgb565_be

Q_FLOOR = 40  # ниже не опускаемся, даже если JPEG не влезает в буфер платы (как q_min адаптации)


def encode(img, enc, quality, subsampling):
    if enc == "raw":
        return to_rgb565_be(img), proto.ENC_RAW565
    buf = io.BytesIO()
    img.save(buf, "JPEG", quality=quality, subsampling=subsampling, optimize=False, progressive=False)
    return buf.getvalue(), proto.ENC_JPEG


def connect_loop(dev, rotate=None, log=print, stop=None):
    while not (stop and stop.is_set()):
        try:
            caps = dev.connect()
            if rotate is not None and caps.rotation != rotate:
                caps = dev.config_rotation(rotate)
            log(
                f"[host] подключено {dev.name}: {caps.firmware}, {caps.profile}, "
                f"{caps.width}x{caps.height} rot {caps.rotation}, буферов {caps.rx_buffers}"
            )
            return caps
        except (serial.SerialException, OSError, TimeoutError) as e:
            log(f"[host] нет связи с {dev.name}: {e}; повтор через 1 с")
            dev.close()
            time.sleep(1)
    return None


class Streamer:
    def __init__(self, dev, src, enc="jpeg", quality=95, subsampling=2, fps=30, window=2,
                 mode="fit", adaptive=True, rotate=None, log=print):
        self.dev, self.src = dev, src
        self.enc, self.subsampling, self.fps = enc, subsampling, fps
        self.window, self.mode, self.rotate, self.log = window, mode, rotate, log
        self.ctl = AdaptiveQuality(fps, q_start=quality, q_max=quality) if adaptive and enc == "jpeg" else None
        self.quality = quality
        self.history = []  # строки статистики по секундам (dict) — для отчётов

    def run(self, duration=0, stop=None):
        dev = self.dev
        caps = connect_loop(dev, self.rotate, self.log, stop)
        if caps is None:
            return
        if self.enc == "raw" and not caps.enc_mask & (1 << proto.ENC_RAW565):
            self.log("[host] плата не принимает RAW565 (кадр больше её буфера) — используйте --enc jpeg")
            return
        fid = 0
        cap_t = {}  # frame_id -> момент начала захвата (для e2e)
        t_start = t_rep = time.perf_counter()
        cpu_rep = time.process_time()
        period = 1.0 / self.fps if self.fps > 0 else 0
        next_t = t_start
        last_send = 0.0
        acc = self._new_acc()

        while not (stop and stop.is_set()) and (not duration or time.perf_counter() - t_start < duration):
            if not dev.connected:
                self.log("[host] связь потеряна, переподключение…")
                dev.close()
                caps = connect_loop(dev, self.rotate, self.log, stop)
                if caps is None:
                    return

            now = time.perf_counter()
            if now - t_rep >= 1.0:
                self._report(now - t_rep, acc, cap_t, time.process_time() - cpu_rep)
                acc = self._new_acc()
                t_rep, cpu_rep = now, time.process_time()

            t0 = time.perf_counter()
            frame = self.src.grab()
            t1 = time.perf_counter()
            # Экран не менялся — не кодировать и не слать; раз в секунду всё же обновить (keepalive)
            if not getattr(self.src, "changed", True) and t1 - last_send < 1.0:
                acc["idle"] += 1
                next_t = self._pace(next_t, period)
                continue
            img = fit_frame(frame, caps.width, caps.height, self.mode, self.src.order)
            t2 = time.perf_counter()
            payload, enc = encode(img, self.enc, self.quality, self.subsampling)
            # Кадр больше буфера платы (ESP32 без PSRAM — 48 КБ на 480x320): снижать q, пока JPEG не влезет
            while enc == proto.ENC_JPEG and len(payload) > caps.max_payload and self.quality > Q_FLOOR:
                self.quality = max(Q_FLOOR, self.quality - 10)
                if self.ctl:
                    self.ctl.q = self.quality
                payload, enc = encode(img, self.enc, self.quality, self.subsampling)
            if len(payload) > caps.max_payload:
                self.log(f"[host] кадр {len(payload)} Б больше буфера платы ({caps.max_payload} Б) — пропущен")
                next_t = self._pace(next_t, period)
                continue
            t3 = time.perf_counter()
            if not dev.wait_window(self.window):
                continue
            t4 = time.perf_counter()
            try:
                n = dev.send_frame(fid, payload, caps.width, caps.height, enc)
            except (serial.SerialException, OSError):
                continue
            t5 = time.perf_counter()
            last_send = t5
            cap_t[fid] = t0
            fid = (fid + 1) & 0xFFFF
            acc["sent"] += 1
            acc["bytes"] += n
            acc["cap"] += t1 - t0
            acc["conv"] += t2 - t1
            acc["enc"] += t3 - t2
            acc["wait"] += t4 - t3
            acc["send"] += t5 - t4
            next_t = self._pace(next_t, period)

    @staticmethod
    def _new_acc():
        return dict(sent=0, idle=0, bytes=0, cap=0.0, conv=0.0, enc=0.0, send=0.0, wait=0.0)

    @staticmethod
    def _pace(next_t, period):
        """Выдержать целевой fps; возвращает время следующего кадра."""
        if not period:
            return next_t
        next_t = max(next_t + period, time.perf_counter() - period)
        delay = next_t - time.perf_counter()
        if delay > 0:
            time.sleep(delay)
        return next_t

    def _report(self, dt, acc, cap_t, cpu_s):
        dev = self.dev
        acks = dev.take_acks()
        ok = [a for a in acks if a[0].status == proto.ACK_OK]
        lat = [a[1] for a in ok if a[1] is not None]
        e2e = [a[2] - cap_t.pop(a[0].frame_id) for a in ok if a[0].frame_id in cap_t]
        for a in acks:
            cap_t.pop(a[0].frame_id, None)
        dec = [a[0].decode_us for a in ok]
        k = max(acc["sent"], 1)
        ack_fps = len(ok) / dt
        wait_frac = acc["wait"] / dt
        busy = (acc["wait"] + acc["send"]) / dt  # занятость канала: отправка + ожидание окна
        row = dict(
            sent_fps=acc["sent"] / dt, kbps=acc["bytes"] / dt / 1024, ack_fps=ack_fps, q=self.quality,
            drop=sum(1 for a in acks if a[0].status == proto.ACK_DROPPED),
            err=sum(1 for a in acks if a[0].status == proto.ACK_DECODE_ERROR),
            lat_ms=1000 * sum(lat) / max(len(lat), 1),
            e2e_ms=1000 * sum(e2e) / max(len(e2e), 1),
            e2e_max_ms=1000 * max(e2e) if e2e else 0,
            dec_ms=sum(dec) / max(len(dec), 1) / 1000,
            wait=wait_frac, busy=busy, cpu=100 * cpu_s / dt / (os.cpu_count() or 1), cpu_core=100 * cpu_s / dt,
            cap=1000 * acc["cap"] / k, conv=1000 * acc["conv"] / k, enc=1000 * acc["enc"] / k,
            send=1000 * acc["send"] / k,
        )
        self.history.append(row)
        s = dev.stats
        self.log(
            f"[host] {row['sent_fps']:5.1f} fps {row['kbps']:6.1f} KB/s q{row['q']:<3} | ack {ack_fps:5.1f} "
            f"drop {row['drop']} err {row['err']} | e2e {row['e2e_ms']:5.1f} (max {row['e2e_max_ms']:5.1f}) "
            f"lat {row['lat_ms']:5.1f} dec {row['dec_ms']:4.1f} ms | busy {100 * busy:3.0f}% (wait {100 * wait_frac:3.0f}%) | "
            f"cap {row['cap']:4.1f} conv {row['conv']:4.1f} enc {row['enc']:4.1f} send {row['send']:4.1f} ms | "
            f"CPU {row['cpu']:4.1f}% ({row['cpu_core']:4.1f}% ядра) idle {acc['idle']}"
            + (f" | dev {s.fps:4.1f} fps crc {s.crc_errors} frm {s.framing_errors} udp_lost {s.udp_lost}" if s else "")
        )
        if self.ctl:
            self.quality = self.ctl.update(ack_fps, busy, dev_load=ack_fps * row["dec_ms"] / 1000,
                                           send=acc["send"] / dt)
