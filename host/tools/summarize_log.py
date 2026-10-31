"""Сводка по CSV-журналам прогонов (logs/*.csv): fps, провалы, потери канала.

  python host/tools/summarize_log.py logs/20261030_*.csv
"""
import csv
import statistics
import sys

SUM = ["oversize", "expired", "lost_order", "nack", "rxerr", "idle", "d_crc", "d_frm", "d_fifo_ovf", "d_ring_full",
       "d_line_err", "d_nack", "d_dec_err", "drop", "err"]


def num(r, k):
    try:
        return float(r.get(k, ""))
    except ValueError:
        return 0.0


def summarize(path):
    rows = list(csv.DictReader(open(path, encoding="utf-8")))[1:]  # первая секунда — разгон
    if not rows:
        return f"{path}: нет данных"
    ack = [num(r, "ack_fps") for r in rows]
    mean = statistics.mean(ack)
    srt = sorted(ack)
    p5 = srt[max(0, int(len(srt) * 0.05) - 0)]
    low3 = sum(a < 3 for a in ack)
    half = sum(a < 0.5 * mean for a in ack)
    tot = {k: sum(num(r, k) for r in rows) for k in SUM}
    size_avg = statistics.mean(num(r, "size_avg") for r in rows)
    size_max = max(num(r, "size_max") for r in rows)
    kbps = statistics.mean(num(r, "kbps") for r in rows)
    heap = min((num(r, "dev_min_heap") for r in rows if r.get("dev_min_heap")), default=0)
    heap_now = num(rows[-1], "heap")
    gap = rows[-1].get("dev_rx_gap", "")
    out = [
        f"{path}",
        f"  секунд {len(rows)}  ack_fps: среднее {mean:.1f}  мин {min(ack):.0f}  p5 {p5:.0f}  макс {max(ack):.0f}  "
        f"секунд <3 fps: {low3}  <50% среднего: {half}",
        f"  канал {kbps:.0f} КБ/с  кадр средний {size_avg:.0f} Б, макс {size_max:.0f} Б  кучa сейчас {heap_now:.0f} (мин {heap:.0f})",
        "  потери: " + "  ".join(f"{k}={tot[k]:.0f}" for k in SUM if tot[k]) + f"  rx_gap(последний)={gap}",
    ]
    return "\n".join(out)


if __name__ == "__main__":
    for p in sys.argv[1:]:
        print(summarize(p))
