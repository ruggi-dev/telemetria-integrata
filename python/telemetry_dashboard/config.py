"""Costanti e catalogo dei sensori della dashboard Telegram.

I valori riprendono quelli del daemon C (``include/telegram_control.h``,
``include/fusion_sensors.h`` e il programma C che questa dashboard sostituisce),
così il daemon e i messaggi in chat non vedono alcuna differenza.
"""

# Credenziali e indirizzo dell'API Telegram.
API_BASE_DEFAULT = "https://api.telegram.org"
API_BASE_ENV = "TELEGRAM_API_BASE"  # facoltativa, per le prove con un server locale
TOKEN_ENV = "TELEGRAM_BOT_TOKEN"
CHAT_ID_ENV = "TELEGRAM_BOT_ID"

# Opzioni della riga di comando, identiche a quelle passate dal daemon.
CONTROL_OPTION = "--daemon-control-fd"
CPU_SENSOR_OPTION = "--cpu-sensor"

# Codici scritti dal daemon sul canale di controllo e testo inviato in chat.
STOP_USER = "U"
STOP_COMPLETE = "C"
STOP_SIGNAL = "S"
STOP_ERROR = "E"
STOP_DESCRIPTIONS = {
    STOP_USER: "raccolta terminata correttamente da terminale (Ctrl+C)",
    STOP_COMPLETE: "raccolta completata",
    STOP_SIGNAL: "raccolta arrestata su richiesta (SIGTERM)",
    STOP_ERROR: "raccolta terminata con errore",
}

# Timeout delle richieste HTTP, in secondi.
CONNECT_TIMEOUT_SECONDS = 5
REQUEST_TIMEOUT_SECONDS = 10
# Long polling: Telegram trattiene getUpdates al più POLL_TIMEOUT_SECONDS, poi
# risponde; la richiesta deve quindi tollerare un'attesa più lunga del caso normale.
POLL_TIMEOUT_SECONDS = 25
POLL_REQUEST_TIMEOUT_SECONDS = 35
# Tempo complessivo concesso all'avviso di disconnessione su richiesta del daemon.
NOTIFICATION_WAIT_SECONDS = 12
RETRY_SECONDS_DEFAULT = 5
# Errori di trasporto consecutivi prima di segnalare l'interruzione della linea.
TRANSPORT_FAILURE_THRESHOLD = 2

# Cadenza degli invii, in secondi sull'orologio monotono.
DASHBOARD_UPDATE_INTERVAL_SECONDS = 10
LIVE_VIEW_UPDATE_INTERVAL_SECONDS = 10
LOOP_IDLE_SECONDS = 1.0

# Limiti dei messaggi: Telegram accetta 4096 unità UTF-16; il conteggio in byte
# UTF-8 è più prudente e permette di suddividere lo storico senza spezzare eventi.
MESSAGE_LIMIT_BYTES = 4096
ALARM_HISTORY_LIMIT = 10

# File che conserva la scadenza di un limite Telegram tra un'avvio e il successivo;
# sta nella cartella del CSV, che è stabile anche quando cambia il nome del CSV.
RATE_LIMIT_FILE = "telegram_retry_after"

# --- CSV dei campioni -----------------------------------------------------

CSV_HEADER = '"timestamp","origine","metrica","valore","unita","errore"\n'
CSV_FIELD_COUNT = 6
CSV_TIMESTAMP, CSV_SOURCE, CSV_METRIC, CSV_VALUE, CSV_UNIT, CSV_ERROR = range(CSV_FIELD_COUNT)

# Colonne del messaggio: due metriche locali, i sensori SNMP, i conteggi allarmi.
SYSTEM_CPU = 0
SYSTEM_IO = 1
SYSTEM_METRIC_COUNT = 2
ALARM_COUNT_METRICS = ("alarms_critical", "alarms_major", "alarms_minor")

_MIB = "HUAWEI-ECC-MIB::"
# Coppie (OID, unità) di tutti i sensori letti dal daemon, nell'ordine del CSV.
_SENSORS = (
    ("hwNetCol5000A010AverageSupplyAirTemperature.4121", "C"),
    ("hwNetCol5000A010AverageSupplyAirTemperature.4122", "C"),
    ("hwNetCol5000A010AverageReturnAirTemperature.4121", "C"),
    ("hwNetCol5000A010AverageReturnAirTemperature.4122", "C"),
    ("hwNetCol5000A010AverageColdAisleTemperature.4121", "C"),
    ("hwNetCol5000A010AverageColdAisleTemperature.4122", "C"),
    ("hwNetCol5000A010PsuInputPower.4121", "W"),
    ("hwNetCol5000A010PsuInputPower.4122", "W"),
    ("hwTempHumTempSensor.4123", "C"),
    ("hwTempHumTempSensor.4124", "C"),
    ("hwTempHumHumSensor.4123", "%"),
    ("hwTempHumHumSensor.4124", "%"),
    ("hwTempHumHumLower.4123", "%"),
    ("hwTempHumHumLower.4124", "%"),
    ("hwUPS2000GAOutputActivePower.4118", "kW"),
    ("hwUPS2000GAOutputActivePower.4119", "kW"),
    ("hwUPS2000GALoadRatio.4118", "%"),
    ("hwUPS2000GALoadRatio.4119", "%"),
    ("hwPowerModuleDcOutputPower.111", "raw/10"),
    ("hwECCSysAIDI1DIstatus.0", "state"),
    ("hwECCSysAIDI3DIstatus.0", "state"),
    ("hwECCSysDOStatus.0", "state"),
    ("hwMonitorDO1AlarmConduct.0", "state"),
    ("hwMonitorDO2AlarmConduct.0", "state"),
    ("hwUPS2000GACommStatus.4118", "state"),
    ("hwUPS2000GACommStatus.4119", "state"),
    ("hwUPS2000GAPowerMode.4118", "state"),
    ("hwUPS2000GAPowerMode.4119", "state"),
    ("hwUPS2000GAStartupStatus.4118", "state"),
    ("hwUPS2000GAStartupStatus.4119", "state"),
    ("hwUPS2000GAParallelStatus.4118", "state"),
    ("hwUPS2000GAParallelStatus.4119", "state"),
    ("hwUPS2000GAInnerTemperature.4118", "C"),
    ("hwUPS2000GAInnerTemperature.4119", "C"),
    ("hwUPS2000GAInputVoltage.4118", "V"),
    ("hwUPS2000GAInputVoltage.4119", "V"),
    ("hwUPS2000GAInputFrequency.4118", "Hz"),
    ("hwUPS2000GAInputFrequency.4119", "Hz"),
    ("hwUPS2000GABypassVoltage.4118", "V"),
    ("hwUPS2000GABypassVoltage.4119", "V"),
    ("hwUPS2000GAOutputVoltage.4118", "V"),
    ("hwUPS2000GAOutputVoltage.4119", "V"),
    ("hwUPS2000GABatteryStatus.4118", "state"),
    ("hwUPS2000GABatteryStatus.4119", "state"),
    ("hwUPS2000GABatteryRemainRatio.4118", "%"),
    ("hwUPS2000GABatteryRemainRatio.4119", "%"),
    ("hwUPS2000GABatteryVoltage.4118", "V"),
    ("hwUPS2000GABatteryVoltage.4119", "V"),
    ("hwUPS2000GABatteryCurrent.4118", "A"),
    ("hwUPS2000GABatteryCurrent.4119", "A"),
)
SENSOR_OIDS = tuple(_MIB + name for name, _unit in _SENSORS)
SENSOR_UNITS = tuple(unit for _name, unit in _SENSORS)
SENSOR_COUNT = len(SENSOR_OIDS)
SAMPLE_VALUE_COUNT = SYSTEM_METRIC_COUNT + SENSOR_COUNT + len(ALARM_COUNT_METRICS)
ALARM_COUNT_START = SYSTEM_METRIC_COUNT + SENSOR_COUNT

# Etichette brevi (al massimo 15 caratteri) delle righe dei messaggi.
SENSOR_LABELS = (
    "Mandata 4121", "Mandata 4122",
    "Ritorno 4121", "Ritorno 4122",
    "Corr.fr. 4121", "Corr.fr. 4122",
    "PSU 4121", "PSU 4122",
    "Ambiente 4123", "Ambiente 4124",
    "Umidità 4123", "Umidità 4124",
    "Umid.min 4123", "Umid.min 4124",
    "UPS P.out 4118", "UPS P.out 4119",
    "UPS carico 4118", "UPS carico 4119",
    "Modulo DC 111",
    "Fumo", "Acqua", "Uscita DO ECC", "Relè DO1",
    "Relè DO2",
    "UPS comm 4118", "UPS comm 4119",
    "UPS modo 4118", "UPS modo 4119",
    "UPS avvio 4118", "UPS avvio 4119",
    "UPS parall 4118", "UPS parall 4119",
    "UPS temp 4118", "UPS temp 4119",
    "UPS V.in 4118", "UPS V.in 4119",
    "UPS Hz.in 4118", "UPS Hz.in 4119",
    "UPS V.byp 4118", "UPS V.byp 4119",
    "UPS V.out 4118", "UPS V.out 4119",
    "Batt stato 4118", "Batt stato 4119",
    "Batt car. 4118", "Batt car. 4119",
    "Batt V 4118", "Batt V 4119",
    "Batt A 4118", "Batt A 4119",
)

# Gruppi di sensori: ogni gruppo occupa l'intervallo [inizio, fine).
SENSOR_PSU_START = 6
SENSOR_ENVIRONMENT_START = 8
SENSOR_UPS_START = 14
SENSOR_SECURITY_START = 19
SENSOR_UPS_STATE_START = 24
SENSOR_UPS_TEMPERATURE_START = 32
SENSOR_UPS_ELECTRICAL_START = 34
SENSOR_UPS_BATTERY_START = 42

# Nomi brevi dei valori enumerati del MIB, indicizzati per codice meno uno.
STATE_GROUPS = (
    (SENSOR_SECURITY_START, SENSOR_SECURITY_START + 3,
     ("aperto", "chiuso")),
    (SENSOR_SECURITY_START + 3, SENSOR_UPS_STATE_START,
     ("NC", "NO")),
    (SENSOR_UPS_STATE_START, SENSOR_UPS_STATE_START + 2,
     ("normale", "anomala")),
    (SENSOR_UPS_STATE_START + 2, SENSOR_UPS_STATE_START + 4,
     ("nessuna", "bypass", "rete", "batteria", "rete eco", "batt.eco")),
    (SENSOR_UPS_STATE_START + 4, SENSOR_UPS_STATE_START + 6,
     ("spento", "avvio", "fallito", "avviato")),
    (SENSOR_UPS_STATE_START + 6, SENSOR_UPS_TEMPERATURE_START,
     ("singolo", "parall.")),
    (SENSOR_UPS_BATTERY_START, SENSOR_UPS_BATTERY_START + 2,
     ("no conn.", "attesa", "ibernaz.", "manten.", "equaliz.", "scarica")),
)

# --- Viste e comandi ------------------------------------------------------

VIEW_NONE = "none"
VIEW_TEMPERATURE = "temperature"
VIEW_POWER = "power"
VIEW_SECURITY = "security"
VIEW_SYSTEM = "system"

COMMAND_HELP = (
    "📋 Comandi disponibili:\n"
    "/temperatura - temperature\n"
    "/alimentazione - alimentazione\n"
    "/sicurezza - sicurezza e UPS\n"
    "/sistema - CPU e I/O\n"
    "/limitazione - livello di limitazione CPU\n"
    "/allarmi - ultimi allarmi\n"
    "/dashboard - campione completo\n"
    "/aiuto - mostra questo elenco"
)

# --- Limitazione CPU ------------------------------------------------------

CGROUP_ROOT = "/sys/fs/cgroup"
CPU_LIMIT_MAX_PATH = CGROUP_ROOT + "/user.slice/cpu.max"
CPU_LIMIT_STAT_PATH = CGROUP_ROOT + "/user.slice/cpu.stat"
CPU_LIMIT_NORMAL = 100
CPU_LIMIT_LIGHT = 95
CPU_LIMIT_MEDIUM = 90
DEFAULT_CPU_SENSOR_OID = _MIB + "hwTempHumTempSensor.4123"


def validate_catalog() -> None:
    """Verifica che etichette e sensori corrispondano; alza ValueError altrimenti."""
    if len(SENSOR_LABELS) != SENSOR_COUNT:
        raise ValueError("Il numero di sensori e di etichette non corrisponde.")
    if SENSOR_COUNT <= SENSOR_UPS_BATTERY_START:
        raise ValueError("Il catalogo dei sensori non contiene tutti i gruppi previsti.")


def cpu_state_sensor_index(sensor_oid: str) -> int:
    """Indice, nel catalogo, del sensore che determina lo stato CPU; -1 se manca."""
    try:
        return SENSOR_OIDS.index(sensor_oid)
    except ValueError:
        return -1
