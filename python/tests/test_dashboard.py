"""Test della dashboard Telegram in Python.

Nessun test contatta Telegram: le richieste vanno a un server HTTP locale che
risponde come l'API Bot, e CSV e log eventi sono file temporanei.

Esecuzione: python3 -m unittest discover -s python/tests -v
"""

from __future__ import annotations

import http.server
import io
import json
import os
import shutil
import socket
import sys
import tempfile
import threading
import time
import unittest
import urllib.parse
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from telemetry_dashboard import config as cfg  # noqa: E402
from telemetry_dashboard.app import Dashboard, run_dashboard  # noqa: E402
from telemetry_dashboard.csv_reader import (  # noqa: E402
    CsvError,
    CsvReader,
    EventError,
    format_alarm_history,
    make_alarm_events_path,
    parse_csv_line,
    read_next_event,
)
from telemetry_dashboard.formatter import (  # noqa: E402
    format_cpu_limit,
    format_dashboard,
    format_live_view,
    parse_cpu_max,
    parse_cpu_stat,
    split_message,
)
from telemetry_dashboard.telegram import (  # noqa: E402
    ACCEPTED,
    ERROR,
    NOT_FOUND,
    StopState,
    TelegramClient,
    monotonic,
    read_stop_byte,
)


def write_header(path: str) -> None:
    with open(path, "w", encoding="utf-8") as target:
        target.write(cfg.CSV_HEADER)


def write_sample(path: str, timestamp: str, unavailable: bool = False) -> None:
    """Scrive un campione completo nello stesso formato del daemon."""
    with open(path, "a", encoding="utf-8") as target:
        target.write(
            f'"{timestamp}","alarm","NUOVO","#46136 | Critical | Test alarm | '
            f'ora ECC800: 2026-01-01 01:02:03","",""\n'
        )
        target.write(f'"{timestamp}","system","cpu_usage","30.500000","%",""\n')
        target.write(f'"{timestamp}","system","io_throughput","0.125000","MB/s",""\n')
        for index, (oid, unit) in enumerate(zip(cfg.SENSOR_OIDS, cfg.SENSOR_UNITS)):
            is_state = unit == "state"
            missing = unavailable and index == 1
            value = "" if missing else "2.000000" if is_state else "12.300000"
            error = "Timeout SNMP" if missing else ""
            target.write(f'"{timestamp}","snmp","{oid}","{value}","{unit}","{error}"\n')
        for name, count in (
            ("alarms_critical", 1),
            ("alarms_major", 2),
            ("alarms_minor", 3),
        ):
            target.write(f'"{timestamp}","system","{name}","{count}","count",""\n')


def load_sample(path: str):
    reader = CsvReader()
    with open(path, "rb") as source:
        source.readline()
        if not reader.read_available(source):
            raise AssertionError("campione non letto")
    return reader.latest


class FakeTelegram:
    """Server HTTP locale che registra le richieste e risponde come l'API Bot."""

    def __init__(self) -> None:
        self.requests: list[tuple[str, str, str | None]] = []
        self.responses: list[tuple[int, dict]] = []
        self.server = http.server.ThreadingHTTPServer(
            ("127.0.0.1", 0), self._handler()
        )
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()

    def _handler(self):
        outer = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *_args):
                pass

            def _reply(self, status: int, body: dict) -> None:
                data = json.dumps(body).encode("utf-8")
                self.send_response(status)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

            def _serve(self) -> None:
                length = int(self.headers.get("Content-Length", 0) or 0)
                payload = self.rfile.read(length).decode("utf-8") if length else None
                outer.requests.append((self.command, self.path, payload))
                if outer.responses:
                    status, body = outer.responses.pop(0)
                    self._reply(status, body)
                    return
                if self.command == "GET":
                    self._reply(200, {"ok": True, "result": []})
                    return
                self._reply(200, {"ok": True, "result": {"message_id": 42}})

            do_GET = _serve
            do_POST = _serve

        return Handler

    @property
    def base(self) -> str:
        return f"http://127.0.0.1:{self.server.server_port}"

    def posts(self, method: str | None = None) -> list[tuple[str, str, str | None]]:
        return [
            request
            for request in self.requests
            if request[0] == "POST" and (method is None or method in request[1])
        ]

    def fields(self, request) -> dict[str, str]:
        return dict(urllib.parse.parse_qsl(request[2] or "", keep_blank_values=True))

    def close(self) -> None:
        self.server.shutdown()
        self.server.server_close()


class CsvTests(unittest.TestCase):
    def setUp(self) -> None:
        self.directory = tempfile.mkdtemp()
        self.path = os.path.join(self.directory, "samples.csv")
        write_header(self.path)
        write_sample(self.path, "2026-01-02 03:04:05.123")

    def tearDown(self) -> None:
        shutil.rmtree(self.directory, ignore_errors=True)

    def test_complete_sample(self) -> None:
        sample = load_sample(self.path)
        self.assertEqual(sample.timestamp, "2026-01-02 03:04:05.123")
        self.assertEqual(len(sample.values), 55)
        self.assertTrue(sample.values[cfg.SYSTEM_CPU].available)
        self.assertEqual(sample.values[cfg.SYSTEM_CPU].value, "30.500000")
        self.assertEqual(format_dashboard(sample).count("n.d."), 0)

    def test_partial_sample_waits_for_rest(self) -> None:
        # Campione completo ma senza l'ultimo a-capo: resta in attesa del flush.
        path = os.path.join(self.directory, "no-newline.csv")
        write_header(path)
        write_sample(path, "2026-01-01 00:00:00.000")
        with open(path, "rb+") as target:
            target.seek(-1, os.SEEK_END)
            target.truncate()
        reader = CsvReader()
        with open(path, "rb") as source:
            source.readline()
            self.assertFalse(reader.read_available(source))
            position = source.tell()
        with open(path, "a", encoding="utf-8") as target:
            target.write("\n")
        with open(path, "rb") as source:
            source.seek(position)
            self.assertTrue(reader.read_available(source))

    def test_invalid_rows(self) -> None:
        with self.assertRaises(CsvError):
            parse_csv_line("riga non valida\n")
        with self.assertRaises(CsvError):
            parse_csv_line('"a","b"\n')
        with self.assertRaises(CsvError):
            parse_csv_line('"a","b","c","d","e","f"\n"extra"')

    def test_doubled_quotes(self) -> None:
        fields = parse_csv_line('"time","system","cpu_usage","12","%","a,""b"""\n')
        self.assertEqual(fields[cfg.CSV_ERROR], 'a,"b"')

    def test_truncated_file(self) -> None:
        reader = CsvReader()
        with open(self.path, "r+b") as source:
            source.readline()
            reader.read_available(source)
            source.truncate(10)
            with self.assertRaises(CsvError):
                reader.read_available(source)


class EventTests(unittest.TestCase):
    def setUp(self) -> None:
        self.directory = tempfile.mkdtemp()
        self.csv_path = os.path.join(self.directory, "alarm.csv")
        write_header(self.csv_path)
        with open(self.csv_path, "a", encoding="utf-8") as target:
            for idx, level, text, position, start in (
                (46136, "Minor", "Abnormal bypass voltage(ID:0010-1)", 0, "2026-11-25 17:51:15"),
                (46160, "Major", "Illegal open door", 1, "2026-11-25 23:21:09"),
                (46166, "Major", "Door open time-out", 1, "2026-11-26 15:43:14"),
            ):
                target.write(
                    f'"2026-11-30 16:06:09.357","alarm","NUOVO","#{idx} | {level} | {text} | '
                    f'posizione {position} | ora ECC800: {start}","",""\n'
                )

    def tearDown(self) -> None:
        shutil.rmtree(self.directory, ignore_errors=True)

    def events(self, text: str) -> list[str]:
        source = io.BytesIO(text.encode("utf-8"))
        result = []
        while True:
            event = read_next_event(source, self.csv_path)
            if event is None:
                return result
            result.append(event)

    def test_current_legacy_and_monitor(self) -> None:
        source_text = (
            "2026-11-30 16:06:09.357 | NUOVO | Minor | #46136 | Abnormal bypass voltage(ID:0010-1) | posizione 0\n"
            "Inizio ECC800: 2026-11-27 12:00:00 | NUOVO | Warning | #46167 | evento recente | "
            "posizione 1 | Rilevato: 2026-11-30 16:06:09.357\n"
            "Inizio ECC800: 2026-11-25 23:21:09 | RIENTRATO | Major | #46160 | porta | "
            "posizione 1 | Rientro rilevato: 2026-11-30 17:00:00\n"
            "Monitoraggio ECC800: 2026-12-14 10:00:00 | CENTRALINA | NON RAGGIUNGIBILE | "
            "campioni senza risposta: 5\n"
        )
        expected = [
            "🟡 NUOVO · Minor · #46136\nAbnormal bypass voltage(ID:0010-1)\n"
            "Inizio: 2026-11-25 17:51:15\nPosiz.: 0",
            "🔵 NUOVO · Warning · #46167\nevento recente\nInizio: 2026-11-27 12:00:00\nPosiz.: 1",
            "🟢 RIENTRATO · Major · #46160\nporta\nInizio: 2026-11-25 23:21:09\n"
            "Posiz.: 1\nRientro: 2026-11-30 17:00:00",
            "🔌 ECC800 NON RAGGIUNGIBILE\ncampioni senza risposta: 5\nOra: 2026-12-14 10:00:00",
        ]
        got = self.events(source_text)
        self.assertEqual(got, expected)
        self.assertNotIn("2026-11-30 16:06:09.357", got[0])

    def test_unknown_legacy_event_is_an_error(self) -> None:
        with self.assertRaises(EventError):
            read_next_event(io.BytesIO(b"2026-11-30 16:06:09.357 | NUOVO | Minor | #99999 | Altro | posizione 0\n"), self.csv_path)

    def test_history_last_ten(self) -> None:
        with open(self.csv_path, "a", encoding="utf-8") as target:
            for index in range(10):
                target.write(
                    f'"2026-12-01 00:00:{index:02d}.000","alarm","NUOVO","#52{index} | Major | Evento {index} | '
                    f'posizione 1 | ora ECC800: 2026-12-01 00:00:{index:02d}","",""\n'
                )
        history = format_alarm_history(self.csv_path)
        self.assertNotIn("#46136", history)
        self.assertIn("#520", history)
        self.assertIn("#529", history)


class FormatterTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.directory = tempfile.mkdtemp()
        cls.path = os.path.join(cls.directory, "samples.csv")
        write_header(cls.path)
        write_sample(cls.path, "2026-01-02 03:04:05.123", unavailable=True)
        cls.sample = load_sample(cls.path)

    @classmethod
    def tearDownClass(cls) -> None:
        shutil.rmtree(cls.directory, ignore_errors=True)

    def test_dashboard(self) -> None:
        text = format_dashboard(self.sample)
        for expected in (
            "Campione: 2026-01-02 03:04:05.123",
            "\nCPU: 30.50 %\n",
            "\nI/O dischi: 0.12 MB/s\n",
            "\nMandata 4121: 12.30 °C\n",
            "\nMandata 4122: n.d.\n",
            "\nFumo: chiuso\n",
            "\nRelè DO1: NO\n",
            "\nUPS modo 4118: bypass\n",
            "\nBatt stato 4119: attesa\n",
            "\nModulo DC 111: 12.30 raw/10\n",
            "\nCritical: 1\n",
            "\nMajor: 2\n",
            "\nMinor: 3\n",
        ):
            self.assertIn(expected, text)

    def test_all_sensors_are_shown_once(self) -> None:
        """Ogni sensore del catalogo compare esattamente una volta nel messaggio completo."""
        lines = [line for line in format_dashboard(self.sample).splitlines() if ": " in line]
        for label in cfg.SENSOR_LABELS:
            self.assertEqual(sum(line.startswith(label + ":") for line in lines), 1, label)

    def test_every_state_sensor_has_names(self) -> None:
        """Ogni sensore a stati ha una tabella di nomi e non resta sconosciuto."""
        sample = self.sample
        for index, unit in enumerate(cfg.SENSOR_UNITS):
            if unit != "state":
                continue
            self.assertTrue(
                any(first <= index < end for first, end, _ in cfg.STATE_GROUPS),
                cfg.SENSOR_LABELS[index],
            )
        self.assertNotIn(": sconosciuto\n", format_dashboard(sample))

    def test_state_codes_from_daemon_csv(self) -> None:
        """I codici hanno nel CSV la forma decimale scritta dal daemon."""
        text = format_dashboard(self.sample)
        self.assertIn("\nFumo: chiuso\n", text)
        self.assertIn("\nUPS avvio 4118: avvio\n", text)
        self.assertIn("\nBatt stato 4119: attesa\n", text)

    def test_security_view_includes_ups_battery(self) -> None:
        text = format_live_view(cfg.VIEW_SECURITY, self.sample, True)
        self.assertIn("\n🔋 BATTERIE UPS\n", text)
        self.assertIn("\nBatt car. 4118: 12.30 %\n", text)
        self.assertIn("\nBatt V 4119: 12.30 V\n", text)
        self.assertIn("\nUPS temp 4118: 12.30 °C\n", format_live_view(cfg.VIEW_TEMPERATURE, self.sample, True))
        self.assertIn("\nUPS V.in 4119: 12.30 V\n", format_live_view(cfg.VIEW_POWER, self.sample, True))

    def test_live_view(self) -> None:
        text = format_live_view(cfg.VIEW_SYSTEM, self.sample, True)
        self.assertTrue(text.endswith("I/O dischi: 0.12 MB/s\n"))
        self.assertIn("\n🌡 TEMPERATURE\n", format_live_view(cfg.VIEW_TEMPERATURE, self.sample, True))
        self.assertTrue(
            format_live_view(cfg.VIEW_SYSTEM, None, False).startswith("⌛ Campione non ancora disponibile")
        )
        with self.assertRaises(ValueError):
            format_live_view("colore", self.sample, True)

    def test_cpu_limit_files(self) -> None:
        max_path = os.path.join(self.directory, "cpu.max")
        stat_path = os.path.join(self.directory, "cpu.stat")
        with open(max_path, "w") as target:
            target.write("max 100000\n")
        with open(stat_path, "w") as target:
            target.write("usage_usec 1\nnr_periods 100\nnr_throttled 12\nthrottled_usec 3400000\n")
        ncpu = os.cpu_count() or 1
        with open(max_path, "w") as target:
            target.write(f"{90000 * ncpu} 100000\n")
        text = format_cpu_limit(self.sample, True, cfg.DEFAULT_CPU_SENSOR_OID, max_path, stat_path)
        self.assertIn("Livello: limitazione media", text)
        self.assertIn(f"Processi utente: 90% ({0.9 * ncpu:.2f} CPU su {ncpu})", text)
        self.assertIn("Rallentamenti: 12 volte, 3.40 s", text)
        self.assertIn("Ambiente 4123: 12.30 °C", text)
        text = format_cpu_limit(None, False, cfg.DEFAULT_CPU_SENSOR_OID, "/nonexistent", "/nonexistent")
        self.assertIn("Livello: n.d.", text)

    def test_cpu_limit_parsing(self) -> None:
        self.assertEqual(parse_cpu_max("max 100000", 4), 100)
        self.assertEqual(parse_cpu_max("360000 100000", 4), 90)
        self.assertEqual(parse_cpu_max("340000 100000", 4), 85)
        self.assertIsNone(parse_cpu_max("max", 4))
        self.assertIsNone(parse_cpu_max("1000 0", 4))
        self.assertEqual(parse_cpu_stat("nr_periods 5\nnr_throttled 3\nthrottled_usec 250000\n"), (3, 250000))

    def test_split_message(self) -> None:
        self.assertEqual(split_message("breve"), ["breve"])
        text = "\n\n".join(f"evento {index} " + "x" * 100 for index in range(100))
        parts = split_message(text, limit=1024)
        self.assertTrue(all(len(part.encode("utf-8")) <= 1024 for part in parts))
        self.assertEqual("".join(parts), text)


class TelegramClientTests(unittest.TestCase):
    def setUp(self) -> None:
        self.server = FakeTelegram()
        self.directory = tempfile.mkdtemp()
        self.limit_path = os.path.join(self.directory, "retry")
        self.client = TelegramClient(
            token="TEST",
            chat_id="123",
            api_base=self.server.base,
            limit_path=self.limit_path,
            request_timeout=2.0,
        )

    def tearDown(self) -> None:
        self.server.close()
        shutil.rmtree(self.directory, ignore_errors=True)

    def test_send_and_edit(self) -> None:
        outcome, message_id = self.client.send_message("primo")
        self.assertEqual((outcome, message_id), (ACCEPTED, 42))
        outcome, message_id = self.client.send_message("secondo", message_id)
        self.assertEqual((outcome, message_id), (ACCEPTED, 42))
        posts = self.server.posts()
        self.assertIn("sendMessage", posts[0][1])
        self.assertEqual(self.server.fields(posts[0])["chat_id"], "123")
        self.assertEqual(self.server.fields(posts[0])["text"], "primo")
        self.assertIn("editMessageText", posts[1][1])
        self.assertEqual(self.server.fields(posts[1])["message_id"], "42")

    def test_rate_limit(self) -> None:
        self.server.responses.append((429, {"ok": False, "parameters": {"retry_after": 30}}))
        outcome, _message_id = self.client.send_message("primo")
        self.assertEqual(outcome, ERROR)
        self.assertEqual(self.client.remaining_limit(), 30)
        outcome, _message_id = self.client.send_message("secondo")
        self.assertEqual(outcome, ERROR)
        self.assertEqual(len(self.server.posts()), 1)
        with open(self.limit_path, encoding="ascii") as saved:
            self.assertGreater(float(saved.read()), time.time())

    def test_edit_errors(self) -> None:
        self.server.responses.append((400, {"ok": False, "description": "Bad Request: message is not modified"}))
        outcome, _message_id = self.client.send_message("x", 42)
        self.assertEqual(outcome, ACCEPTED)
        self.server.responses.append((400, {"ok": False, "description": "Bad Request: message to edit not found"}))
        outcome, _message_id = self.client.send_message("x", 42)
        self.assertEqual(outcome, NOT_FOUND)

    def test_network_error_after_two_failures(self) -> None:
        client = TelegramClient(
            token="TEST",
            chat_id="123",
            api_base="http://127.0.0.1:1",
            request_timeout=0.5,
            connect_timeout=0.5,
        )
        outcome, _ = client.send_message("x")
        self.assertEqual(outcome, ERROR)
        self.assertEqual(client.connection.transport_failures, 1)
        self.assertEqual(client.connection.connected, 0)
        client.send_message("x")
        self.assertEqual(client.connection.connected, -1)
        self.assertEqual(client.connection.outage_pending, True)
        client.send_message("x")
        self.assertEqual(client.connection.connected, -1)
        self.assertEqual(client.connection.transport_failures, 3)

    def test_outage_is_logged_once(self) -> None:
        import contextlib
        import io

        client = TelegramClient(
            token="TEST",
            chat_id="123",
            api_base="http://127.0.0.1:1",
            request_timeout=0.5,
            connect_timeout=0.5,
        )
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            for _ in range(5):
                client.send_message("x")
        self.assertEqual(output.getvalue().count("comunicazione interrotta"), 1)


class StopTests(unittest.TestCase):
    def test_stop_byte(self) -> None:
        left, right = socket.socketpair()
        state = StopState()
        right.send(b"S")
        read_stop_byte(left.fileno(), state)
        self.assertEqual(state.reason, "S")
        self.assertTrue(state.event.is_set())
        left.close()
        right.close()

    def test_closed_channel(self) -> None:
        left, right = socket.socketpair()
        right.close()
        state = StopState()
        read_stop_byte(left.fileno(), state)
        self.assertIsNotNone(state.error)
        left.close()


class DashboardTests(unittest.TestCase):
    def setUp(self) -> None:
        self.directory = tempfile.mkdtemp()
        self.csv_path = os.path.join(self.directory, "samples.csv")
        self.events_path = make_alarm_events_path(self.csv_path)
        write_header(self.csv_path)
        write_sample(self.csv_path, "2026-01-02 03:04:05.123")
        open(self.events_path, "w").close()
        self.server = FakeTelegram()

    def tearDown(self) -> None:
        self.server.close()
        shutil.rmtree(self.directory, ignore_errors=True)

    def make_dashboard(self, control_fd: int = -1) -> tuple[Dashboard, object, object]:
        client = TelegramClient(
            token="TEST",
            chat_id="123",
            api_base=self.server.base,
            request_timeout=2.0,
        )
        csv_source = open(self.csv_path, "rb")
        csv_source.readline()
        events_source = open(self.events_path, "rb")
        dashboard = Dashboard(
            csv_source,
            events_source,
            self.csv_path,
            client,
            authorized_chat_id=123,
            control_fd=control_fd,
            poll_interval=0.05,
        )
        return dashboard, csv_source, events_source

    def test_commands(self) -> None:
        dashboard, csv_source, events_source = self.make_dashboard()
        try:
            dashboard.read_inputs()
            self.assertTrue(dashboard.have_sample)
            self.assertIsNotNone(dashboard.latest)

            def command(update_id: int, chat: int, text: str) -> list:
                return [{"update_id": update_id, "message": {"chat": {"id": chat}, "text": text}}]

            dashboard.commands = [
                command(1, 999, "/temperatura"),
                command(2, 123, "/alimentazione"),
                command(3, 123, "/sistema"),
                command(4, 123, "/dashboard"),
                command(5, 123, "/aiuto"),
                command(6, 123, "/sconosciuto"),
                command(7, 123, "/temperatura@monitor_bot"),
            ]
            dashboard.process_commands()
            self.assertEqual(dashboard.update_offset, 8)
            self.assertEqual(dashboard.live_view.view, cfg.VIEW_TEMPERATURE)
            posts = self.server.posts()
            self.assertEqual(len(posts), 6)
            texts = [self.server.fields(p)["text"] for p in posts]
            self.assertIn("⚡ ALIMENTAZIONE", texts[0])
            self.assertIn("🖥 SISTEMA LOCALE", texts[1])
            self.assertIn("🚨 ALLARMI ATTIVI", texts[2])
            self.assertIn("Comandi disponibili:", texts[3])
            self.assertIn("Comando non riconosciuto.", texts[4])
            self.assertIn("🌡 TEMPERATURE", texts[5])
            self.assertIsNotNone(dashboard.latest)
        finally:
            csv_source.close()
            events_source.close()

    def test_daemon_stop_exits_zero(self) -> None:
        left, right = socket.socketpair()
        dashboard, csv_source, events_source = self.make_dashboard(control_fd=left.fileno())
        result: list[int] = []

        def run() -> None:
            result.append(dashboard.run())

        thread = threading.Thread(target=run)
        thread.start()
        deadline = time.monotonic() + 5
        while not self.server.posts() and time.monotonic() < deadline:
            time.sleep(0.01)
        self.assertTrue(self.server.posts())
        right.send(b"C")
        thread.join(timeout=5)
        self.assertFalse(thread.is_alive())
        self.assertEqual(result, [0])
        self.assertEqual(dashboard.stop_reason, cfg.STOP_DESCRIPTIONS["C"])
        texts = [self.server.fields(p)["text"] for p in self.server.posts()]
        self.assertTrue(any("Dashboard Telegram disconnessa" in text for text in texts))
        left.close()
        right.close()
        csv_source.close()
        events_source.close()

    def test_stop_during_rate_limit_still_exits_zero(self) -> None:
        left, right = socket.socketpair()
        dashboard, csv_source, events_source = self.make_dashboard(control_fd=left.fileno())
        dashboard.client.connection.retry_after_until = monotonic() + 100
        thread = threading.Thread(target=dashboard.run)
        thread.start()
        time.sleep(0.2)
        right.send(b"S")
        thread.join(timeout=5)
        self.assertFalse(thread.is_alive())
        self.assertEqual(dashboard.result, 0)
        texts = [self.server.fields(p)["text"] for p in self.server.posts()]
        self.assertFalse(any("Dashboard Telegram disconnessa" in text for text in texts))
        left.close()
        right.close()
        csv_source.close()
        events_source.close()


class ProtocolTests(unittest.TestCase):
    """Avvia il lanciatore come processo separato, con gli stessi argomenti del daemon C."""

    def test_launcher_protocol(self) -> None:
        import subprocess

        directory = tempfile.mkdtemp()
        server = FakeTelegram()
        try:
            csv_path = os.path.join(directory, "samples.csv")
            events_path = make_alarm_events_path(csv_path)
            write_header(csv_path)
            write_sample(csv_path, "2026-01-02 03:04:05.123")
            open(events_path, "w").close()
            left, right = socket.socketpair()
            launcher = Path(__file__).resolve().parents[1] / "telegram-dashboard"
            environment = dict(os.environ)
            environment.update(
                {
                    "TELEGRAM_BOT_TOKEN": "TEST",
                    "TELEGRAM_BOT_ID": "123",
                    "TELEGRAM_API_BASE": server.base,
                }
            )
            process = subprocess.Popen(
                [
                    str(launcher),
                    csv_path,
                    cfg.CONTROL_OPTION,
                    str(left.fileno()),
                    cfg.CPU_SENSOR_OPTION,
                    cfg.DEFAULT_CPU_SENSOR_OID,
                ],
                env=environment,
                pass_fds=(left.fileno(),),
                cwd=directory,
            )
            left.close()
            deadline = time.monotonic() + 5
            while not server.posts() and time.monotonic() < deadline:
                time.sleep(0.05)
            self.assertTrue(server.posts(), "il lanciatore non ha inviato messaggi")
            right.send(b"S")
            right.close()
            code = process.wait(timeout=5)
            self.assertEqual(code, 0)
            texts = [server.fields(p)["text"] for p in server.posts()]
            self.assertTrue(any("Connessione Telegram riuscita." in text for text in texts))
            self.assertTrue(any("Dashboard Telegram disconnessa" in text for text in texts))
        finally:
            server.close()
            shutil.rmtree(directory, ignore_errors=True)


if __name__ == "__main__":
    unittest.main()
