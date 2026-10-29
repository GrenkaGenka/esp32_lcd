"""Цикл стриминга: захват -> масштаб -> кодек -> отправка с ACK-окном, адаптивное качество, статистика.
Отправка — в отдельном потоке: пока уходит кадр (по UART 1.5 Мбод 4 КБ — ~38 мс), готовится следующий;
ждущий отправки кадр заменяется более свежим."""

import io
import os
import struct
import threading
import time

import serial

from . import proto
from .adapt import AdaptiveQuality
from .capture import fit_frame, to_rgb565_be

Q_FLOOR = 40  # ниже не опускаемся, даже если JPEG не влезает в буфер платы (как q_min адаптации)


def _jpeg(img, quality, subsampling, optimize=True):
    """optimize — таблицы Хаффмана под кадр: на 5–20% меньше байт (канал UART полон), кодирование дольше на ~0.3 мс."""
    buf = io.BytesIO()
    img.save(buf, "JPEG", quality=quality, subsampling=subsampling, optimize=optimize, progressive=False)
    return buf.getvalue()


# Доля верхнего JPEG кадра ENC_JPEG_SPLIT. Верх декодирует ядро 1, низ — ядро 0, которое ещё раскладывает для DMA
# полосы обеих половин: при 160/160 низ шёл 44 мс против 26.5 у верха (docs/tests_tft35.md, T6)
SPLIT_TOP = 0.6


def split_row(h):
    """Граница верхнего JPEG: SPLIT_TOP высоты, кратно 16 (MCU при 4:2:0); 0 — не делить (части меньше 16 строк)."""
    hs = round(h * SPLIT_TOP / 16) * 16
    return hs if 16 <= hs <= h - 16 else 0


def encode(img, enc, quality, subsampling, split=False, optimize=True):
    """split — кадр двумя JPEG (верх и низ) для декода на двух ядрах платы (ENC_JPEG_SPLIT)."""
    if enc == "raw":
        return to_rgb565_be(img), proto.ENC_RAW565
    hs = split_row(img.height) if split else 0
    if hs:
        a = _jpeg(img.crop((0, 0, img.width, hs)), quality, subsampling, optimize)
        b = _jpeg(img.crop((0, hs, img.width, img.height)), quality, subsampling, optimize)
        return struct.pack("<I", len(a)) + a + b, proto.ENC_JPEG_SPLIT
    return _jpeg(img, quality, subsampling, optimize), proto.ENC_JPEG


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
                 mode="fit", adaptive=True, rotate=None, log=print, scale=0, split=False, optimize=True):
        self.dev, self.src = dev, src
        self.enc, self.subsampling, self.fps = enc, subsampling, fps
        self.window, self.mode, self.rotate, self.log = window, mode, rotate, log
        self.scale = scale  # кадр в 2^scale раз меньше по стороне, плата растягивает сам (FRAME flags)
        self.split = split  # кадр двумя JPEG, если плата умеет (CAPS.enc_mask)
        self.optimize = optimize  # таблицы Хаффмана под кадр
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
        split = self.split and self.enc == "jpeg" and bool(caps.enc_mask & (1 << proto.ENC_JPEG_SPLIT))
        if self.split and not split:
            self.log("[host] плата не принимает кадр из двух JPEG (нужна прошивка 0.6+ на двух ядрах) — один JPEG")
        self._lock = threading.Condition()
        self._acc = self._new_acc()
        self._cap_t = {}  # frame_id -> момент начала захвата (для e2e)
        self._pending = None  # (payload, enc, w, h, t_захвата) — самый свежий кадр, ждущий отправки
        self._last_send = 0.0
        self._running = True
        sender = threading.Thread(target=self._sender, name="espdisp-send", daemon=True)
        sender.start()
        try:
            self._produce(caps, split, duration, stop)
        finally:
            with self._lock:
                self._running = False
                self._lock.notify_all()
            sender.join(2)

    def _produce(self, caps, split, duration, stop):
        """Захват -> масштаб -> кодек в темпе fps; кадр — в _pending для потока отправки."""
        dev = self.dev
        t_start = t_rep = time.perf_counter()
        cpu_rep = time.process_time()
        period = 1.0 / self.fps if self.fps > 0 else 0
        next_t = t_start

        while not (stop and stop.is_set()) and (not duration or time.perf_counter() - t_start < duration):
            if not dev.connected:
                self.log("[host] связь потеряна, переподключение…")
                dev.close()
                caps = connect_loop(dev, self.rotate, self.log, stop)
                if caps is None:
                    return

            now = time.perf_counter()
            if now - t_rep >= 1.0:
                with self._lock:
                    acc, self._acc = self._acc, self._new_acc()
                self._report(now - t_rep, acc, self._cap_t, time.process_time() - cpu_rep)
                t_rep, cpu_rep = now, time.process_time()

            t0 = time.perf_counter()
            frame = self.src.grab()
            t1 = time.perf_counter()
            # Экран не менялся — не кодировать и не слать; раз в секунду всё же обновить (keepalive)
            if not getattr(self.src, "changed", True) and t1 - self._last_send < 1.0:
                with self._lock:
                    self._acc["idle"] += 1
                next_t = self._pace(next_t, period)
                continue
            fw, fh = caps.width >> self.scale, caps.height >> self.scale
            img = fit_frame(frame, fw, fh, self.mode, self.src.order)
            t2 = time.perf_counter()
            payload, enc = encode(img, self.enc, self.quality, self.subsampling, split, self.optimize)
            # Кадр больше буфера платы (ESP32 без PSRAM — 18 КБ на 480x320): снижать q, пока JPEG не влезет
            while enc != proto.ENC_RAW565 and len(payload) > caps.max_payload and self.quality > Q_FLOOR:
                self.quality = max(Q_FLOOR, self.quality - 10)
                if self.ctl:
                    self.ctl.q = self.quality
                payload, enc = encode(img, self.enc, self.quality, self.subsampling, split, self.optimize)
            if len(payload) > caps.max_payload:
                self.log(f"[host] кадр {len(payload)} Б больше буфера платы ({caps.max_payload} Б) — пропущен")
                next_t = self._pace(next_t, period)
                continue
            t3 = time.perf_counter()
            with self._lock:
                a = self._acc
                if self._pending is not None:
                    a["skip"] += 1  # прежний не успел уйти — заменён свежим
                self._pending = (payload, enc, fw, fh, t0)
                a["made"] += 1
                a["cap"] += t1 - t0
                a["conv"] += t2 - t1
                a["enc"] += t3 - t2
                self._lock.notify()
            next_t = self._pace(next_t, period)

    def _sender(self):
        """Отправка: дождаться кадра и места в ACK-окне, взять самый свежий кадр, отправить."""
        dev = self.dev
        fid = 0
        while True:
            with self._lock:
                while self._running and self._pending is None:
                    self._lock.wait(0.2)
                if not self._running:
                    return
            t3 = time.perf_counter()
            if not dev.wait_window(self.window):
                time.sleep(0.05)  # связи нет — переподключает поток захвата
                continue
            t4 = time.perf_counter()
            with self._lock:
                item, self._pending = self._pending, None  # за время ожидания окна мог прийти более свежий
            payload, enc, fw, fh, t0 = item
            try:
                n = dev.send_frame(fid, payload, fw, fh, enc, flags=self.scale)
            except (serial.SerialException, OSError):
                continue
            t5 = time.perf_counter()
            with self._lock:
                self._last_send = t5
                self._cap_t[fid] = t0
                a = self._acc
                a["sent"] += 1
                a["bytes"] += n
                a["wait"] += t4 - t3
                a["send"] += t5 - t4
            fid = (fid + 1) & 0xFFFF

    @staticmethod
    def _new_acc():
        return dict(made=0, sent=0, skip=0, idle=0, bytes=0, cap=0.0, conv=0.0, enc=0.0, send=0.0, wait=0.0)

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
        k = max(acc["made"], 1)  # захват и кодек — на каждый подготовленный кадр, отправка — на отправленный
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
            send=1000 * acc["send"] / max(acc["sent"], 1),
        )
        self.history.append(row)
        s = dev.stats
        self.log(
            f"[host] {row['sent_fps']:5.1f} fps {row['kbps']:6.1f} KB/s q{row['q']:<3} | ack {ack_fps:5.1f} "
            f"drop {row['drop']} err {row['err']} | e2e {row['e2e_ms']:5.1f} (max {row['e2e_max_ms']:5.1f}) "
            f"lat {row['lat_ms']:5.1f} dec {row['dec_ms']:4.1f} ms | busy {100 * busy:3.0f}% (wait {100 * wait_frac:3.0f}%) | "
            f"cap {row['cap']:4.1f} conv {row['conv']:4.1f} enc {row['enc']:4.1f} send {row['send']:4.1f} ms | "
            f"CPU {row['cpu']:4.1f}% ({row['cpu_core']:4.1f}% ядра) idle {acc['idle']} skip {acc['skip']}"
            + (f" | dev {s.fps:4.1f} fps crc {s.crc_errors} frm {s.framing_errors} udp_lost {s.udp_lost} heap {s.free_heap}" if s else "")
        )
        if self.ctl:
            self.quality = self.ctl.update(ack_fps, busy, dev_load=ack_fps * row["dec_ms"] / 1000,
                                           send=acc["send"] / dt)
