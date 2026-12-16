#!/usr/bin/env python3
import csv
import math
import statistics
from collections import Counter
from datetime import datetime, timedelta
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont


ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / "output" / "fusionmodule-daemon_2026-11-30_16-56-15_2ycE6v.csv"
OUTPUT = Path(__file__).with_name("grafico_termico_2026-11-30_2330_2026-12-01_0030.png")
START = datetime(2026, 11, 30, 23, 30)
END = datetime(2026, 12, 1, 0, 30)
METRICS = {
    "HUAWEI-ECC-MIB::hwTempHumTempSensor.4123": ("ambiente", "C"),
    "HUAWEI-ECC-MIB::hwNetCol5000A010AverageReturnAirTemperature.4122": ("ritorno", "C"),
    "HUAWEI-ECC-MIB::hwNetCol5000A010PsuInputPower.4122": ("psu", "W"),
    "HUAWEI-ECC-MIB::hwUPS2000GAOutputActivePower.4118": ("ups1", "kW"),
    "HUAWEI-ECC-MIB::hwUPS2000GAOutputActivePower.4119": ("ups2", "kW"),
}
COLORS = {
    "ambiente": "#c43439",
    "ritorno": "#2363b5",
    "psu": "#b16400",
    "ups": "#743eb0",
}


def read_samples():
    samples = {}
    errors = Counter()
    before = SOURCE.stat()
    with SOURCE.open(newline="", encoding="utf-8-sig") as file:
        reader = csv.DictReader(file)
        if reader.fieldnames != ["timestamp", "origine", "metrica", "valore", "unita", "errore"]:
            raise ValueError("Intestazione CSV inattesa")
        for row in reader:
            if row["origine"] != "snmp" or row["metrica"] not in METRICS:
                continue
            timestamp = datetime.fromisoformat(row["timestamp"])
            if not START <= timestamp < END:
                continue
            name, unit = METRICS[row["metrica"]]
            sample = samples.setdefault(timestamp, {})
            if name in sample:
                raise ValueError(f"Campione duplicato: {timestamp} {name}")
            if row["errore"]:
                errors[(name, row["errore"])] += 1
                sample[name] = None
                continue
            if row["unita"] != unit:
                raise ValueError(f"Unita inattesa per {name}: {row['unita']}")
            value = float(row["valore"])
            if not math.isfinite(value):
                raise ValueError(f"Valore non finito per {name} alle {timestamp}")
            sample[name] = value
    after = SOURCE.stat()
    if (before.st_size, before.st_mtime_ns) != (after.st_size, after.st_mtime_ns):
        raise RuntimeError("Il CSV e cambiato durante la lettura")
    if not samples:
        raise ValueError("Nessun campione nella finestra richiesta")
    return sorted(samples.items()), errors


def values_for(sample, name):
    if name == "ups":
        first = sample.get("ups1")
        second = sample.get("ups2")
        return first + second if first is not None and second is not None else None
    return sample.get(name)


def axis_limits(values, step, zero=False):
    low = 0 if zero else math.floor(min(values) / step) * step - step
    high = math.ceil(max(values) / step) * step + (0 if zero else step)
    if high <= low:
        high = low + step
    return low, high


def build_plot(samples, errors):
    series = {name: [values_for(sample, name) for _, sample in samples]
              for name in COLORS}
    for name, values in series.items():
        if not any(value is not None for value in values):
            raise ValueError(f"Nessun valore valido per {name}")
    temperature_values = [value for name in ("ambiente", "ritorno")
                          for value in series[name] if value is not None]
    limits = {
        "temperature": axis_limits(temperature_values, 2),
        "psu": axis_limits([v for v in series["psu"] if v is not None], 50, zero=True),
        "ups": axis_limits([v for v in series["ups"] if v is not None], 0.1),
    }

    image = Image.new("RGB", (2300, 1360), "white")
    draw = ImageDraw.Draw(image)
    font = "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"
    bold_font = "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf"
    title = ImageFont.truetype(bold_font, 42)
    label = ImageFont.truetype(bold_font, 26)
    regular = ImageFont.truetype(font, 24)
    small = ImageFont.truetype(font, 20)
    left, top, right, bottom = 150, 300, 1740, 1120
    width, height = right - left, bottom - top

    draw.text((left, 35), "Temperatura e potenza a cavallo della mezzanotte",
              font=title, fill="#172333")
    draw.text((left, 100),
              "30 novembre 23:30 – 1 dicembre 00:30  |  Orario del computer  |  Campioni originali",
              font=regular, fill="#435166")
    legend = [
        ("ambiente", "Sensore ambiente 4123", 150, 160),
        ("ritorno", "Ritorno aria 4122", 870, 160),
        ("psu", "Potenza PSU 4122", 150, 205),
        ("ups", "Potenza UPS 4118 + 4119", 870, 205),
    ]
    for name, text, x, y in legend:
        draw.line((x, y + 13, x + 65, y + 13), fill=COLORS[name], width=6)
        draw.text((x + 80, y), text, font=regular, fill="#172333")

    draw.text((left, 255), "Temperatura (°C)", font=label, fill="#284c7d")
    draw.text((right + 20, 255), "PSU (W)", font=label, fill=COLORS["psu"])
    draw.text((right + 205, 255), "UPS (kW)", font=label, fill=COLORS["ups"])
    draw.rectangle((left, top, right, bottom), fill="#fafbfc", outline="#9ba8b5", width=2)

    def ypos(value, bounds):
        low, high = bounds
        return bottom - (value - low) / (high - low) * height

    for tick in range(7):
        fraction = tick / 6
        y = bottom - fraction * height
        draw.line((left, y, right, y), fill="#e1e6eb", width=1)
        for name, x, color, decimals in [
            ("temperature", left - 12, "#284c7d", 1),
            ("psu", right + 12, COLORS["psu"], 0),
            ("ups", right + 205, COLORS["ups"], 2),
        ]:
            low, high = limits[name]
            text = f"{low + fraction * (high - low):.{decimals}f}"
            draw.text((x, y), text, font=small, fill=color,
                      anchor="rm" if name == "temperature" else "lm")

    for minute in range(0, 61, 10):
        x = left + minute / 60 * width
        color = "#7b8795" if minute == 30 else "#e1e6eb"
        draw.line((x, top, x, bottom), fill=color, width=2 if minute == 30 else 1)
        draw.text((x, bottom + 15), (START + timedelta(minutes=minute)).strftime("%H:%M"),
                  font=regular, fill="#435166", anchor="mt")
    draw.text((left + width / 2, bottom + 60), "Ora locale del campione",
              font=regular, fill="#435166", anchor="mt")

    for name, values in series.items():
        bounds = limits["temperature" if name in ("ambiente", "ritorno") else name]
        segment = []
        previous = None
        for (timestamp, _), value in zip(samples, values):
            if value is None or (previous is not None and
                                 (timestamp - previous).total_seconds() > 2.5):
                if len(segment) > 1:
                    draw.line(segment, fill=COLORS[name], width=4)
                segment = []
            if value is not None:
                x = left + (timestamp - START).total_seconds() / (END - START).total_seconds() * width
                segment.append((x, ypos(value, bounds)))
            previous = timestamp
        if len(segment) > 1:
            draw.line(segment, fill=COLORS[name], width=4)

    draw.text((left, 1240),
              "PSU e UPS usano scale diverse dalle temperature. La somma UPS non prova da sola il carico IT netto.",
              font=small, fill="#435166")
    draw.text((left, 1275),
              f"Finestra [23:30, 00:30): {len(samples)} campioni; errori SNMP: {sum(errors.values())}.",
              font=small, fill="#435166")
    image.save(OUTPUT, format="PNG")


def report(samples, errors):
    for name in COLORS:
        values = [(timestamp, values_for(sample, name)) for timestamp, sample in samples]
        values = [(timestamp, value) for timestamp, value in values if value is not None]
        missing = len(samples) - len(values)
        minimum = min(values, key=lambda item: item[1])
        maximum = max(values, key=lambda item: item[1])
        print(f"{name}: validi={len(values)}, mancanti={missing}, min={minimum}, max={maximum}")
        for label, start, end in [
            ("23:55-00:00", datetime(2026, 11, 30, 23, 55), datetime(2026, 12, 1, 0, 0)),
            ("00:00-00:05", datetime(2026, 12, 1, 0, 0), datetime(2026, 12, 1, 0, 5)),
        ]:
            window = [value for timestamp, value in values if start <= timestamp < end]
            if not window:
                raise ValueError(f"Nessun valore {name} nella finestra {label}")
            print(f"  {label}: media={statistics.mean(window):.4f}, mediana={statistics.median(window):.4f}")
    for (name, error), count in errors.items():
        print(f"Errore SNMP {name}: {error} ({count} campioni)")
    print(f"Grafico: {OUTPUT}")


def main():
    samples, errors = read_samples()
    build_plot(samples, errors)
    report(samples, errors)


if __name__ == "__main__":
    main()
