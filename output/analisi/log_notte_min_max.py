#!/usr/bin/env python3
"""Genera un log leggibile con minimo e massimo di ogni valore nella nottata."""
import csv
from datetime import datetime
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / "output" / "fusionmodule-daemon_2026-11-30_16-56-15_2ycE6v.csv"
START = datetime(2026, 11, 30, 22, 0, 0)
END = datetime(2026, 12, 1, 6, 0, 0)
OUTPUT = ROOT / "output" / "analisi" / "log_notte_min_max_2026-11-30_2026-12-01.log"


def main():
    stats = {}
    first = last = None
    with SOURCE.open(newline="", encoding="utf-8-sig") as file:
        reader = csv.DictReader(file)
        row = next(reader, None)
        while row is not None:
            ts = datetime.fromisoformat(row["timestamp"])
            if START <= ts < END and row["origine"] != "alarm" and not row["errore"]:
                try:
                    value = float(row["valore"])
                except ValueError:
                    value = None
                if value is not None:
                    key = (row["origine"], row["metrica"].replace("HUAWEI-ECC-MIB::", ""), row["unita"])
                    first = first or ts
                    last = ts
                    s = stats.setdefault(key, [value, ts, value, ts, 0.0, 0])
                    if value < s[0]:
                        s[0], s[1] = value, ts
                    if value > s[2]:
                        s[2], s[3] = value, ts
                    s[4] += value
                    s[5] += 1
            row = next(reader, None)

    lines = [
        "LOG NOTTATA - MINIMI E MASSIMI",
        f"Fonte    : {SOURCE.name}",
        f"Finestra : {START:%d/%m/%Y %H:%M} - {END:%d/%m/%Y %H:%M} (ora locale PC)",
        f"Campioni : {first:%d/%m %H:%M:%S} - {last:%d/%m %H:%M:%S}" if first else "Nessun campione",
        "",
        f"{'METRICA':<62}{'MIN':>11} {'ORA MIN':<15}{'MAX':>11} {'ORA MAX':<15}{'MEDIA':>11} {'N':>6}  UNITA",
        "-" * 140,
    ]
    for (origin, metric, unit), s in sorted(stats.items()):
        lines.append(
            f"{origin + '/' + metric:<62}{s[0]:>11.2f} {s[1]:%d/%m %H:%M:%S}  "
            f"{s[2]:>11.2f} {s[3]:%d/%m %H:%M:%S}  {s[4] / s[5]:>11.2f} {s[5]:>6}  {unit}"
        )
    OUTPUT.write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(OUTPUT, len(stats))


main()
