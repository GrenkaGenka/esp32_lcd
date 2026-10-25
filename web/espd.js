// Протокол ESPD v1 для браузера — пара к include/proto.h и host/espdisp/proto.py (менять синхронно!).
// Пакет = заголовок 16 Б + payload + CRC32 (zlib, LE, по заголовку и payload); на serial — COBS + 0x00.

export const HELLO = 1, CAPS = 2, FRAME = 3, ACK = 4, STATS = 5, CONFIG = 6, PING = 7, PONG = 8;
export const ENC_RAW565 = 0, ENC_JPEG = 1;
export const ACK_OK = 0, ACK_DECODE_ERROR = 1, ACK_DROPPED = 2;
const HDR_SIZE = 16;

const CRC_TABLE = (() => {
  const t = new Uint32Array(256);
  for (let n = 0; n < 256; n++) {
    let c = n;
    for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1;
    t[n] = c >>> 0;
  }
  return t;
})();

export function crc32(buf, crc = 0) {
  crc = ~crc >>> 0;
  for (let i = 0; i < buf.length; i++) crc = CRC_TABLE[(crc ^ buf[i]) & 0xff] ^ (crc >>> 8);
  return ~crc >>> 0;
}

export function cobsEncode(data) {
  const out = new Uint8Array(data.length + Math.ceil(data.length / 254) + 2);
  let o = 0, codeAt = o++, code = 1;
  for (let i = 0; i < data.length; i++) {
    if (data[i] === 0) {
      out[codeAt] = code; codeAt = o++; code = 1;
    } else {
      out[o++] = data[i]; code++;
      if (code === 0xff) { out[codeAt] = code; codeAt = o++; code = 1; }
    }
  }
  out[codeAt] = code;
  return out.subarray(0, o);
}

export function cobsDecode(enc) {
  const out = new Uint8Array(enc.length);
  let i = 0, o = 0;
  while (i < enc.length) {
    const code = enc[i++];
    if (code === 0 || i + code - 1 > enc.length) return null;
    for (let k = 1; k < code; k++) out[o++] = enc[i++];
    if (code < 0xff && i < enc.length) out[o++] = 0;
  }
  return out.subarray(0, o);
}

/** Пакет без обрамления: hdr + payload + crc. */
export function buildRaw(type, payload = new Uint8Array(0), { frameId = 0, x = 0, y = 0, w = 0, h = 0, enc = 0, flags = 0 } = {}) {
  const buf = new Uint8Array(HDR_SIZE + payload.length + 4);
  const dv = new DataView(buf.buffer);
  buf[0] = 0x45; buf[1] = 0x44; buf[2] = 1; buf[3] = type;  // 'E' 'D', версия
  dv.setUint16(4, frameId & 0xffff, true);
  buf[6] = 0; buf[7] = 1;  // frag_idx, frag_cnt — на serial кадр целиком
  buf[8] = x; buf[9] = y; buf[10] = w; buf[11] = h; buf[12] = enc; buf[13] = flags;
  dv.setUint16(14, payload.length, true);
  buf.set(payload, HDR_SIZE);
  dv.setUint32(HDR_SIZE + payload.length, crc32(buf.subarray(0, HDR_SIZE + payload.length)), true);
  return buf;
}

/** Пакет для serial: COBS(...) + 0x00. */
export function build(type, payload, opts) {
  const c = cobsEncode(buildRaw(type, payload, opts));
  const out = new Uint8Array(c.length + 1);
  out.set(c);
  return out;
}

export function parse(raw) {
  if (!raw || raw.length < HDR_SIZE + 4) return null;
  const dv = new DataView(raw.buffer, raw.byteOffset, raw.byteLength);
  const n = raw.length - 4;
  if (crc32(raw.subarray(0, n)) !== dv.getUint32(n, true)) return null;
  if (raw[0] !== 0x45 || raw[1] !== 0x44 || raw[2] !== 1 || HDR_SIZE + dv.getUint16(14, true) !== n) return null;
  return {
    type: raw[3], frameId: dv.getUint16(4, true), x: raw[8], y: raw[9], w: raw[10], h: raw[11],
    enc: raw[12], flags: raw[13], payload: raw.subarray(HDR_SIZE, n),
  };
}

const cstr = (b) => new TextDecoder().decode(b.subarray(0, b.indexOf(0) < 0 ? b.length : b.indexOf(0)));
const view = (p) => new DataView(p.buffer, p.byteOffset, p.byteLength);

export function parseCaps(p) {
  const d = view(p);
  return {
    width: d.getUint16(0, true), height: d.getUint16(2, true), rotation: p[4], encMask: p[5], rxBuffers: p[6],
    maxPayload: d.getUint32(8, true), profile: cstr(p.subarray(12, 36)), firmware: cstr(p.subarray(36, 52)),
  };
}

export function parseAck(p) {
  const d = view(p);
  return { frameId: d.getUint16(0, true), status: p[2], freeBufs: p[3], decodeUs: d.getUint32(4, true) };
}

export function parseStats(p) {
  const d = view(p);
  const u = (i) => d.getUint32(i * 4, true);
  return {
    uptimeMs: u(0), framesShown: u(1), framesDropped: u(2), crcErrors: u(3), framingErrors: u(4),
    rxBytes: u(5), freeHeap: u(6), fps: d.getUint16(28, true) / 100, udpLost: d.getUint16(30, true),
  };
}

/** Режет поток байт по 0x00 и отдаёт разобранные пакеты; мусор (логи) считается в bad. */
export class StreamParser {
  constructor() { this.buf = new Uint8Array(0); this.bad = 0; }
  *feed(data) {
    const b = new Uint8Array(this.buf.length + data.length);
    b.set(this.buf); b.set(data, this.buf.length);
    let start = 0;
    for (let z = b.indexOf(0, start); z >= 0; z = b.indexOf(0, start)) {
      const chunk = b.subarray(start, z);
      start = z + 1;
      if (!chunk.length) continue;
      const pkt = parse(cobsDecode(chunk));
      if (pkt) yield pkt; else this.bad++;
    }
    this.buf = b.slice(start);
  }
}

/** Связь по Web Serial: HELLO/CAPS, ACK-окно, STATS. Пара к host/espdisp/link.py (SerialLink). */
export class SerialLink {
  constructor(port, log = console.log) {
    this.port = port; this.log = log;
    this.caps = null; this.stats = null;
    this.inflight = new Map();  // frameId -> время отправки
    this.acks = [];             // {ack, lat (мс от отправки), at (время прихода)}
    this.alive = false;
    this.expireMs = 500;
  }

  async connect(timeoutMs = 5000) {
    await this.port.open({ baudRate: 115200, bufferSize: 65536 });
    // DTR/RTS при открытии не трогаем: Chrome открывает порт с DTR=1, RTS=1, а сочетание DTR=0 + RTS=1
    // на USB Serial/JTAG — сброс чипа. setSignals снимает сначала DTR, затем RTS → плата перезагружалась
    // и пропадала с USB (проверено pyserial: uptime обнулялся). Прошивке состояние линий не важно.
    this.writer = this.port.writable.getWriter();
    this.alive = true;
    this.readLoop = this._reader();
    const end = performance.now() + timeoutMs;
    while (performance.now() < end) {
      const got = this._waitCaps(500);
      await this.send(build(HELLO));
      if (await got) return this.caps;
    }
    await this.close();
    throw new Error("устройство не ответило CAPS");
  }

  _waitCaps(ms) {
    return new Promise((resolve) => {
      const t = setTimeout(() => { this._capsWaiter = null; resolve(false); }, ms);
      this._capsWaiter = () => { clearTimeout(t); this._capsWaiter = null; resolve(true); };
    });
  }

  async configRotation(rot) {
    const got = this._waitCaps(2000);
    await this.send(build(CONFIG, new Uint8Array([rot, 0, 0, 0])));
    await got;
    return this.caps;
  }

  async send(bytes) {
    try {
      await this.writer.write(bytes);  // ждёт, пока данные уйдут в порт — естественное обратное давление
    } catch (e) {
      this.alive = false;
      throw e;
    }
  }

  async sendFrame(frameId, payload, w, h, enc) {
    const pkt = build(FRAME, payload, { frameId, w, h, enc });
    this.inflight.set(frameId & 0xffff, performance.now());
    await this.send(pkt);
    return pkt.length;
  }

  /** Ждать, пока «в полёте» меньше window кадров. */
  async waitWindow(window) {
    while (this.alive) {
      const now = performance.now();
      for (const [fid, t] of this.inflight) if (now - t > this.expireMs) this.inflight.delete(fid);
      if (this.inflight.size < window) return true;
      // ждём ACK событием; таймер — только чтобы списать потерянный ACK
      await new Promise((r) => { this._ackWake = r; setTimeout(r, this.expireMs / 4); });
    }
    return false;
  }

  takeAcks() { const a = this.acks; this.acks = []; return a; }

  async _reader() {
    const parser = new StreamParser();
    this.reader = this.port.readable.getReader();
    try {
      for (;;) {
        const { value, done } = await this.reader.read();
        if (done) break;
        for (const pkt of parser.feed(value)) this._handle(pkt);
      }
    } catch (e) {
      if (this.alive) this.log(`чтение: ${e.message}`);
    } finally {
      this.alive = false;
      this.reader.releaseLock();
    }
  }

  _handle(pkt) {
    if (pkt.type === CAPS) {
      this.caps = parseCaps(pkt.payload);
      if (this._capsWaiter) this._capsWaiter();
    } else if (pkt.type === ACK) {
      const ack = parseAck(pkt.payload);
      const t = this.inflight.get(ack.frameId);
      this.inflight.delete(ack.frameId);
      const at = performance.now();
      this.acks.push({ ack, lat: t ? at - t : null, at });
      this._ackWake?.();
    } else if (pkt.type === STATS) {
      this.stats = parseStats(pkt.payload);
    }
  }

  async close() {
    this.alive = false;
    try { await this.reader?.cancel(); } catch {}
    try { await this.readLoop; } catch {}
    try { this.writer?.releaseLock(); } catch {}
    // При закрытии Windows снимает обе линии; сняв сначала RTS, затем DTR, обходим DTR=0 + RTS=1 (сброс)
    try { await this.port.setSignals({ requestToSend: false }); } catch {}
    try { await this.port.setSignals({ dataTerminalReady: false }); } catch {}
    try { await this.port.close(); } catch {}
  }
}

/** Адаптивное качество — копия host/espdisp/adapt.py (q в 0..100). */
export class AdaptiveQuality {
  constructor(target, qStart = 92, qMin = 40, qMax = 92, busyHi = 0.85, busyLo = 0.6, calmSecs = 3) {
    Object.assign(this, { target, q: qStart, qMin, qMax, busyHi, busyLo, calmSecs, calm: 0 });
  }
  update(ackedFps, busy) {
    if (ackedFps === 0) { this.calm = 0; return this.q; }
    const behind = this.target > 0 && ackedFps < 0.9 * this.target;
    if (busy > this.busyHi || (behind && busy > this.busyLo)) {
      const step = this.target && ackedFps < 0.7 * this.target ? 10 : 5;
      this.q = Math.max(this.qMin, this.q - step);
      this.calm = 0;
    } else if (busy < this.busyLo) {
      if (++this.calm >= this.calmSecs && this.q < this.qMax) this.q = Math.min(this.qMax, this.q + 2);
    } else {
      this.calm = 0;
    }
    return this.q;
  }
}
