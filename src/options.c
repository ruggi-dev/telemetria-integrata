#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "cli.h"
#include "daemon_log.h"
#include "metrics.h"
#include "snmp_metrics.h"
#include "telegram_control.h"
#include "fusion_thresholds.h"
#include "signals.h"
#include "time_utils.h"
#include "alarms.h"
#include "monitor.h"
#include "csv_writer.h"
#include "cpu_throttle.h"
#include "sampling.h"
#include "options.h"
#include "startup.h"
#include "telegram_launcher.h"

/**
 * Mostra le opzioni disponibili e i requisiti per avviare il programma.
 * @param program Nome del programma da mostrare nell'esempio di utilizzo.
 */
void print_usage(const char *program)
{
	printf("Uso: %s [opzioni] [agente]\n"
	       "\n"
	       "Agente: argomento posizionale oppure -H; se assente si usa ECC_HOST.\n"
	       "\n"
	       "Opzioni generali:\n"
	       "  -i, --interval secondi   intervallo nominale tra i campioni (predefinito 1)\n"
	       "  -d, --duration secondi   durata della raccolta (predefinita: fino a Ctrl+C o SIGTERM)\n"
	       "  -o file                  file CSV; se esiste viene sovrascritto (predefinito: derivato dal log)\n"
	       "  -t, --telegram           avvia anche il monitor Telegram\n"
	       "      --check              verifica connessione SNMP e sensori, poi esce senza creare file\n"
	       "      --whitelist file     whitelist dei processi protetti (predefinita /etc/telemetria/whitelist.conf)\n"
	       "      --process-limit-dry-run  classifica i processi e scrive nel log, senza limitare nulla\n"
	       "      --process-limit      limita la CPU di user.slice in base alla temperatura (richiede root)\n"
	       "      --cpu-sensor oid     sensore usato per la limitazione CPU (predefinito "
	       CPU_LIMIT_TEMPERATURE_SENSOR_OID ")\n"
	       "      --cgroup-root dir    radice dei cgroup v2 (predefinita /sys/fs/cgroup)\n"
	       "  -V, --version            mostra la versione ed esce\n"
	       "  -h, --help               mostra questo aiuto\n"
	       "\n"
	       "Opzioni SNMP v3 (ogni flag ha una variabile d'ambiente equivalente):\n"
	       "  -H host                  agente SNMP, anche host:porta o udp:host:porta (ECC_HOST)\n"
	       "  -u utente                utente SNMP (SNMP_USER)\n"
	       "  -l livello               noAuthNoPriv, authNoPriv, authPriv (SNMP_SEC_LEVEL)\n"
	       "  -a protocollo            MD5, SHA, SHA-1, SHA-224, SHA-256, SHA-384, SHA-512 (SNMP_AUTH_PROTO)\n"
	       "  -A password              password di autenticazione, almeno 8 caratteri (ECC800_SNMP_AUTH_PASS)\n"
	       "  -x protocollo            DES, AES, AES-128, AES-192, AES-256 (SNMP_PRIV_PROTO)\n"
	       "  -X password              password di cifratura, almeno 8 caratteri (ECC800_SNMP_PRIV_PASS)\n"
	       "  -r numero                tentativi per richiesta (predefinito 0)\n"
	       "  -T secondi               timeout per richiesta (predefinito 1)\n"
	       "  -E engineID              context engine ID in esadecimale\n"
	       "  -m moduli                moduli MIB da caricare, separati da ':' (predefinito ALL)\n"
	       "  -M directory             directory MIB, separate da ':' (predefinita $HOME/MIB)\n"
	       "\n"
	       "I flag hanno la precedenza sulle variabili d'ambiente.\n"
	       "Le password passate con -A e -X sono visibili in ps e nella cronologia della shell:\n"
	       "preferire le variabili d'ambiente.\n"
	       "Terminare con Ctrl+C o SIGTERM.\n", program);
}

int is_empty(const char *text)
{
	return text == NULL || text[0] == '\0';
}

/**
 * Verifica i protocolli di autenticazione e cifratura richiesti dal livello scelto.
 * @return 0 se sono validi, -1 dopo aver stampato l'errore su stderr.
 */
int validate_snmp_protocols(const program_options_t *options)
{
	if (strcmp(options->snmp_sec_level, "noAuthNoPriv") != 0 &&
	    validate_snmp_auth_protocol(options->snmp_auth_proto) != 0)
	{
		fprintf(stderr, "Protocollo di autenticazione non valido: %s (-a)\n",
			options->snmp_auth_proto);
		return -1;
	}
	if (strcmp(options->snmp_sec_level, "authPriv") == 0 &&
	    validate_snmp_priv_protocol(options->snmp_priv_proto) != 0)
	{
		fprintf(stderr, "Protocollo di cifratura non valido: %s (-x)\n",
			options->snmp_priv_proto);
		return -1;
	}
	return 0;
}

/** Costruisce i parametri della sessione SNMP a partire dalle opzioni. */
snmp_config_t snmp_config_from_options(const program_options_t *options)
{
	snmp_config_t config = {
		.host = options->ecc_host,
		.user = options->snmp_user,
		.sec_level = options->snmp_sec_level,
		.auth_proto = options->snmp_auth_proto,
		.auth_pass = options->snmp_auth_pass,
		.priv_proto = options->snmp_priv_proto,
		.priv_pass = options->snmp_priv_pass,
		.mib_dirs = options->mib_dir,
		.mib_modules = options->mib_modules,
		.context_engine_id = options->snmp_context_engine_id,
		.timeout_seconds = options->snmp_timeout_seconds,
		.retries = options->snmp_retries,
	};
	return config;
}

// Analizza le opzioni della riga di comando e restituisce un options_result_t.
//
// Opzioni disponibili:
//   --interval, -i              Intervallo tra le misurazioni, in secondi.
//   --duration, -d              Durata totale delle misurazioni, in secondi.
//   --timeout, -T               Timeout delle operazioni SNMP, in secondi.
//   --telegram, -t              Invia notifiche tramite Telegram.
//   --check                     Esegue un controllo della configurazione.
//   --whitelist                 Specifica il file della whitelist.
//   --process-limit-dry-run     Simula l'applicazione del limite dei processi.
//   --process-limit             Applica il limite dei processi.
//   --cpu-sensor                Sensore usato per la limitazione CPU.
//   --cgroup-root               Specifica la directory radice dei cgroup.
//   --version, -V               Mostra la versione del programma.
//   --help, -h                  Mostra le istruzioni d'uso.
options_result_t parse_options(int argc, char **argv, program_options_t *options)
{
		// Definizione delle opzioni lunghe per getopt_long
		// name, has_arg, flag, val
	static const struct option long_options[] = 
	{
		{"interval", required_argument, NULL, 'i'},
		{"duration", required_argument, NULL, 'd'},
		{"timeout", required_argument, NULL, 'T'},
		{"telegram", no_argument, NULL, 't'},
		{"check", no_argument, NULL, OPTION_CHECK},
		{"whitelist", required_argument, NULL, OPTION_WHITELIST},
		{"process-limit-dry-run", no_argument, NULL, OPTION_PROCESS_LIMIT_DRY_RUN},
		{"process-limit", no_argument, NULL, OPTION_PROCESS_LIMIT},
		{"cgroup-root", required_argument, NULL, OPTION_CGROUP_ROOT},
		{"cpu-sensor", required_argument, NULL, OPTION_CPU_SENSOR},
		{"version", no_argument, NULL, 'V'},
		{"help", no_argument, NULL, 'h'},
		{NULL, 0, NULL, 0}
	};
	// Stringa delle opzioni corte per getopt_long
	const char *option_string = "H:M:m:o:i:d:u:l:a:A:x:X:r:T:E:thV";
	int host_from_flag = 0;
	int option;
	optind = 0; // Indice di lettura degli argomenti da getopt_long

	while ((option = getopt_long(argc, argv, option_string, long_options, NULL)) != -1)
	{
		// Assegna i valori delle opzioni alle rispettive variabili della struttura options
		switch (option)
		{
		case 'H':
			options->ecc_host = optarg;
			host_from_flag = 1;// Indica che l'host è stato specificato tramite flag -H
			break;
		case 'M':
			options->mib_dir = optarg;
			break;
		case 'm':
			options->mib_modules = optarg;
			break;
		case 'o':
			options->csv_path = optarg;
			break;
		case 'u':
			options->snmp_user = optarg;
			break;
		case 'l':
			options->snmp_sec_level = optarg;
			break;
		case 'a':
			options->snmp_auth_proto = optarg;
			break;
		case 'A':
			options->snmp_auth_pass = optarg;
			break;
		case 'x':
			options->snmp_priv_proto = optarg;
			break;
		case 'X':
			options->snmp_priv_pass = optarg;
			break;
		case 'E':
			options->snmp_context_engine_id = optarg;
			break;
		case 'i':
			if (parse_positive_seconds(optarg, UINT_MAX, &options->interval) != 0)
			{
				fprintf(stderr, "Intervallo non valido: %s\n", optarg);
				return OPTIONS_INVALID;
			}
			break;
		case 'd':
			if (parse_positive_seconds(optarg, UINT_MAX, &options->duration) != 0)
			{
				fprintf(stderr, "Durata non valida: %s\n", optarg);
				return OPTIONS_INVALID;
			}
			break;
		case 'T':
			if (parse_positive_seconds(optarg, UINT_MAX, &options->snmp_timeout_seconds) != 0)
			{
				fprintf(stderr, "Timeout non valido: %s\n", optarg);
				return OPTIONS_INVALID;
			}
			break;
		case 'r':
			if (parse_non_negative_int(optarg, UINT_MAX, &options->snmp_retries) != 0)
			{
				fprintf(stderr, "Numero di tentativi non valido: %s\n", optarg);
				return OPTIONS_INVALID;
			}
			break;
		case 't':
			options->enable_telegram_monitor = 1;
			break;
		case 'V':
			printf("fusionmoduled %s\n", FUSIONMODULE_MONITOR_VERSION);
			return OPTIONS_VERSION_SHOWN;
		case 'h':
			print_usage(argv[0]);
			return OPTIONS_HELP_SHOWN;
		case OPTION_CHECK: 
			options->check_only = 1;
			break;
		case OPTION_WHITELIST:
			options->whitelist_path = optarg;
			break;
		case OPTION_PROCESS_LIMIT_DRY_RUN:
			options->process_limit_dry_run = 1;
			break;
		case OPTION_PROCESS_LIMIT:
			options->process_limit = 1;
			break;
		case OPTION_CGROUP_ROOT:
			options->cgroup_root = optarg;
			break;
		case OPTION_CPU_SENSOR:
			options->cpu_limit_sensor = optarg;
			break;
		default:
			print_usage(argv[0]);
			return OPTIONS_INVALID;
		}
	}

	/*CONTROLLI OPZIONI CONFLITTUALI */
	if (options->process_limit && options->process_limit_dry_run)
	{
		fprintf(stderr, "--process-limit e --process-limit-dry-run non si possono usare insieme.\n");
		return OPTIONS_INVALID;
	}

	// Se ci sono argomenti rimanenti, considerali come l'host ECC
	if (optind < argc)
	{
		if (argc - optind > 1)
		{
			fprintf(stderr, "Troppi argomenti: indicare un solo agente.\n");
			return OPTIONS_INVALID;
		}
		if (host_from_flag)
		{
			fprintf(stderr, "Agente indicato sia con -H sia come argomento.\n");
			return OPTIONS_INVALID;
		}
		options->ecc_host = argv[optind];
	}
	return OPTIONS_OK;
}

/**
 * Verifica che tutti i parametri SNMP v3 siano stati forniti.
 * @return 0 se sono validi, -1 altrimenti dopo aver stampato l'errore.
 */
int check_required_options(const program_options_t *options)
{
	if (is_empty(options->ecc_host))
	{
		fprintf(stderr, "Imposta l'host come argomento, con -H o con ECC_HOST.\n");
		return -1;
	}
	if (is_empty(options->snmp_user))
	{
		fprintf(stderr, "Imposta l'utente SNMP con -u o con SNMP_USER.\n");
		return -1;
	}
	if (is_empty(options->snmp_sec_level))
	{
		fprintf(stderr, "Imposta il livello di sicurezza con -l o con SNMP_SEC_LEVEL.\n");
		return -1;
	}

	const char *level = options->snmp_sec_level;
	int level_known = strcmp(level, "noAuthNoPriv") == 0 ||
			  strcmp(level, "authNoPriv") == 0 ||
			  strcmp(level, "authPriv") == 0;
	if (!level_known)
	{
		fprintf(stderr, "Livello di sicurezza non valido: %s (valori: noAuthNoPriv, authNoPriv, authPriv)\n",
			level);
		return -1;
	}

	int needs_auth = strcmp(level, "noAuthNoPriv") != 0;
	int needs_priv = strcmp(level, "authPriv") == 0;
	if (needs_auth && is_empty(options->snmp_auth_proto))
	{
		fprintf(stderr, "Imposta il protocollo di autenticazione con -a o con SNMP_AUTH_PROTO.\n");
		return -1;
	}
	if (needs_auth && is_empty(options->snmp_auth_pass))
	{
		fprintf(stderr, "Imposta la password di autenticazione con -A o con ECC800_SNMP_AUTH_PASS.\n");
		return -1;
	}
	if (needs_priv && is_empty(options->snmp_priv_proto))
	{
		fprintf(stderr, "Imposta il protocollo di cifratura con -x o con SNMP_PRIV_PROTO.\n");
		return -1;
	}
	if (needs_priv && is_empty(options->snmp_priv_pass))
	{
		fprintf(stderr, "Imposta la password di cifratura con -X o con ECC800_SNMP_PRIV_PASS.\n");
		return -1;
	}
	if (options->cpu_limit_sensor != NULL &&
	    !cpu_limit_sensor_valid(options->cpu_limit_sensor))
	{
		fprintf(stderr, "Sensore per la limitazione CPU non valido: %s\n",
			options->cpu_limit_sensor);
		return -1;
	}
	return 0;
}

/**
 * Se -M non e stato indicato, usa la directory $HOME/MIB.
 * @param mib_path Buffer che ospita il percorso costruito.
 * @return 0 se options->mib_dir e valida, -1 in caso di errore.
 */
int resolve_mib_dir(program_options_t *options, char *mib_path, size_t size)
{
	if (options->mib_dir != NULL) {
		return 0;
	}

	const char *home = getenv("HOME");
	if (home == NULL || home[0] == '\0') {
		fprintf(stderr, "HOME non impostata: specifica la directory MIB con -M.\n");
		return -1;
	}

	int written = snprintf(mib_path, size, "%s/%s", home, ECC_DEFAULT_MIB_SUBDIR);
	if (written < 0 || (size_t)written >= size) {
		fprintf(stderr, "Percorso MIB troppo lungo.\n");
		return -1;
	}
	options->mib_dir = mib_path;
	return 0;
}

