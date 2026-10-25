// Сверка web/espd.js с эталоном host/espdisp/proto.py: node web/tests/proto.test.mjs
// Векторы (web/tests/vectors.json) — генерируются Python-реализацией.
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import * as espd from "../espd.js";

const hex = (s) => Uint8Array.from(s.match(/../g) ?? [], (h) => parseInt(h, 16));
const toHex = (b) => Buffer.from(b).toString("hex");
const cases = JSON.parse(readFileSync(new URL("./vectors.json", import.meta.url)));

let n = 0;
for (const c of cases) {
  const p = hex(c.payload);
  const built = espd.build(c.type, p, { frameId: c.fid, w: c.w, h: c.h, enc: c.enc });
  assert.equal(toHex(built), c.built, `build type ${c.type} len ${p.length}`);
  // обратный путь: поток из двух пакетов, порезанный на куски
  const parser = new espd.StreamParser();
  const stream = new Uint8Array([...built, ...built]);
  const got = [];
  for (let i = 0; i < stream.length; i += 777) got.push(...parser.feed(stream.subarray(i, i + 777)));
  assert.equal(got.length, 2);
  assert.equal(toHex(got[0].payload), c.payload);
  assert.equal(got[0].frameId, c.fid);
  n++;
}
// битый CRC отбрасывается
const bad = espd.buildRaw(espd.PING, new Uint8Array([1, 2, 3]));
bad[17] ^= 1;
assert.equal(espd.parse(bad), null);
assert.equal(espd.crc32(new TextEncoder().encode("123456789")), 0xcbf43926);

// адаптивное качество — те же сценарии, что host/tests/test_adapt.py
let a = new espd.AdaptiveQuality(50, 95, 40, 95);
assert.deepEqual([0, 1, 2].map(() => a.update(30, 0.9)), [85, 75, 65]);
a = new espd.AdaptiveQuality(30, 95, 40, 95);
assert.deepEqual([0, 1, 2, 3].map(() => a.update(0, 0.97)), [95, 95, 95, 95]);
console.log(`OK: ${n} векторов + CRC/адаптация`);
