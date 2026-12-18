#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "process_scan.h"
#include "cgroup_limit.h"

// Flag che indica un thread del kernel in /proc/<pid>/stat
#define PROCESS_PF_KTHREAD 0x00200000u 

/* Scrive nel log se disponibile (nei test il log puo essere NULL). */
// Indica al compilatore che scan_log accetta argomenti come printf
__attribute__((format(printf, 2, 3)))
static void scan_log(daemon_log_t *log, const char *format, ...)
{
	if (log == NULL || log->file == NULL)
		return;
	char message[1024];
	va_list args;
	va_start(args, format);
	vsnprintf(message, sizeof(message), format, args);
	va_end(args);
	daemon_log_write(log, "%s", message);
}

// Analizza una singola riga della whitelist e popola la struttura rule.
// @return 1 regola valida, 0 riga vuota o commento, -1 riga non valida.
int whitelist_parse_line(const char *line, whitelist_rule_t *rule)
{
	char buffer[1024];
	size_t length = strlen(line);
	if (length >= sizeof(buffer))
		return -1;
	memcpy(buffer, line, length + 1);

	// strchr cerca il carattere '#' per rimuovere eventuali commenti dalla riga
	char *comment = strchr(buffer, '#');
	if (comment != NULL)
		*comment = '\0';

	
	const char *separators = " \t\r\n";
	// Variabile di salvataggio per strtok_r, 
	// mantiene lo stato della tokenizzazione tra chiamate successive.
	char *save = NULL;
	//strtok_r tokenizza la stringa buffer usando i separatori specificati, 
	//salvando lo stato in save tra le chiamate successive.
	char *kind = strtok_r(buffer, separators, &save);// tipo di regola (unit o exe)
	if (kind == NULL)
		return 0;

	char *value = strtok_r(NULL, separators, &save); // valore della regola (nome unit o percorso exe)
	char *option = strtok_r(NULL, separators, &save); // opzione della regola (es. "inherit")
	char *option_value = strtok_r(NULL, separators, &save); // valore dell'opzione (es. "yes" o "no")
	char *extra = strtok_r(NULL, separators, &save); // eventuali token extra non validi
	if (value == NULL || extra != NULL)
		return -1;

	// Controlla che il valore della regola non sia troppo lungo per la struttura rule.
	size_t value_length = strlen(value);
	if (value_length >= sizeof(rule->value))
		return -1;

	// Inizializza la struttura parsed con valori di default.
	whitelist_rule_t parsed;
	parsed.inherit = 1; // valore di default per l'opzione inherit
	if (strcmp(kind, "unit") == 0)
	{
		//controlla che il nome dell'unità non contenga '/' e contenga almeno un '.'
		if (strchr(value, '/') != NULL || strchr(value, '.') == NULL)
			return -1;
		parsed.kind = WHITELIST_UNIT;// assegna il tipo di regola come unit

	} 
	else if (strcmp(kind, "exe") == 0) 
	{
		// il percorso dell'eseguibile deve essere assoluto
		// per non dipendere dalla dir corrente
		if (value[0] != '/')
		{
			return -1;
		}	
			
		parsed.kind = WHITELIST_EXE;

	} else 
	{
		return -1;
	}

	if (option != NULL) 
	{
		if (strcmp(option, "inherit") != 0 || option_value == NULL)
		{

			return -1;
		}
			
		if (strcmp(option_value, "no") == 0)
		{
			parsed.inherit = 0;

			
		}
		else if (strcmp(option_value, "yes") != 0) 
		{
			return -1;
		}
	}

	// Copia il valore della regola nella struttura parsed.
	memcpy(parsed.value, value, value_length + 1);
	// Assegna la struttura parsed alla regola effettiva.
	*rule = parsed;
	return 1;
}

void whitelist_free(process_whitelist_t *whitelist)
{
	free(whitelist->rules);
	whitelist->rules = NULL;
	whitelist->count = 0;
}

int whitelist_load(const char *path, process_whitelist_t *whitelist, daemon_log_t *log)
{
	whitelist->rules = NULL;
	whitelist->count = 0;
	whitelist->invalid_lines = 0;

	FILE *file = fopen(path, "r");
	if (file == NULL) {
		int error = errno;
		scan_log(log, "Whitelist %s non leggibile (%s): classificazione processi disattivata.",
			 path, strerror(error));
		return -1;
	}

	char *line = NULL;
	size_t capacity = 0;
	size_t number = 0;
	int status = 0;
	while (getline(&line, &capacity, file) != -1) {
		number++;
		whitelist_rule_t rule;
		int parsed = whitelist_parse_line(line, &rule);
		if (parsed < 0) {
			whitelist->invalid_lines++;
			scan_log(log, "Whitelist %s, riga %zu non valida: ignorata.", path, number);
			continue;
		}
		if (parsed == 0)
			continue;
		whitelist_rule_t *grown = realloc(whitelist->rules,
						  (whitelist->count + 1) * sizeof(*grown));
		if (grown == NULL) {
			status = -1;
			break;
		}
		whitelist->rules = grown;
		whitelist->rules[whitelist->count++] = rule;
	}
	free(line);
	fclose(file);

	if (status != 0) {
		whitelist_free(whitelist);
		scan_log(log, "Memoria insufficiente per la whitelist %s.", path);
		return -1;
	}
	scan_log(log, "Whitelist %s caricata: %zu regole, %zu righe ignorate.",
		 path, whitelist->count, whitelist->invalid_lines);
	return 0;
}

/* Unit = ultimo componente ".service" del percorso, altrimenti ultimo ".scope". */
void process_unit_from_cgroup(const char *cgroup, char *unit, size_t size)
{
	const char *service = NULL, *scope = NULL;
	size_t service_length = 0, scope_length = 0;
	const char *p = cgroup;
	while (*p != '\0') 
	{
		// Salta eventuali slash iniziali
		while (*p == '/')
			p++;

		// salva inizio del componente del cgroup corrente
		const char *start = p;

		// scorri fino alla fine del componente del cgroup corrente o alla fine della stringa
		while (*p != '\0' && *p != '/')
			p++;

		// calcola la lunghezza del componente del cgroup corrente
		size_t length = (size_t)(p - start);

		// Controlla se il componente corrente è un servizio o uno scope
		if (length > 8 && memcmp(start + length - 8, ".service", 8) == 0)
		 {
			service = start;
			service_length = length;
		} else if (length > 6 && memcmp(start + length - 6, ".scope", 6) == 0) 
		{
			scope = start;
			scope_length = length;
		}
	}

	if (size == 0) 
		return;

	// scegli il componente cgroup da usare come unità: service se presente, altrimenti scope
	const char *chosen = service != NULL ? service : scope;
	size_t length = service != NULL ? service_length : scope_length;
	if (chosen == NULL || length >= size) {
		unit[0] = '\0';
		return;
	}
	// Copia il componente scelto nella variabile unit
	memcpy(unit, chosen, length);
	unit[length] = '\0';
}

// Legge un file di piccole dimensioni in memoria, aggiungendo il terminatore nullo.
static int read_small_file(const char *path, char *buffer, size_t size)
{
	FILE *file = fopen(path, "r");
	if (file == NULL)
		return -1;
	size_t read = fread(buffer, 1, size - 1, file);
	int failed = ferror(file);
	fclose(file);
	if (failed)
		return -1;
	buffer[read] = '\0';
	return 0;
}

/* Legge le informazioni di un processo dal filesystem /proc. */
int process_read_info(const char *proc_root, pid_t pid, process_info_t *info)
{
	char path[PATH_MAX];
	char stat_text[1024];
	// Inizializza la struttura info a zero
	memset(info, 0, sizeof(*info)); 
	info->pid = pid;

	//snprintf costruisce path di stat del processo
	int written = snprintf(path, sizeof(path), "%s/%d/stat", proc_root, (int)pid);
	if (written < 0 || (size_t)written >= sizeof(path))
		return -1;
	// Legge il contenuto del file stat del processo in stat_text
	if (read_small_file(path, stat_text, sizeof(stat_text)) != 0)
		return -1;

	/* Il nome tra parentesi puo contenere spazi e parentesi: si parte dall'ultima ')'. */
	// Trova l'ultima parentesi chiusa per determinare la fine del nome del processo
	char *name_end = strrchr(stat_text, ')');
	if (name_end == NULL)
		return -1;
	int ppid;
	unsigned int flags; // bitmask dei flag del processo
	if (sscanf(name_end + 1, " %*c %d %*d %*d %*d %*d %u", &ppid, &flags) != 2)
		return -1;
	info->ppid = ppid;
	// determina se il processo è kernel 
	// i processi kernel sono fork del processo con PID 2 (kthreadd)
	// l'operazione & verifica se il flag PROCESS_PF_KTHREAD è impostato nei flags del processo
	info->is_kthread = (flags & PROCESS_PF_KTHREAD) != 0 || pid == 2 || ppid == 2;

	// Costruisce il path del link simbolico all'eseguibile del processo
	snprintf(path, sizeof(path), "%s/%d/exe", proc_root, (int)pid);
	// Legge il link simbolico all'eseguibile del processo in info->exe
	ssize_t length = readlink(path, info->exe, sizeof(info->exe) - 1);
	//readlink non aggiunge il terminatore nullo, quindi lo aggiungo manualmente
	if (length > 0)
		info->exe[length] = '\0';
	else
		info->exe[0] = '\0'; /* thread del kernel o processo di un altro utente */

	// leggi le informazioni di cgroup del processo dal file cgroup
	char cgroup_text[2048];
	snprintf(path, sizeof(path), "%s/%d/cgroup", proc_root, (int)pid);
	if (read_small_file(path, cgroup_text, sizeof(cgroup_text)) != 0)
		return -1;
	char *line = cgroup_text;
	while (line != NULL && *line != '\0') 
	{
		// Trova la fine della linea corrente nel file cgroup
		char *next = strchr(line, '\n');
		if (next != NULL)
			*next++ = '\0';

		// Controlla se la linea corrente rappresenta il cgroup di default (0::)

		if (strncmp(line, "0::", 3) == 0) 
		{
			// line + 3 punta alla parte del cgroup dopo "0::"
			snprintf(info->cgroup, sizeof(info->cgroup), "%s", line + 3);
			break;
		}
		line = next;
	}
	process_unit_from_cgroup(info->cgroup, info->unit, sizeof(info->unit));
	return 0;
}

static int rule_matches(const whitelist_rule_t *rule, const process_info_t *info,
			const process_info_t *parent_process_info_ptr)
{
	/*
	 * In user.slice l'unit e quella di una sessione o del gestore utente, che
	 * puo' portare lo stesso nome di un servizio di sistema (es. dbus.service):
	 * una regola "unit" protegge solo i servizi di sistema.
	 */
	if (rule->kind == WHITELIST_UNIT && cgroup_in_limited_slice(info->cgroup))
		return 0;

	// Determina quale valore del processo confrontare con la regola: unità o eseguibile
	const char *own = rule->kind == WHITELIST_UNIT ? info->unit : info->exe;
	// se il valore del processo è vuoto o non corrisponde alla regola, non c'è corrispondenza
	if (own[0] == '\0' || strcmp(own, rule->value) != 0)
		return 0;

	// Se la regola non è ereditabile, controlla se il genitore corrisponde alla regola
	if (!rule->inherit && parent_process_info_ptr != NULL) 
	{
		const char *inherited = rule->kind == WHITELIST_UNIT ?
			parent_process_info_ptr->unit : parent_process_info_ptr->exe;
		if (strcmp(inherited, rule->value) == 0)
			return 0;
	}
	return 1;
}

/* Decide solo da exe reale e unit, mai dal nome del processo (falsificabile). */
// Classifica un processo come escluso, protetto o limitabile in base alla whitelist
process_class_t process_classify(const process_whitelist_t *whitelist,
								const process_info_t *info,
								const process_info_t *parent_process_info_ptr)
{
	if (info->pid == 1 || info->is_kthread)
		return PROCESS_EXCLUDED;

	// scorri whitelist
	for (size_t i = 0; i < whitelist->count; i++) 
	{
		// controlla se la regola corrente corrisponde al processo
		if (rule_matches(&whitelist->rules[i], info, parent_process_info_ptr))
			return PROCESS_PROTECTED;
	}
	return PROCESS_LIMITABLE;
}

// controlla se il nome della entry è un numero (PID)
static int is_pid_name(const char *name)
{
	if (*name == '\0')
		return 0;
	for (const char *c = name; *c != '\0'; c++) {
		if (!isdigit((unsigned char)*c))
			return 0;
	}
	return 1;
}

int process_scan(const char *proc_root, const process_whitelist_t *whitelist,
		 process_scan_summary_t *summary, daemon_log_t *log, int detailed,
		 const char *cgroup_root)
{
	// Inizializza il sommario della scansione a zero
	memset(summary, 0, sizeof(*summary));
	DIR *dir = opendir(proc_root);
	if (dir == NULL) {
		int error = errno;
		scan_log(log, "Impossibile aprire %s: %s", proc_root, strerror(error));
		return -1;
	}

	struct dirent *entry;
	// readdir legge le entries della directory proc
	while ((entry = readdir(dir)) != NULL) 
	{
		// se il nome della entry non è il PID di un processo, salta
		if (!is_pid_name(entry->d_name))
			continue; 
		// salva il PID come valore numerico
		long value = strtol(entry->d_name, NULL, 10);
		if (value <= 0 || value > INT_MAX)
			continue;

		process_info_t info, parent_info;
		const process_info_t *parent_process_info_ptr = NULL;
		// Leggi le informazioni del processo corrente e salva in info
		int process_read_res = process_read_info(proc_root, (pid_t)value, &info);
		if (process_read_res != 0) // se fallisce la lettura
		{
			summary->vanished_count++; /* terminato durante la lettura */
			continue;
		}
		
		int parent_read_res = -1;
		if (info.ppid > 0) // se il processo ha un genitore valido
		{
			// Leggi le informazioni del genitore e salva in parent_info
			parent_read_res = process_read_info(proc_root, info.ppid, &parent_info);
		}
		// Se la lettura del genitore ha avuto successo
		if (parent_read_res == 0)
		{
			// aggiorna il puntatore alle informazioni del genitore
			parent_process_info_ptr = &parent_info;
		}

		// Classifica il processo corrente in base alla whitelist e alle informazioni del genitore (se presenti)
		process_class_t class = process_classify(whitelist, &info, parent_process_info_ptr);

		const char *label;
		switch (class) 
		{
			case PROCESS_EXCLUDED:
				summary->excluded_count++;
				label = "escluso";
				break;
			case PROCESS_PROTECTED:
				summary->protected_count++;
				label = "protetto";
				break;
			default:
				summary->limitable_count++;
				label = "limitabile";
				break;
		}

		// un processo protetto non deve stare in user.slice, che viene limitata
		int misplaced = class == PROCESS_PROTECTED && cgroup_in_limited_slice(info.cgroup);
		if (misplaced) {
			summary->misplaced_count++;
			// solo con la limitazione attiva; i limitabili e gli esclusi non si toccano mai
			if (cgroup_root != NULL && cgroup_protect_pid(cgroup_root, info.pid, log) == 0)
				summary->moved_count++;
		}
		if (detailed && class != PROCESS_EXCLUDED) 
		{
			scan_log(log, "Processo %d %s%s: exe=%s unit=%s", (int)info.pid, label,
				 misplaced ? " (in " CGROUP_LIMITED_SLICE ")" : "",
				 info.exe[0] != '\0' ? info.exe : "?",
				 info.unit[0] != '\0' ? info.unit : "?");
		}
	}
	closedir(dir);

	if (detailed || summary->moved_count > 0)
	{
		scan_log(log, "Scansione processi%s: %zu protetti (%zu in " CGROUP_LIMITED_SLICE
			 ", %zu spostati), %zu limitabili, %zu esclusi, %zu scomparsi.",
			 cgroup_root == NULL ? " (prova, nessun processo spostato)" : "",
			 summary->protected_count, summary->misplaced_count, summary->moved_count,
			 summary->limitable_count, summary->excluded_count, summary->vanished_count);
	}
	return 0;
}
