"""Lettura incrementale del CSV dei campioni e del log degli eventi allarmi.

Il daemon scrive il CSV un campione per volta e lo rende visibile con un flush
a fine ciclo. Qui il file viene letto in modo incrementale, una riga alla
volta: una riga senza terminatore di fine riga è ancora in scrittura e viene
riletta al controllo successivo.
"""

from __future__ import annotations

import math
import os
import stat
from collections import deque
from dataclasses import dataclass, field

from . import config

CURRENT_EVENT_PREFIX = "Inizio ECC800: "
MONITOR_EVENT_PREFIX = "Monitoraggio ECC800: "
_CSV_HEADER_BYTES = config.CSV_HEADER.encode("utf-8")


class CsvError(Exception):
    """CSV non valido o troncato: la dashboard deve fermarsi."""


class EventError(Exception):
    """Riga del log eventi non valida o non associabile al CSV."""


@dataclass
class Value:
    """Valore e unità di una metrica; available è falso se non disponibile."""

    value: str = ""
    unit: str = ""
    available: bool = False


@dataclass
class Sample:
    """Istante e metriche di un campione completo."""

    timestamp: str = ""
    values: list[Value] = field(
        default_factory=lambda: [Value() for _ in range(config.SAMPLE_VALUE_COUNT)]
    )


def parse_csv_line(line: str) -> list[str]:
    """Separa i sei campi quotati di una riga CSV, gestendo le virgolette raddoppiate."""
    fields: list[str] = []
    cursor = 0
    length = len(line)

    for index in range(config.CSV_FIELD_COUNT):
        if cursor >= length or line[cursor] != '"':
            raise CsvError("campo CSV non racchiuso tra virgolette")
        cursor += 1
        chars: list[str] = []
        closed = False
        while cursor < length:
            char = line[cursor]
            if char == '"':
                cursor += 1
                if cursor < length and line[cursor] == '"':
                    chars.append('"')
                    cursor += 1
                    continue
                closed = True
                break
            chars.append(char)
            cursor += 1
        if not closed:
            raise CsvError("virgoletta CSV non chiusa")
        expected = "\n" if index + 1 == config.CSV_FIELD_COUNT else ","
        if cursor >= length or line[cursor] != expected:
            raise CsvError("separatore CSV non valido")
        fields.append("".join(chars))
        cursor += 1

    if cursor != length:
        raise CsvError("caratteri extra a fine riga CSV")
    return fields


def _validate_alarm_row(fields: list[str]) -> bool:
    valid_event = fields[config.CSV_METRIC] in ("NUOVO", "RIENTRATO")
    return valid_event and bool(fields[config.CSV_VALUE]) and not fields[config.CSV_ERROR]


def _parse_sample_value(fields: list[str], target: Value) -> bool:
    error = fields[config.CSV_ERROR]
    raw_value = fields[config.CSV_VALUE]
    if error:
        return raw_value == ""

    if not raw_value or "_" in raw_value or raw_value != raw_value.lstrip():
        return False
    try:
        number = float(raw_value)
    except ValueError:
        return False
    if not math.isfinite(number):
        return False

    target.value = raw_value
    target.unit = fields[config.CSV_UNIT]
    target.available = True
    return True


class CsvReader:
    """Legge il CSV riga per riga e restituisce l'ultimo campione completo."""

    def __init__(self) -> None:
        self.current: Sample | None = None
        self.next_row: int = 0
        self.latest: Sample | None = None

    def read_available(self, source) -> bool:
        """Legge le righe nuove; restituisce True se è arrivato almeno un campione."""
        position = source.tell()
        try:
            info = os.fstat(source.fileno())
        except (OSError, AttributeError, ValueError):
            info = None
        if info is not None and stat.S_ISREG(info.st_mode) and info.st_size < position:
            raise CsvError("Il CSV e stato troncato: riavvia la dashboard.")

        updated = False
        while True:
            raw = source.readline()
            if not raw:
                break
            if not raw.endswith(b"\n"):
                source.seek(position)
                break
            line = raw.decode("utf-8", errors="replace")
            row_result = self._read_row(line)
            if row_result < 0:
                raise CsvError("Riga CSV non valida o campione incompleto.")
            if row_result == 1:
                updated = True
            position = source.tell()
        return updated

    def _validate_sample_row(self, fields: list[str], is_system: bool, is_cpu: bool) -> bool:
        row = self.next_row
        if row >= config.SAMPLE_VALUE_COUNT or self.current is None:
            return False
        if fields[config.CSV_TIMESTAMP] != self.current.timestamp:
            return False
        if row == config.SYSTEM_CPU:
            return is_system and is_cpu
        if row == config.SYSTEM_IO:
            return is_system and fields[config.CSV_METRIC] == "io_throughput"
        if config.SYSTEM_METRIC_COUNT <= row < config.ALARM_COUNT_START:
            sensor_index = row - config.SYSTEM_METRIC_COUNT
            return (
                fields[config.CSV_SOURCE] == "snmp"
                and fields[config.CSV_METRIC] == config.SENSOR_OIDS[sensor_index]
            )
        alarm_index = row - config.ALARM_COUNT_START
        return (
            is_system
            and fields[config.CSV_METRIC] == config.ALARM_COUNT_METRICS[alarm_index]
        )

    def _read_row(self, line: str) -> int:
        try:
            fields = parse_csv_line(line)
        except CsvError:
            return -1

        source = fields[config.CSV_SOURCE]
        if source == "alarm":
            return 0 if _validate_alarm_row(fields) else -1

        is_system = source == "system"
        metric = fields[config.CSV_METRIC]
        is_cpu = metric == "cpu_usage"
        if is_system and is_cpu:
            if self.next_row != 0:
                return -1
            self.current = Sample(timestamp=fields[config.CSV_TIMESTAMP])
            self.next_row = 0

        if not self._validate_sample_row(fields, is_system, is_cpu):
            return -1
        assert self.current is not None
        if not _parse_sample_value(fields, self.current.values[self.next_row]):
            return -1

        self.next_row += 1
        if self.next_row == config.SAMPLE_VALUE_COUNT:
            self.latest = self.current
            self.current = None
            self.next_row = 0
            return 1
        return 0


# --- Formattazione degli eventi e dello storico allarmi --------------------


def _find_last(haystack: str, needle: str, end: int | None = None) -> int:
    """Ultima occorrenza di needle prima di end (o fine stringa); -1 se assente."""
    limit = len(haystack) if end is None else end
    return haystack.rfind(needle, 0, limit)


def _is_ascii_digits(text: str) -> bool:
    return bool(text) and all("0" <= ch <= "9" for ch in text)


def format_alarm_entry(timestamp: str, event: str, value: str) -> str:
    """Formatta un evento allarme con indicatore di gravità, descrizione e orari."""
    marker = " | ora ECC800: "
    time_marker = value.rfind(marker)
    is_returned = event == "RIENTRATO"
    start = "n.d."
    description = value

    if time_marker >= 0:
        start = value[time_marker + len(marker):] or "n.d."
        description = value[:time_marker]
        pos_in_desc = _find_last(description, " | posizione ")
        if not is_returned and pos_in_desc >= 0:
            detected = description.find(" | rilevato: ", pos_in_desc)
            if detected >= 0:
                description = description[:detected]

    index: str | None = None
    level: str | None = None
    text = description
    if description.startswith("#"):
        first = description.find(" | ")
        second = description.find(" | ", first + 3) if first >= 0 else -1
        if first >= 0 and second >= 0:
            index = description[:first]
            level = description[first + 3:second]
            text = description[second + 3:]

    position: str | None = None
    pos_marker = " | posizione "
    pos_at = text.rfind(pos_marker)
    if pos_at >= 0:
        number = text[pos_at + len(pos_marker):]
        if _is_ascii_digits(number):
            text = text[:pos_at]
            position = number

    indicator = "⚪"
    if is_returned:
        indicator = "🟢"
    elif level == "Critical":
        indicator = "🔴"
    elif level == "Major":
        indicator = "🟠"
    elif level == "Minor":
        indicator = "🟡"
    elif level == "Warning":
        indicator = "🔵"

    header = f"{indicator} {event}"
    if level is not None:
        header += f" · {level}"
    if index is not None:
        header += f" · {index}"

    lines = [header, text, f"Inizio: {start}"]
    if position is not None:
        lines.append(f"Posiz.: {position}")
    if is_returned:
        lines.append(f"Rientro: {timestamp}")
    elif time_marker < 0:
        lines.append(f"Rilevato: {timestamp}")
    return "\n".join(lines)


def format_alarm_history(csv_path: str) -> str:
    """Legge dal CSV e formatta gli ultimi dieci eventi di allarme."""
    entries: deque[str] = deque(maxlen=config.ALARM_HISTORY_LIMIT)
    try:
        source = open(csv_path, "rb")
    except OSError as error:
        raise CsvError(f"Apertura CSV per storico allarmi: {error.strerror}") from error

    with source:
        if source.readline() != _CSV_HEADER_BYTES:
            raise CsvError("Intestazione CSV non valida per lo storico allarmi.")
        while True:
            raw = source.readline()
            if not raw or not raw.endswith(b"\n"):
                break
            line = raw.decode("utf-8", errors="replace")
            fields = parse_csv_line(line)
            if fields[config.CSV_SOURCE] != "alarm":
                continue
            if not _validate_alarm_row(fields):
                raise CsvError("Lettura CSV non valida durante lo storico allarmi.")
            entries.append(
                format_alarm_entry(
                    fields[config.CSV_TIMESTAMP],
                    fields[config.CSV_METRIC],
                    fields[config.CSV_VALUE],
                )
            )

    if not entries:
        return "📋 Storico allarmi\nNessun evento nel CSV.\n"
    return f"📋 Storico allarmi · ultimi {len(entries)}\n" + "\n\n".join(entries) + "\n"


def format_current_alarm_event(line: str) -> str:
    """Formatta una riga 'Inizio ECC800: ...'; se non riconosciuta, la conserva."""
    start_at = len(CURRENT_EVENT_PREFIX)
    event_at = line.find(" | ", start_at)
    level_at = line.find(" | ", event_at + 3) if event_at >= 0 else -1
    index_at = line.find(" | ", level_at + 3) if level_at >= 0 else -1
    description_at = line.find(" | ", index_at + 3) if index_at >= 0 else -1

    if min(event_at, level_at, index_at, description_at) < 0:
        return line
    event_name = line[event_at + 3:level_at]
    index_text = line[index_at + 3:description_at]
    if not index_text.startswith("#") or event_name not in ("NUOVO", "RIENTRATO"):
        return line

    start = line[start_at:event_at]
    level = line[level_at + 3:index_at]
    description = line[description_at + 3:]

    pos_at = description.rfind(" | posizione ")
    detection_marker = " | Rientro rilevato: " if event_name == "RIENTRATO" else " | Rilevato: "
    detection_time = "non disponibile"
    if pos_at >= 0:
        detected = description.find(detection_marker, pos_at)
        if detected >= 0:
            detection_time = description[detected + len(detection_marker):]
            description = description[:detected]

    value = f"{index_text} | {level} | {description} | ora ECC800: {start}"
    return format_alarm_entry(detection_time, event_name, value)


def format_monitor_event(line: str) -> str:
    """Formatta 'Monitoraggio ECC800: <ora> | <sorgente> | <stato> | <dettaglio>'."""
    body = line[len(MONITOR_EVENT_PREFIX):]
    first = body.find(" | ")
    second = body.find(" | ", first + 3) if first >= 0 else -1
    third = body.find(" | ", second + 3) if second >= 0 else -1
    if third < 0:
        raise EventError("Formato evento di monitoraggio non valido.")
    state = body[second + 3:third]
    detail = body[third + 3:]
    when = body[:first]
    return f"🔌 ECC800 {state}\n{detail}\nOra: {when}"


def format_legacy_alarm_event(line: str, csv_path: str) -> str:
    """Formatta un evento nel vecchio formato cercando l'ora ECC800 nel CSV."""
    first = line.find(" | ")
    second = line.find(" | ", first + 3) if first >= 0 else -1
    third = line.find(" | ", second + 3) if second >= 0 else -1
    fourth = line.find(" | ", third + 3) if third >= 0 else -1
    if min(first, second, third, fourth) < 0:
        raise EventError("Formato evento allarme precedente non valido.")

    timestamp = line[:first]
    event = line[first + 3:second]
    index = line[third + 3:fourth]
    if event not in ("NUOVO", "RIENTRATO") or not index.startswith("#") or not _is_ascii_digits(index[1:]):
        raise EventError("Evento allarme precedente non valido.")

    try:
        source = open(csv_path, "rb")
    except OSError as error:
        raise EventError(f"Apertura CSV per evento allarme: {error.strerror}") from error

    prefix = index + " | "
    with source:
        if source.readline() != _CSV_HEADER_BYTES:
            raise EventError("Impossibile associare l'evento precedente al CSV.")
        while True:
            raw = source.readline()
            if not raw or not raw.endswith(b"\n"):
                break
            row = raw.decode("utf-8", errors="replace")
            try:
                fields = parse_csv_line(row)
            except CsvError as error:
                raise EventError("Impossibile associare l'evento precedente al CSV.") from error
            if (
                fields[config.CSV_SOURCE] == "alarm"
                and fields[config.CSV_TIMESTAMP] == timestamp
                and fields[config.CSV_METRIC] == event
                and fields[config.CSV_VALUE].startswith(prefix)
            ):
                return format_alarm_entry(
                    fields[config.CSV_TIMESTAMP],
                    fields[config.CSV_METRIC],
                    fields[config.CSV_VALUE],
                )
    raise EventError("Impossibile associare l'evento precedente al CSV.")


def read_next_event(source, csv_path: str) -> str | None:
    """Legge e formatta il prossimo evento dal log; None se non ce ne sono."""
    if source is None:
        return None
    position = source.tell()
    raw = source.readline()
    if not raw or not raw.endswith(b"\n"):
        if raw:
            source.seek(position)
        return None
    line = raw.decode("utf-8", errors="replace").rstrip("\r\n")
    if not line:
        raise EventError("Evento allarme vuoto.")
    try:
        if line.startswith(CURRENT_EVENT_PREFIX):
            text = format_current_alarm_event(line)
            if text == line:
                print(
                    "Telegram: formato evento allarme non riconosciuto; testo originale conservato.",
                    flush=True,
                )
            return text
        if line.startswith(MONITOR_EVENT_PREFIX):
            return format_monitor_event(line)
        return format_legacy_alarm_event(line, csv_path)
    except EventError as error:
        print(str(error), flush=True)
        raise


def make_alarm_events_path(csv_path: str) -> str:
    """Ricava il percorso del log eventi associato al CSV ('x.csv' -> 'x.alarms.log')."""
    root, ext = os.path.splitext(csv_path)
    if ext == ".csv":
        return root + ".alarms.log"
    return csv_path + ".alarms.log"


def make_retry_after_path(csv_path: str) -> str:
    """File nella cartella del CSV dove salvare la scadenza di un limite 429."""
    directory = os.path.dirname(os.path.abspath(csv_path))
    return os.path.join(directory, config.RATE_LIMIT_FILE)
