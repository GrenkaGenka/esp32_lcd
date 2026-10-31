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

Q_FLOOR = 10  # ниже не опускаемся, даже если JPEG не влезает в буфер платы
Q_FALLBACK_STEP = 5  # фиксированный режим: шаг снижения q для кадра, не влезшего в буфер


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
                 mode="fit", adaptive=True, rotate=None, log=print, scale=0, split=False, optimize=True, on_row=None):
        self.dev, self.src = dev, src
        self.enc, self.subsampling, self.fps = enc, subsampling, fps
        self.window, self.mode, self.rotate, self.log = window, mode, rotate, log
        self.scale = scale  # FRAME.flags: кадр в 2^scale раз меньше по стороне (3 — в 1.5), плата растягивает сама
        self.split = split  # кадр двумя JPEG, если плата умеет (CAPS.enc_mask)
        self.optimize = optimize  # таблицы Хаффмана под кадр
        self.ctl = AdaptiveQuality(fps, q_start=quality, q_max=quality) if adaptive and enc == "jpeg" else None
        self.quality = quality
        self.history = []  # строки статистики по секундам (dict) — для отчётов
        self.on_row = on_row  # вызывается с каждой строкой статистики (журнал CSV)
        # Фиксированный режим (--no-adaptive): качество не меняется ничем, кадр больше буфера платы пропускается
        # и считается (oversize) — иначе «фиксированное» q молча падало до Q_FLOOR
        self.fixed = self.ctl is None
        self._gap_base = None
        self._prev_dev = None  # прошлые накопительные счётчики STATS / DIAG платы — для приращений за секунду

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
        if self.scale == proto.FRAME_SCALE_3_2 and not caps.enc_mask & proto.CAPS_SCALE_3_2:
            self.log("[host] плата не растягивает ×1.5 (нужна прошивка 0.7+ на ESP32-C6 + шилд 3.5\") — шлю ×2")
            self.scale = 1
        self._lock = threading.Condition()
        self._acc = self._new_acc()
        self._cap_t = {}  # frame_id -> момент начала захвата (для e2e)
        self._pending = None  # (payload, enc, w, h, t_захвата) — самый свежий кадр, ждущий отправки
        self._last_send = 0.0
        self._sent_total = 0  # кадров отправлено за прогон (сверяется с DIAG.frames_rx платы)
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
            fw, fh = proto.scaled_src(caps.width, self.scale), proto.scaled_src(caps.height, self.scale)
            img = fit_frame(frame, fw, fh, self.mode, self.src.order)
            t2 = time.perf_counter()
            payload, enc = encode(img, self.enc, self.quality, self.subsampling, split, self.optimize)
            size0 = len(payload)
            fb_q = self.quality
            if self.fixed:
                # Фиксированный режим: базовое q не меняется; кадр, не влезший в буфер платы, пережимается с более
                # низким q только сам (до Q_FLOOR) и считается (fallback) — иначе он вовсе не показывался бы
                while enc != proto.ENC_RAW565 and len(payload) > caps.max_payload and fb_q > Q_FLOOR:
                    fb_q = max(Q_FLOOR, fb_q - Q_FALLBACK_STEP)
                    payload, enc = encode(img, self.enc, fb_q, self.subsampling, split, self.optimize)
                if fb_q < self.quality:
                    with self._lock:
                        self._acc["fb"] += 1
                        self._acc["fb_q"] = min(self._acc["fb_q"], fb_q)
            # Кадр больше буфера платы (ESP32 без PSRAM — 18 КБ на 480x320): снижать q, пока JPEG не влезет
            # (адаптивный режим: q снижается и дальше остаётся сниженным)
            while (not self.fixed and enc != proto.ENC_RAW565 and len(payload) > caps.max_payload
                   and self.quality > Q_FLOOR):
                self.quality = max(Q_FLOOR, self.quality - 10)
                if self.ctl:
                    self.ctl.q = self.quality
                payload, enc = encode(img, self.enc, self.quality, self.subsampling, split, self.optimize)
            if len(payload) > caps.max_payload:
                with self._lock:
                    self._acc["big"] += 1
                    self._acc["sizes"].append(size0)
                self.log(f"[host] кадр {len(payload)} Б больше буфера платы ({caps.max_payload} Б) при q{self.quality} — пропущен")
                next_t = self._pace(next_t, period)
                continue
            t3 = time.perf_counter()
            with self._lock:
                a = self._acc
                a["sizes"].append(len(payload))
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
                a["send_max"] = max(a.get("send_max", 0.0), t5 - t4)
            fid = (fid + 1) & 0xFFFF
            self._sent_total += 1

    @staticmethod
    def _new_acc():
        return dict(made=0, sent=0, skip=0, idle=0, bytes=0, cap=0.0, conv=0.0, enc=0.0, send=0.0, wait=0.0,
                    big=0, fb=0, fb_q=999, sizes=[])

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
        if len(cap_t) > 256:  # кадры без ACK (потеряны) не должны копиться вечно
            for k in sorted(cap_t, key=cap_t.get)[: len(cap_t) - 256]:
                del cap_t[k]
        dec = [a[0].decode_us for a in ok]
        k = max(acc["made"], 1)  # захват и кодек — на каждый подготовленный кадр, отправка — на отправленный
        ack_fps = len(ok) / dt
        wait_frac = acc["wait"] / dt
        busy = (acc["wait"] + acc["send"]) / dt  # занятость канала: отправка + ожидание окна
        sizes = acc["sizes"]
        loss = dev.take_counters()
        row = dict(
            t=time.time(), dt=dt,
            sent_fps=acc["sent"] / dt, kbps=acc["bytes"] / dt / 1024, ack_fps=ack_fps, q=self.quality,
            made=acc["made"], idle=acc["idle"], skip=acc["skip"], oversize=acc["big"], fallback=acc["fb"],
            fb_qmin=acc["fb_q"] if acc["fb"] else "",
            size_min=min(sizes) if sizes else 0, size_avg=sum(sizes) / len(sizes) if sizes else 0,
            size_max=max(sizes) if sizes else 0,
            drop=sum(1 for a in acks if a[0].status == proto.ACK_DROPPED),
            err=sum(1 for a in acks if a[0].status == proto.ACK_DECODE_ERROR),
            rxerr=sum(1 for a in acks if a[0].status == proto.ACK_RX_ERROR),
            expired=loss["expired"], lost_order=loss["lost_order"], nack=loss["nack"],
            lat_ms=1000 * sum(lat) / max(len(lat), 1),
            lat_max_ms=1000 * max(lat) if lat else 0,
            e2e_ms=1000 * sum(e2e) / max(len(e2e), 1),
            e2e_max_ms=1000 * max(e2e) if e2e else 0,
            dec_ms=sum(dec) / max(len(dec), 1) / 1000,
            free_bufs_min=min((a[0].free_bufs for a in ok), default=-1),
            wait=wait_frac, busy=busy, cpu=100 * cpu_s / dt / (os.cpu_count() or 1), cpu_core=100 * cpu_s / dt,
            cap=1000 * acc["cap"] / k, conv=1000 * acc["conv"] / k, enc=1000 * acc["enc"] / k,
            send=1000 * acc["send"] / max(acc["sent"], 1),
            send_max=1000 * acc.get("send_max", 0.0),
        )
        s = dev.stats
        dg = getattr(dev, "diag", None)
        if s:
            row.update(dev_fps=s.fps, dev_crc=s.crc_errors, dev_frm=s.framing_errors, dev_drop=s.frames_dropped,
                       udp_lost=s.udp_lost, heap=s.free_heap, dev_rx_kb=s.rx_bytes / 1024)
        if dg:
            row.update(dev_frames_rx=dg.frames_rx, dev_dec_err=dg.decode_errors, dev_fifo_ovf=dg.uart_fifo_ovf,
                       dev_ring_full=dg.uart_ring_full, dev_line_err=dg.uart_line_err, dev_nack=dg.nack_sent,
                       dev_ring_peak=dg.ring_peak, dev_proc_peak_us=dg.rx_proc_peak_us,
                       dev_min_heap=dg.min_free_heap, dev_largest=dg.largest_block, dev_wifi=dg.wifi_state,
                       dev_buf_kb=dg.buf_kb, dev_buf_flags=dg.buf_flags, dev_buf_largest_kb=dg.buf_largest_kb)
        # Приращения накопительных счётчиков платы за секунду: что именно потерялось в этой секунде
        cum = {n: row[n] for n in ("dev_crc", "dev_frm", "dev_frames_rx", "dev_fifo_ovf", "dev_ring_full",
                                    "dev_line_err", "dev_nack", "dev_dec_err") if n in row}
        prev = self._prev_dev
        for n, v in cum.items():
            row["d" + n[3:]] = v - prev[n] if prev and n in prev else 0
        self._prev_dev = cum
        row["sent_total"] = self._sent_total
        # Отправлено минус принято платой с начала прогона (±2 кадра в полёте): потери именно в канале
        if "dev_frames_rx" in row:
            if self._gap_base is None:
                self._gap_base = (self._sent_total, row["dev_frames_rx"])
            row["dev_rx_gap"] = (self._sent_total - self._gap_base[0]) - (row["dev_frames_rx"] - self._gap_base[1])
        else:
            row["dev_rx_gap"] = ""
        self.history.append(row)
        if self.on_row:
            self.on_row(row)
        self.log(
            f"[host] {row['sent_fps']:5.1f} fps {row['kbps']:6.1f} KB/s q{row['q']:<3} | ack {ack_fps:5.1f} "
            f"drop {row['drop']} err {row['err']} | e2e {row['e2e_ms']:5.1f} (max {row['e2e_max_ms']:5.1f}) "
            f"lat {row['lat_ms']:5.1f} dec {row['dec_ms']:4.1f} ms | busy {100 * busy:3.0f}% (wait {100 * wait_frac:3.0f}%) | "
            f"cap {row['cap']:4.1f} conv {row['conv']:4.1f} enc {row['enc']:4.1f} send {row['send']:4.1f} ms | "
            f"CPU {row['cpu']:4.1f}% ({row['cpu_core']:4.1f}% ядра) idle {acc['idle']} skip {acc['skip']}"
            + (f" | dev {s.fps:4.1f} fps crc {s.crc_errors} frm {s.framing_errors} udp_lost {s.udp_lost} heap {s.free_heap}" if s else "")
        )
        self.log(
            f"[loss] size {row['size_min']}/{row['size_avg']:.0f}/{row['size_max']} Б  oversize {row['oversize']}  "
            f"fallback {row['fallback']}" + (f" (q до {row['fb_qmin']})" if row["fallback"] else "") + "  "
            f"expired {row['expired']} lost_order {row['lost_order']} nack {row['nack']} rxerr {row['rxerr']}"
            + (f" | dev: Δcrc {row['d_crc']} Δfrm {row['d_frm']} Δfifo_ovf {row['d_fifo_ovf']} Δring_full {row['d_ring_full']} "
               f"Δline_err {row['d_line_err']} ring_peak {row['dev_ring_peak']} proc_peak {row['dev_proc_peak_us']}us "
               f"rx_gap {row['dev_rx_gap']} min_heap {row['dev_min_heap']}" if "dev_frames_rx" in row else "")
        )
        if self.ctl:
            self.quality = self.ctl.update(ack_fps, busy, dev_load=ack_fps * row["dec_ms"] / 1000,
                                           send=acc["send"] / dt)
