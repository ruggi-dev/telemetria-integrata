"""Ciclo principale della dashboard: lettura degli input, invii e arresto."""

from __future__ import annotations

import os
import signal
import sys
import threading
import time
from dataclasses import dataclass, field
from typing import Any

from . import config, formatter
from .csv_reader import (
    CsvError,
    CsvReader,
    EventError,
    format_alarm_history,
    make_alarm_events_path,
    make_retry_after_path,
    read_next_event,
)
from .formatter import split_message
from .telegram import (
    ACCEPTED,
    NOT_FOUND,
    StopState,
    TelegramClient,
    log,
    monotonic,
    read_stop_byte,
)

EXIT_OK = 0
EXIT_ERROR = 1


class DashboardError(Exception):
    """Errore che interrompe la dashboard."""


@dataclass
class Delivery:
    """Stato di un messaggio aggiornato periodicamente."""

    message_id: int = 0
    pending: bool = False
    next_send: float = 0.0


@dataclass
class LiveView(Delivery):
    view: str = config.VIEW_NONE


@dataclass
class HistoryDelivery:
    """Invio dello storico allarmi, ripreso dal punto in cui era rimasto."""

    active: bool = False
    update_id: int = 0
    parts: list[str] = field(default_factory=list)
    position: int = 0


def is_command(text: str, command: str) -> bool:
    if not text.startswith(command):
        return False
    following = text[len(command):len(command) + 1]
    return following in ("", "@", " ", "\t")


class Dashboard:
    """Stato e ciclo della dashboard."""

    def __init__(
        self,
        csv_source,
        events_source,
        csv_path: str,
        client: TelegramClient,
        authorized_chat_id: int,
        control_fd: int = -1,
        cpu_sensor_oid: str = config.DEFAULT_CPU_SENSOR_OID,
        poll_interval: float = config.LOOP_IDLE_SECONDS,
    ) -> None:
        self.csv = csv_source
        self.events = events_source
        self.csv_path = csv_path
        self.client = client
        self.authorized_chat_id = authorized_chat_id
        self.control_fd = control_fd
        self.cpu_sensor_oid = cpu_sensor_oid
        self.poll_interval = poll_interval

        self.reader = CsvReader()
        self.latest = None
        self.have_sample = False
        self.live_view = LiveView()
        self.dashboard = Delivery()
        self.history = HistoryDelivery()
        self.pending_alarm: str | None = None
        self.next_alarm_send = 0.0
        self.next_status_send = -1.0
        self.update_offset = 0

        self.stop_event = threading.Event()
        self.daemon_stop = StopState()
        self.commands: list[list[Any]] = []
        self._commands_lock = threading.Lock()
        self._poll_thread: threading.Thread | None = None
        self.result = EXIT_ERROR
        self.stop_reason = "errore della dashboard"
    # --- Arresto ---------------------------------------------------------

    def request_stop(self, reason: str | None = None) -> None:
        if reason:
            self.stop_reason = reason
        self.stop_event.set()

    def _start_control_reader(self) -> None:
        if self.control_fd < 0:
            return

        def run() -> None:
            read_stop_byte(self.control_fd, self.daemon_stop)
            self.stop_event.set()

        threading.Thread(target=run, name="daemon-control", daemon=True).start()

    def _poll_commands(self) -> None:
        """Thread di long polling: mette gli aggiornamenti in coda al ciclo principale."""
        while not self.stop_event.is_set():
            updates, retry = self.client.fetch_updates(self.update_offset)
            if retry:
                self.client.remember_rate_limit(retry)
            if updates is None:
                self.stop_event.wait(config.RETRY_SECONDS_DEFAULT if not retry else 1)
                continue
            if updates:
                with self._commands_lock:
                    self.commands.append(updates)
            else:
                # Con il server reale la richiesta resta aperta fino a POLL_TIMEOUT_SECONDS;
                # un ritorno vuoto immediato (o una risposta di errore) non deve girare a vuoto.
                self.stop_event.wait(0.5)

    def _start_polling(self) -> None:
        self._poll_thread = threading.Thread(
            target=self._poll_commands, name="telegram-poll", daemon=True
        )
        self._poll_thread.start()

    # --- Input -----------------------------------------------------------

    def read_inputs(self) -> None:
        if self.daemon_stop.event.is_set():
            if self.daemon_stop.error:
                raise DashboardError("comunicazione con il daemon interrotta")
            assert self.daemon_stop.reason is not None
            self.result = EXIT_OK
            self.stop_reason = config.STOP_DESCRIPTIONS[self.daemon_stop.reason]
            self.stop_event.set()
            return

        try:
            updated = self.reader.read_available(self.csv)
            if self.pending_alarm is None:
                self.pending_alarm = read_next_event(self.events, self.csv_path)
        except CsvError as error:
            raise DashboardError("errore di lettura del CSV") from error
        except EventError as error:
            raise DashboardError("errore di lettura degli eventi di allarme") from error

        if updated:
            self.have_sample = True
            self.latest = self.reader.latest
            self.dashboard.pending = True
            if self.live_view.view != config.VIEW_NONE:
                self.live_view.pending = True

    # --- Invii periodici -------------------------------------------------

    def _send_periodic(self, delivery: Delivery, text: str, interval: float, now: float) -> bool:
        outcome, message_id = self.client.send_message(text, delivery.message_id)
        if outcome == ACCEPTED:
            delivery.message_id = message_id
            delivery.pending = False
            delivery.next_send = now + interval
            return True
        if outcome == NOT_FOUND:
            delivery.message_id = 0
            delivery.next_send = now + 1
            return False
        delivery.next_send = now + config.RETRY_SECONDS_DEFAULT
        return False

    def send_connection_status(self, now: float) -> None:
        state = self.client.connection
        if now < self.next_status_send:
            return
        recovered = state.outage_pending and state.connected > 0
        if state.announced and not recovered:
            return

        if not state.announced and state.outage_pending:
            text = (
                "🟢 Connessione Telegram riuscita. Tentativo precedente non riuscito: "
                f"{state.failure_reason}.\n\n{config.COMMAND_HELP}"
            )
        elif not state.announced:
            text = f"🟢 Connessione Telegram riuscita.\n\n{config.COMMAND_HELP}"
        else:
            text = (
                "⚠️ Comunicazione Telegram interrotta: "
                f"{state.failure_reason}. Comunicazione ripristinata."
            )
        outcome, _message_id = self.client.send_message(text)
        if outcome == ACCEPTED:
            if not state.announced:
                print("Connessione Telegram riuscita.", flush=True)
            state.announced = True
            state.outage_pending = False
            self.next_status_send = now + 1
        else:
            self.next_status_send = now + config.RETRY_SECONDS_DEFAULT

    def send_pending_dashboard(self, now: float) -> None:
        if not self.dashboard.pending or now < self.dashboard.next_send or self.latest is None:
            return
        was_new = self.dashboard.message_id == 0
        if self._send_periodic(
            self.dashboard,
            formatter.format_dashboard(self.latest),
            config.DASHBOARD_UPDATE_INTERVAL_SECONDS,
            now,
        ) and was_new:
            print("Dashboard Telegram creata.", flush=True)

    def send_pending_live_view(self, now: float) -> None:
        if not self.live_view.pending or now < self.live_view.next_send:
            return
        try:
            text = formatter.format_live_view(self.live_view.view, self.latest, self.have_sample)
        except ValueError as error:
            raise DashboardError("errore della vista dashboard") from error
        self._send_periodic(self.live_view, text, config.LIVE_VIEW_UPDATE_INTERVAL_SECONDS, now)

    def send_pending_alarm(self, now: float) -> None:
        if self.pending_alarm is None or now < self.next_alarm_send:
            return
        outcome, _message_id = self.client.send_message(self.pending_alarm)
        if outcome == ACCEPTED:
            self.pending_alarm = None
            self.next_alarm_send = now + 1
        else:
            self.next_alarm_send = now + config.RETRY_SECONDS_DEFAULT

    def send_pending_history(self) -> None:
        """Continua l'invio dello storico quando un limite o un errore lo aveva interrotto."""
        while self.history.active and self.history.position < len(self.history.parts):
            if self.stop_event.is_set():
                return
            part = self.history.parts[self.history.position]
            outcome, _message_id = self.client.send_message(part)
            if outcome != ACCEPTED:
                return
            self.history.position += 1
        self.history.active = False

    # --- Comandi ---------------------------------------------------------

    def process_commands(self) -> None:
        with self._commands_lock:
            batches, self.commands = self.commands, []
        for updates in batches:
            for update in updates:
                if self.stop_event.is_set():
                    return
                update_id = update.get("update_id") if isinstance(update, dict) else None
                if not isinstance(update_id, int) or isinstance(update_id, bool) or update_id < 0:
                    raise DashboardError("errore nella risposta a un comando")
                if update_id < self.update_offset:
                    continue
                text, chat_id = self._message_text(update)
                if text is not None and chat_id == self.authorized_chat_id and text.startswith("/"):
                    self.respond_to_command(text, update_id)
                self.update_offset = update_id + 1

    @staticmethod
    def _message_text(update: Any) -> tuple[str | None, int | None]:
        if not isinstance(update, dict):
            return None, None
        message = update.get("message")
        if not isinstance(message, dict):
            return None, None
        chat = message.get("chat")
        chat_id = chat.get("id") if isinstance(chat, dict) else None
        text = message.get("text")
        if isinstance(chat_id, bool) or not isinstance(chat_id, int):
            chat_id = None
        if not isinstance(text, str):
            text = None
        return text, chat_id

    def _requested_view(self, text: str) -> str:
        for command, view in (
            ("/temperatura", config.VIEW_TEMPERATURE),
            ("/alimentazione", config.VIEW_POWER),
            ("/sicurezza", config.VIEW_SECURITY),
            ("/sistema", config.VIEW_SYSTEM),
        ):
            if is_command(text, command):
                return view
        return config.VIEW_NONE

    def prepare_command_reply(self, text: str, update_id: int) -> tuple[str, str, bool]:
        """Prepara la risposta: (testo, vista richiesta, è uno storico)."""
        view = self._requested_view(text)
        if view != config.VIEW_NONE:
            try:
                reply = formatter.format_live_view(view, self.latest, self.have_sample)
            except ValueError as error:
                raise DashboardError("errore nella vista dashboard") from error
            return reply, view, False

        if is_command(text, "/allarmi"):
            if self.history.active and self.history.update_id != update_id:
                log("storico precedente ancora in attesa.")
                raise DashboardError("errore nella risposta a un comando")
            if not self.history.active:
                try:
                    history_text = format_alarm_history(self.csv_path)
                except CsvError as error:
                    raise DashboardError(str(error)) from error
                self.history.parts = split_message(history_text)
                self.history.active = True
                self.history.update_id = update_id
                self.history.position = 0
            return "", config.VIEW_NONE, True

        if is_command(text, "/dashboard"):
            if self.have_sample and self.latest is not None:
                return formatter.format_dashboard(self.latest), config.VIEW_NONE, False
            return "Campione non ancora disponibile.", config.VIEW_NONE, False
        if is_command(text, "/limitazione"):
            return (
                formatter.format_cpu_limit(self.latest, self.have_sample, self.cpu_sensor_oid),
                config.VIEW_NONE,
                False,
            )
        if is_command(text, "/aiuto") or is_command(text, "/start"):
            return config.COMMAND_HELP, config.VIEW_NONE, False
        return f"❔ Comando non riconosciuto.\n\n{config.COMMAND_HELP}", config.VIEW_NONE, False

    def respond_to_command(self, text: str, update_id: int) -> None:
        try:
            reply, view, is_history = self.prepare_command_reply(text, update_id)
        except DashboardError as error:
            log(f"impossibile preparare la risposta al comando: {error}")
            return

        if is_history:
            self.send_pending_history()
            return

        response_message_id = 0
        outcome, message_id = self.client.send_message(reply, response_message_id)
        if outcome == ACCEPTED:
            response_message_id = message_id

        now = monotonic()
        if view != config.VIEW_NONE and outcome == ACCEPTED:
            self.live_view.view = view
            self.live_view.message_id = response_message_id
            self.live_view.pending = False
            self.live_view.next_send = now + config.LIVE_VIEW_UPDATE_INTERVAL_SECONDS
        if is_command(text, "/dashboard") and outcome == ACCEPTED:
            self.dashboard.message_id = response_message_id
            self.dashboard.pending = False
            self.dashboard.next_send = now + config.DASHBOARD_UPDATE_INTERVAL_SECONDS
            self.live_view.view = config.VIEW_NONE
            self.live_view.message_id = 0
            self.live_view.pending = False

    # --- Ciclo e chiusura ------------------------------------------------

    def run(self) -> int:
        self._start_control_reader()
        self._start_polling()
        self.result = EXIT_OK
        try:
            while not self.stop_event.is_set():
                self.read_inputs()
                if self.stop_event.is_set():
                    break
                self.process_commands()
                now = monotonic()
                self.send_connection_status(now)
                self.send_pending_dashboard(now)
                self.send_pending_live_view(now)
                self.send_pending_alarm(now)
                self.send_pending_history()
                self.stop_event.wait(self.poll_interval)
        except DashboardError as error:
            self.stop_reason = str(error)
            self.result = EXIT_ERROR
        if self.daemon_stop.event.is_set() and self.result == EXIT_OK:
            if self.daemon_stop.error:
                self.stop_reason = "comunicazione con il daemon interrotta"
                self.result = EXIT_ERROR
            elif self.daemon_stop.reason is not None:
                self.stop_reason = config.STOP_DESCRIPTIONS[self.daemon_stop.reason]
        # un arresto richiesto da segnale o dal daemon esce con 0, anche se
        # l'avviso di disconnessione non si è potuto consegnare
        self.finish()
        return self.result

    def finish(self) -> None:
        """Invia l'avviso di disconnessione, se possibile."""
        print(f"Dashboard Telegram disconnessa: {self.stop_reason}.", flush=True)
        state = self.client.connection
        if not state.announced and self.daemon_stop.reason is None:
            return
        text = f"🔌 Dashboard Telegram disconnessa: {self.stop_reason}."
        if state.outage_pending:
            text = (
                f"🔌 Dashboard Telegram disconnessa: {self.stop_reason}. "
                f"Interruzione precedente: {state.failure_reason}."
            )
        if self.daemon_stop.reason is not None and self.client.remaining_limit() > 0:
            log("limite attivo oltre il tempo di arresto.")
            log("impossibile inviare l'avviso di disconnessione.")
            return
        outcome, _message_id = self.client.send_message(text)
        if outcome != ACCEPTED:
            log("impossibile inviare l'avviso di disconnessione.")


def run_dashboard(
    csv_source,
    events_source,
    csv_path: str,
    client: TelegramClient,
    authorized_chat_id: int,
    control_fd: int = -1,
    cpu_sensor_oid: str = config.DEFAULT_CPU_SENSOR_OID,
) -> int:
    """Crea la dashboard e ne esegue il ciclo fino all'arresto."""
    return Dashboard(
        csv_source,
        events_source,
        csv_path,
        client,
        authorized_chat_id,
        control_fd=control_fd,
        cpu_sensor_oid=cpu_sensor_oid,
    ).run()


def main(argv: list[str] | None = None) -> int:
    """Punto di ingresso: stessi argomenti del programma C."""
    import argparse

    parser = argparse.ArgumentParser(description="Dashboard Telegram di Telemetria integrata")
    parser.add_argument("csv_path", help="percorso del CSV dei campioni")
    parser.add_argument(config.CONTROL_OPTION, type=int, default=-1, metavar="N")
    parser.add_argument(
        config.CPU_SENSOR_OPTION, default=config.DEFAULT_CPU_SENSOR_OID, metavar="OID"
    )
    args = parser.parse_args(argv)

    token = os.environ.get(config.TOKEN_ENV, "")
    raw_chat = os.environ.get(config.CHAT_ID_ENV, "").strip()
    if not token or not raw_chat:
        print(
            "Imposta TELEGRAM_BOT_TOKEN e TELEGRAM_BOT_ID (chat ID) come variabili di ambiente.",
            file=sys.stderr,
        )
        return EXIT_ERROR
    try:
        authorized = int(raw_chat)
    except ValueError:
        authorized = 0
    if authorized == 0:
        print("TELEGRAM_BOT_ID deve contenere il chat ID numerico.", file=sys.stderr)
        return EXIT_ERROR

    if config.cpu_state_sensor_index(args.cpu_sensor) < 0:
        print(f"Sensore per la limitazione CPU non valido: {args.cpu_sensor}", file=sys.stderr)
        return EXIT_ERROR

    try:
        csv_source = open(args.csv_path, "rb")
    except OSError as error:
        print(f"Apertura CSV: {error.strerror}", file=sys.stderr)
        return EXIT_ERROR
    if csv_source.readline() != config.CSV_HEADER.encode("utf-8"):
        print("Intestazione CSV non valida o non ancora disponibile.", file=sys.stderr)
        csv_source.close()
        return EXIT_ERROR

    events_path = make_alarm_events_path(args.csv_path)
    try:
        events_source = open(events_path, "rb")
    except OSError as error:
        print(f"Apertura log eventi allarmi: {error.strerror}", file=sys.stderr)
        csv_source.close()
        return EXIT_ERROR

    api_base = os.environ.get(config.API_BASE_ENV, config.API_BASE_DEFAULT)
    client = TelegramClient(
        token=token,
        chat_id=raw_chat,
        api_base=api_base,
        limit_path=make_retry_after_path(args.csv_path),
    )
    dashboard = Dashboard(
        csv_source,
        events_source,
        args.csv_path,
        client,
        authorized,
        control_fd=args.daemon_control_fd,
        cpu_sensor_oid=args.cpu_sensor,
    )

    def on_term(_signum, _frame) -> None:
        dashboard.request_stop("richiesta di arresto (SIGTERM)")

    def on_int(_signum, _frame) -> None:
        dashboard.request_stop("interruzione dell'utente (SIGINT)")

    signal.signal(signal.SIGTERM, on_term)
    if args.daemon_control_fd < 0:
        signal.signal(signal.SIGINT, on_int)
    else:
        signal.signal(signal.SIGINT, signal.SIG_IGN)

    result = dashboard.run()
    csv_source.close()
    events_source.close()
    if args.daemon_control_fd >= 0:
        try:
            os.close(args.daemon_control_fd)
        except OSError:
            result = EXIT_ERROR
    return result
