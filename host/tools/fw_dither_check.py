"""Что за прошивка снята с платы: строки espdisp и следы дизера в JPEGDEC (таблицы usDitherBN/usDitherR).

python host/tools/fw_dither_check.py dump.bin

Снять прошивку с C6 (COM9, раздел app0 с 0x10000):
  esptool --chip esp32c6 --port COM9 read-flash 0x10000 0x180000 dump.bin
usRangeTableR есть и в патченном JPEGDEC: дизер выдают только usDitherBN/usDitherR. app_desc у Arduino —
сборка ядра (arduino-lib-builder), а не дата прошивки. Подробно — docs/c6_pixel_accuracy.md.
"""
import re
import struct
import sys


def u16le(vals):
    return b"".join(struct.pack("<H", v) for v in vals)


SIGS = {
    # lib/JPEGDEC ветки c3-st7789-240: usDitherBN (порог синего шума в 1/4096) и usDitherR (32 нуля, затем ступени)
    "дизер JPEGDEC: синий шум usDitherBN": u16le([1058, 3202, 2006, 3570, 786, 2278]),
    "дизер JPEGDEC: таблица уровней usDitherR": u16le([0] * 8 + [0x0800, 0x1000, 0x1800, 0x2000, 0x2800]),
    # порог страницы (0..255) — если таблицу копировали байтами
    "порог страницы DITHER_T (байты)": bytes([66, 199, 125, 222, 49, 142, 86, 236]),
    # Байер 4×4 (ранний вариант дизера) — байтами или uint16
    "Байер 4×4 (байты)": bytes([0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5]),
    "Байер 4×4 (uint16)": u16le([0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5]),
    # стоковый JPEGDEC: usRangeTableR — по 8 одинаковых значений на уровень
    "стоковый JPEGDEC: usRangeTableR": u16le([0] * 8 + [0x0800] * 8 + [0x1000] * 8),
}


def main():
    sys.stdout.reconfigure(encoding="utf-8")
    data = open(sys.argv[1], "rb").read()
    i = data.find(struct.pack("<I", 0xABCD5432))
    if i >= 0:
        ver, name, tm, dt, idf = struct.unpack_from("32s32s16s16s32s", data, i + 16)
        c = lambda b: b.split(b"\0")[0].decode(errors="replace")
        print(f"app_desc: проект {c(name)!r}, версия {c(ver)!r}, собрано {c(dt)} {c(tm)}, IDF {c(idf)}")
    for s in sorted(set(re.findall(rb"espdisp [0-9][^\0]{0,20}", data))):
        print("строка:", s.decode(errors="replace"))
    for k, sig in SIGS.items():
        print(f"{k}: {'ЕСТЬ' if data.find(sig) >= 0 else 'нет'}")


if __name__ == "__main__":
    main()
