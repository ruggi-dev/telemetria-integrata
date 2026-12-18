"""Client HTTP per l'API Bot di Telegram.

Gli invii usano un timeout breve; i comandi arrivano con il long polling in un
thread dedicato, così il ciclo principale resta reattivo e il numero di
richieste cala da circa una al secondo a poche decine al giorno.
"""

from __future__ import annotations

import math
import os
import threading
import time
from dataclasses import dataclass, field
from typing import Any

import requests

from . import config

ACCEPTED = "accepted"
NOT_FOUND = "not_found"
ERROR = "error"


def log(message: str) -> None:
    """Scrive una riga diagnostica: finisce nel journal del servizio."""
    print(f"Telegram: {message}", flush=True)


def monotonic() -> float:
    return time.monotonic()


@dataclass
class Connection:
    """Stato del collegamento e dei limiti Telegram."""

    connected: int = 0  # 1 connesso, -1 interrotto, 0 non ancora verificato
    announced: bool = False
    outage_pending: bool = False
    failure_reason: str = ""
    retry_after_until: float = 0.0  # scadenza del limite, orologio monotono
    transport_failures: int = 0


def load_retry_after(path: str) -> float:
    """Secondi monotoni già trascorsi dalla scadenza salvata; 0 se assente o scaduta."""
    try:
        with open(path, "r", encoding="ascii") as source:
            expires_at = float(source.read().strip())
    except (OSError, ValueError):
        return 0.0
    remaining = expires_at - time.time()
    return remaining if remaining > 0 else 0.0


def save_retry_after(path: str, remaining: float) -> None:
    """Salva la scadenza come tempo di epoch; 0 rimuove il file."""
    try:
        if remaining <= 0:
            os.unlink(path)
            return
        with open(path, "w", encoding="ascii") as target:
            target.write(f"{time.time() + remaining:.0f}\n")
    except OSError:
        pass


def read_retry_delay(data: Any) -> int:
    """Estrae parameters.retry_after da una risposta JSON; 0 se assente o non valido."""
    if isinstance(data, dict):
        parameters = data.get("parameters")
        if isinstance(parameters, dict):
            value = parameters.get("retry_after")
            if isinstance(value, int) and not isinstance(value, bool) and 0 < value < 2**32:
                return value
    return 0


def parse_message_response(data: Any, status: int, message_id: int) -> tuple[str, int, int]:
    """Classifica la risposta a un invio o modifica: esito, id, attesa per 429."""
    if isinstance(data, dict) and status == 200 and data.get("ok") is True:
        if message_id != 0:
            return ACCEPTED, message_id, 0
        result = data.get("result")
        new_id = result.get("message_id") if isinstance(result, dict) else None
        if isinstance(new_id, int) and not isinstance(new_id, bool) and new_id > 0:
            return ACCEPTED, new_id, 0
        return ERROR, message_id, 0
    description = data.get("description", "") if isinstance(data, dict) else ""
    if message_id != 0 and status == 400:
        if "message is not modified" in description:
            return ACCEPTED, message_id, 0
        if "message to edit not found" in description:
            return NOT_FOUND, message_id, 0
    retry = read_retry_delay(data) if status == 429 else 0
    return ERROR, message_id, retry


class TelegramClient:
    """Invia e modifica messaggi, legge i comandi e rispetta i limiti Telegram."""

    def __init__(
        self,
        token: str = "",
        chat_id: str = "",
        api_base: str = config.API_BASE_DEFAULT,
        session: requests.Session | None = None,
        limit_path: str | None = None,
        request_timeout: float = config.REQUEST_TIMEOUT_SECONDS,
        connect_timeout: float = config.CONNECT_TIMEOUT_SECONDS,
    ) -> None:
        self.api_base = api_base.rstrip("/")
        self.token = token
        self.chat_id = chat_id
        self.connect_timeout = connect_timeout
        self.request_timeout = request_timeout
        self.session = session or requests.Session()
        self.poll_session = requests.Session()
        self.limit_path = limit_path
        self.connection = Connection()
        self._lock = threading.Lock()
        if limit_path:
            seconds = load_retry_after(limit_path)
            if seconds > 0:
                self.connection.retry_after_until = monotonic() + seconds

    # --- Limiti Telegram ------------------------------------------------

    def remaining_limit(self) -> int:
        """Secondi di attesa ancora dovuti per un limite Telegram; 0 se nessuno."""
        with self._lock:
            until = self.connection.retry_after_until
        remaining = until - monotonic()
        return math.ceil(remaining) if remaining > 0 else 0

    def remember_rate_limit(self, seconds: int) -> None:
        """Memorizza la scadenza di un limite senza accorciare uno già attivo."""
        if seconds <= 0:
            return
        deadline = monotonic() + seconds
        with self._lock:
            if deadline <= self.connection.retry_after_until:
                return
            self.connection.retry_after_until = deadline
        if self.limit_path:
            save_retry_after(self.limit_path, seconds)

    # --- Stato della connessione ----------------------------------------

    def record_transport(self, failed: bool, reason: str = "") -> None:
        """Aggiorna lo stato della linea; segnala solo dopo più errori consecutivi."""
        message = None
        with self._lock:
            state = self.connection
            if not failed:
                if state.connected < 0 and state.announced:
                    message = "comunicazione ripristinata."
                state.connected = 1
                state.transport_failures = 0
            else:
                state.transport_failures += 1
                # L'interruzione si segnala una sola volta, al passaggio da
                # linea attiva a linea interrotta, e non a ogni tentativo.
                if (
                    state.transport_failures >= config.TRANSPORT_FAILURE_THRESHOLD
                    and state.connected >= 0
                ):
                    state.connected = -1
                    state.outage_pending = True
                    state.failure_reason = reason
                    message = f"comunicazione interrotta: {reason}"
        if message:
            log(message)

    # --- Invio e modifica ------------------------------------------------

    def send_message(
        self, text: str, message_id: int = 0, total_timeout: float | None = None
    ) -> tuple[str, int]:
        """Invia un testo nuovo (id 0) o modifica quello indicato.

        Ritorna (esito, id): ACCEPTED con l'id aggiornato alla creazione,
        NOT_FOUND se il messaggio da modificare non esiste, ERROR altrimenti.
        """
        if self.remaining_limit() > 0:
            return ERROR, message_id
        method = "sendMessage" if message_id == 0 else "editMessageText"
        url = f"{self.api_base}/bot{self.token}/{method}"
        payload: dict[str, Any] = {"chat_id": self.chat_id, "text": text}
        if message_id != 0:
            payload["message_id"] = message_id
        timeout = total_timeout or self.request_timeout
        try:
            response = self.session.post(
                url, data=payload, timeout=(self.connect_timeout, timeout)
            )
        except requests.RequestException as error:
            self.record_transport(True, type(error).__name__)
            return ERROR, message_id
        self.record_transport(False)
        try:
            data = response.json()
        except ValueError:
            data = None
        outcome, new_id, retry = parse_message_response(data, response.status_code, message_id)
        if outcome == ERROR:
            self.remember_rate_limit(retry)
            wait = retry or config.RETRY_SECONDS_DEFAULT
            log(f"richiesta non riuscita (HTTP {response.status_code}); nuovo tentativo tra {wait} secondi.")
        return outcome, new_id

    # --- Long polling dei comandi ----------------------------------------

    def fetch_updates(self, offset: int) -> tuple[list[Any] | None, int]:
        """Una richiesta getUpdates in long polling: (aggiornamenti, attesa per 429)."""
        if self.remaining_limit() > 0:
            return None, 0
        url = f"{self.api_base}/bot{self.token}/getUpdates"
        params = {"offset": offset, "timeout": config.POLL_TIMEOUT_SECONDS}
        try:
            response = self.poll_session.get(
                url,
                params=params,
                timeout=(self.connect_timeout, config.POLL_REQUEST_TIMEOUT_SECONDS),
            )
        except requests.RequestException as error:
            self.record_transport(True, type(error).__name__)
            return None, 0
        self.record_transport(False)
        try:
            data = response.json()
        except ValueError:
            data = None
        if response.status_code == 429:
            return None, read_retry_delay(data)
        if (
            response.status_code != 200
            or not isinstance(data, dict)
            or data.get("ok") is not True
            or not isinstance(data.get("result"), list)
        ):
            log(f"getUpdates non riuscito (HTTP {response.status_code}).")
            return None, 0
        return data["result"], 0


@dataclass
class StopState:
    """Arresto richiesto dal daemon, comunicato al resto del programma."""

    reason: str | None = None
    error: str | None = None
    event: threading.Event = field(default_factory=threading.Event)

    def set(self, reason: str) -> None:
        self.reason = reason
        self.event.set()

    def fail(self, message: str) -> None:
        self.error = message
        self.event.set()


def read_stop_byte(fd: int, state: StopState) -> None:
    """Legge il byte di arresto del daemon dal canale di controllo."""
    try:
        data = os.read(fd, 1)
    except OSError as error:
        state.fail(f"comunicazione con il daemon interrotta ({error.strerror})")
        return
    if not data:
        state.fail("comunicazione con il daemon interrotta")
        return
    reason = data.decode("ascii", errors="replace")
    if reason not in config.STOP_DESCRIPTIONS:
        state.fail("comunicazione con il daemon interrotta")
        return
    state.set(reason)
