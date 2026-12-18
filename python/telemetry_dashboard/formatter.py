"""Composizione dei messaggi Telegram a partire da un campione.

Ogni funzione restituisce il testo esatto inviato in chat: righe nel formato
``etichetta: valore unità`` e intestazioni di sezione, come nel programma C.
"""

from __future__ import annotations

import math
import os

from . import config
from .csv_reader import CsvError, Sample, Value, format_alarm_entry, parse_csv_line


def _row(label: str, value: str, unit: str = "") -> str:
    line = f"{label}: {value}"
    if unit:
        line += f" {unit}"
    return line + "\n"


def _value_row(label: str, value: Value) -> str:
    if not value.available:
        return _row(label, "n.d.")
    unit = "°C" if value.unit == "C" else value.unit
    try:
        number = float(value.value)
    except ValueError:
        return _row(label, "n.d.")
    return _row(label, f"{number:.2f}", unit)


def _state_row(sensor: int, value: Value) -> str:
    if not value.available:
        return _row(config.SENSOR_LABELS[sensor], "n.d.")
    name = "sconosciuto"
    code = 0
    # Il daemon scrive i valori in forma decimale, es. "2.000000".
    try:
        number = float(value.value)
    except ValueError:
        number = 0.0
    if math.isfinite(number) and number.is_integer():
        code = int(number)
    for first, end, names in config.STATE_GROUPS:
        if first <= sensor < end and 1 <= code <= len(names):
            name = names[code - 1]
    return _row(config.SENSOR_LABELS[sensor], name)


def _sensors(sample: Sample, first: int, end: int) -> list[str]:
    lines: list[str] = []
    for sensor in range(first, end):
        value = sample.values[sensor + config.SYSTEM_METRIC_COUNT]
        if value.unit == "state":
            lines.append(_state_row(sensor, value))
        else:
            lines.append(_value_row(config.SENSOR_LABELS[sensor], value))
    return lines


def _system(sample: Sample) -> list[str]:
    return [
        "🖥 SISTEMA LOCALE\n",
        _value_row("CPU", sample.values[config.SYSTEM_CPU]),
        _value_row("I/O dischi", sample.values[config.SYSTEM_IO]),
    ]


def _temperatures(sample: Sample) -> list[str]:
    return [
        "🌡 TEMPERATURE\n",
        *_sensors(sample, 0, config.SENSOR_PSU_START),
        *_sensors(sample, config.SENSOR_ENVIRONMENT_START, config.SENSOR_UPS_START),
        *_sensors(
            sample,
            config.SENSOR_UPS_TEMPERATURE_START,
            config.SENSOR_UPS_ELECTRICAL_START,
        ),
    ]


def _power(sample: Sample) -> list[str]:
    return [
        "⚡ ALIMENTAZIONE\n",
        *_sensors(sample, config.SENSOR_PSU_START, config.SENSOR_ENVIRONMENT_START),
        *_sensors(sample, config.SENSOR_UPS_START, config.SENSOR_SECURITY_START),
        *_sensors(sample, config.SENSOR_UPS_ELECTRICAL_START, config.SENSOR_UPS_BATTERY_START),
    ]


def _security(sample: Sample) -> list[str]:
    return [
        "🛡 SICUREZZA E UPS\n",
        *_sensors(sample, config.SENSOR_SECURITY_START, config.SENSOR_UPS_TEMPERATURE_START),
        "\n",
        *_battery(sample),
    ]


def _battery(sample: Sample) -> list[str]:
    return [
        "🔋 BATTERIE UPS\n",
        *_sensors(sample, config.SENSOR_UPS_BATTERY_START, config.SENSOR_COUNT),
    ]


def _alarm_count(label: str, value: Value) -> str:
    if not value.available:
        return _row(label, "n.d.")
    try:
        number = float(value.value)
    except ValueError:
        return _row(label, "n.d.")
    return _row(label, f"{number:.0f}")


_VIEW_SECTIONS = {
    config.VIEW_TEMPERATURE: _temperatures,
    config.VIEW_POWER: _power,
    config.VIEW_SECURITY: _security,
    config.VIEW_SYSTEM: _system,
}


def format_dashboard(sample: Sample) -> str:
    """Messaggio completo con tutte le sezioni e i conteggi degli allarmi."""
    start = config.ALARM_COUNT_START
    parts = [
        f"📊 FUSIONMODULE 800\nCampione: {sample.timestamp}\n\n",
        *_system(sample),
        "\n",
        *_temperatures(sample),
        "\n",
        *_power(sample),
        "\n",
        *_security(sample),
        "\n",
        "🚨 ALLARMI ATTIVI\n",
        _alarm_count("Critical", sample.values[start]),
        _alarm_count("Major", sample.values[start + 1]),
        _alarm_count("Minor", sample.values[start + 2]),
    ]
    return "".join(parts)


def format_live_view(view: str, sample: Sample | None, have_sample: bool) -> str:
    """Messaggio di una vista di categoria, oppure l'avviso di campione assente."""
    if not have_sample or sample is None:
        return "⌛ Campione non ancora disponibile; la vista si aggiornera automaticamente."
    section = _VIEW_SECTIONS.get(view)
    if section is None:
        raise ValueError("Vista dashboard non valida.")
    header = f"📊 FUSIONMODULE 800\nCampione: {sample.timestamp}\n\n"
    return header + "".join(section(sample))


def _read_system_text(path: str) -> str | None:
    try:
        with open(path, "r", encoding="ascii", errors="strict") as source:
            return source.read(4096)
    except (OSError, UnicodeDecodeError):
        return None


def parse_cpu_max(text: str, ncpu: int) -> int | None:
    """Percentuale della capacità totale descritta da una riga di cpu.max."""
    parts = text.split()
    if len(parts) < 2:
        return None
    try:
        period = int(parts[1])
    except ValueError:
        return None
    if period <= 0 or ncpu <= 0:
        return None
    if parts[0] == "max":
        return config.CPU_LIMIT_NORMAL
    try:
        quota = int(parts[0])
    except ValueError:
        return None
    if quota <= 0:
        return None
    capacity = period * ncpu
    return (quota * 100 + capacity // 2) // capacity


def parse_cpu_stat(text: str) -> tuple[int, int]:
    """Numero di rallentamenti e tempo totale di sospensione in microsecondi."""
    values: dict[str, int] = {}
    for line in text.splitlines():
        name, _sep, raw = line.partition(" ")
        if raw.isdigit():
            values[name] = int(raw)
    return values.get("nr_throttled", 0), values.get("throttled_usec", 0)


def cpu_limit_level_name(percent: int) -> str:
    if percent >= config.CPU_LIMIT_NORMAL:
        return "nessun limite"
    if percent >= config.CPU_LIMIT_LIGHT:
        return "limitazione leggera"
    if percent >= config.CPU_LIMIT_MEDIUM:
        return "limitazione media"
    return "limitazione alta"


def _online_cpu_count() -> int:
    try:
        return os.cpu_count() or 1
    except (OSError, AttributeError):  # pragma: no cover - os.cpu_count non fallisce qui
        return 1


def format_cpu_limit(
    sample: Sample | None,
    have_sample: bool,
    cpu_sensor_oid: str,
    cpu_max_path: str = config.CPU_LIMIT_MAX_PATH,
    cpu_stat_path: str = config.CPU_LIMIT_STAT_PATH,
) -> str:
    """Risposta a /limitazione: livello applicato, rallentamenti e temperatura."""
    ncpu = _online_cpu_count()
    lines = ["🚦 LIMITAZIONE CPU\n"]
    max_text = _read_system_text(cpu_max_path)
    percent = parse_cpu_max(max_text, ncpu) if max_text is not None else None
    if percent is None:
        lines.append(_row("Livello", "n.d."))
    else:
        lines.append(_row("Livello", cpu_limit_level_name(percent)))
        lines.append(_row("Processi utente", f"{percent}% ({percent / 100.0 * ncpu:.2f} CPU su {ncpu})"))

    stat_text = _read_system_text(cpu_stat_path)
    if stat_text is not None:
        throttled, usec = parse_cpu_stat(stat_text)
        lines.append(_row("Rallentamenti", f"{throttled} volte, {usec / 1000000.0:.2f} s"))

    if have_sample and sample is not None:
        sensor = config.cpu_state_sensor_index(cpu_sensor_oid)
        if sensor >= 0:
            lines.append(
                _value_row(
                    config.SENSOR_LABELS[sensor],
                    sample.values[sensor + config.SYSTEM_METRIC_COUNT],
                )
            )
    return "".join(lines)


def split_message(text: str, limit: int = config.MESSAGE_LIMIT_BYTES) -> list[str]:
    """Suddivide un testo troppo lungo in messaggi, spezzando solo tra un evento e l'altro.

    Ogni pezzo resta sotto il limite in byte UTF-8 e il separatore "\\n\\n" viene
    incluso nel pezzo precedente quando entra nel limite; l'unione dei pezzi
    restituisce il testo originale.
    """
    if len(text.encode("utf-8")) <= limit:
        return [text]
    parts: list[str] = []
    cursor = 0
    length = len(text)
    while cursor < length:
        end = length
        while end > cursor and len(text[cursor:end].encode("utf-8")) > limit:
            boundary = text.rfind("\n\n", cursor, end)
            if boundary < cursor:
                raise ValueError("Messaggio troppo lungo per Telegram.")
            with_separator = boundary + 2
            if len(text[cursor:with_separator].encode("utf-8")) <= limit:
                end = with_separator
                break
            end = boundary
        if end <= cursor:
            raise ValueError("Messaggio troppo lungo per Telegram.")
        parts.append(text[cursor:end])
        cursor = end
    return parts


def format_alarm_history_text(csv_path: str) -> str:
    """Storico degli ultimi allarmi, pronto da inviare (vedi csv_reader)."""
    from .csv_reader import format_alarm_history

    return format_alarm_history(csv_path)


__all__ = [
    "CsvError",
    "Sample",
    "Value",
    "format_alarm_entry",
    "format_alarm_history_text",
    "format_cpu_limit",
    "format_dashboard",
    "format_live_view",
    "parse_cpu_max",
    "parse_cpu_stat",
    "parse_csv_line",
    "split_message",
]
