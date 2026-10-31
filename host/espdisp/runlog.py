"""Журнал прогона: текстовый (всё, что печатает хост) и CSV (строка на секунду) в logs/ — после прогона можно
разобрать провалы (host/tools/summarize_log.py), а не вспоминать, что было в консоли."""

import csv
import datetime
import os
import subprocess
import sys
from pathlib import Path

DEFAULT_DIR = Path(__file__).resolve().parents[2] / "logs"


def git_rev():
    try:
        root = Path(__file__).resolve().parents[2]
        rev = subprocess.run(["git", "-C", str(root), "rev-parse", "--short", "HEAD"], capture_output=True, text=True,
                             timeout=3).stdout.strip()
        dirty = subprocess.run(["git", "-C", str(root), "status", "--porcelain"], capture_output=True, text=True,
                               timeout=3).stdout.strip()
        return rev + ("+изменения" if dirty else "")
    except Exception:
        return "?"


class RunLog:
    """log(msg) — в консоль и в .log; row(dict) — строка в .csv (колонки — по первой строке)."""

    def __init__(self, directory=None, tag=""):
        d = Path(directory) if directory else DEFAULT_DIR
        d.mkdir(parents=True, exist_ok=True)
        stamp = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
        base = d / (f"{stamp}_{tag}" if tag else stamp)
        self.path_log, self.path_csv = base.with_suffix(".log"), base.with_suffix(".csv")
        self._log = open(self.path_log, "w", encoding="utf-8", buffering=1)
        self._csv = open(self.path_csv, "w", encoding="utf-8", newline="", buffering=1)
        self._w = None
        self.log(f"[run] {stamp} git {git_rev()} python {sys.version.split()[0]} argv: {' '.join(sys.argv)}")

    def log(self, msg=""):
        print(msg, flush=True)
        try:
            self._log.write(f"{datetime.datetime.now().strftime('%H:%M:%S.%f')[:-3]} {msg}\n")
        except (ValueError, OSError):
            pass

    def row(self, row):
        try:
            if self._w is None:
                self._w = csv.DictWriter(self._csv, fieldnames=list(row), extrasaction="ignore")
                self._w.writeheader()
            self._w.writerow({k: (round(v, 3) if isinstance(v, float) else v) for k, v in row.items()})
        except (ValueError, OSError):
            pass

    def close(self):
        for f in (self._log, self._csv):
            try:
                f.close()
            except OSError:
                pass
