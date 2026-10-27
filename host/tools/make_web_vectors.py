"""Векторы для web/tests/proto.test.mjs из эталонной реализации host/espdisp/proto.py.

Запуск из папки host после изменения протокола: python tools/make_web_vectors.py
Пишет web/tests/vectors.json (пакеты COBS) и web/tests/udp_frag.json (FRAME, порезанный для UDP).
"""

import json
import os
import random
import sys

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))

from espdisp import proto  # noqa: E402

OUT = os.path.join(os.path.dirname(__file__), "..", "..", "web", "tests")


def main():
    rnd = random.Random(2)
    lengths = [0, 1, 254, 255, 300, 768] + [rnd.randrange(400, 3000) for _ in range(20)]
    cases = []
    for i, n in enumerate(lengths):
        ptype = rnd.randrange(1, 9)
        fid = rnd.randrange(0, 0x10000)
        w, h = (480, 320) if i % 2 else (160, 128)  # v2: размеры больше 255
        payload = bytes(rnd.choice([0, 1, 0xFF, rnd.randrange(256)]) for _ in range(n))
        built = proto.build(ptype, payload, fid, 0, 0, w, h, proto.ENC_JPEG)
        cases.append(dict(type=ptype, fid=fid, w=w, h=h, enc=proto.ENC_JPEG, payload=payload.hex(), built=built.hex()))
    with open(os.path.join(OUT, "vectors.json"), "w") as f:
        json.dump(cases, f)

    payload = bytes((i * 7 + 3) & 0xFF for i in range(3000))
    frames = [f.hex() for f in proto.build_udp_frame(payload, 513, 0, 0, 160, 128, proto.ENC_JPEG)]
    with open(os.path.join(OUT, "udp_frag.json"), "w") as f:
        json.dump(dict(payload=payload.hex(), frames=frames), f)
    print(f"{len(cases)} векторов, {len(frames)} UDP-фрагмента -> {os.path.normpath(OUT)}")


if __name__ == "__main__":
    main()
