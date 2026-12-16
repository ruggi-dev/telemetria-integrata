# Telemetria integrata

Monitor integrato delle metriche CPU e I/O locali e dei sensori SNMP del
FusionModule800 per Linux e WSL 2.

## Problemi e modifiche da apportare

Se il messaggio di rientro di un allarme non viene ricevuto, lo scheduler
potrebbe restare in stato di allarme attivo, anche se finora ogni messaggio SNMP
è stato letto con successo. Dopo 3 letture allarmi fallite di seguito l'elenco
non viene più usato per la limitazione della CPU.

## Funzionalità

- Campionamento periodico di CPU e traffico I/O del sistema locale.
- Lettura SNMPv3 di 50 sensori ECC800 (temperature, potenze, umidità,
  sicurezza fisica, stato di UPS e batterie) e degli allarmi attivi.
- Registrazione dei campioni e delle transizioni di allarme in CSV e log.
- Avviso quando la centralina non risponde per diversi campioni di fila, con
  rientro, inviato anche su Telegram.
- Dashboard Telegram opzionale, con viste per categoria (temperature,
  alimentazione, sicurezza e stato UPS, sistema), storico degli allarmi e
  notifiche di apertura e rientro.
- Intervallo e durata della raccolta configurabili, con arresto tramite
  `Ctrl+C` o `SIGTERM`.

## Requisiti

Il programma legge `/proc/stat`, `/proc/diskstats` e `/sys/dev/block`, quindi
non funziona come applicazione nativa Windows.

Su Ubuntu o Ubuntu in WSL 2 installa gli strumenti e le librerie per entrambi
i programmi:

```bash
sudo apt update
sudo apt install build-essential pkg-config libsnmp-dev libcurl4-openssl-dev libjson-c-dev
```

## Compilazione

Dalla cartella del progetto compila il monitor e la dashboard Telegram:

```bash
make
```

Per eseguire i test:

```bash
make check                    # tutti i test
make test                     # solo il daemon
make test-telegram-dashboard  # solo la dashboard
```

`make check` esegue entrambe le suite; `make test` verifica il daemon e
`make test-telegram-dashboard` la dashboard. I test non interrogano la centralina reale: il timeout SNMP viene
verificato con un socket UDP locale. Per il daemon e i test SNMP serve il MIB
Huawei in `$HOME/MIB`; per il daemon si può scegliere un'altra directory con
`-M`, mentre per i test si usa `ECC_MIB_DIR`.

Il Makefile crea `build/fusionmodule-daemon` e `build/telegram-dashboard`.
Per compilare solo il daemon, senza le librerie Telegram, usare
`make fusionmodule-daemon`; per la sola dashboard `make telegram-dashboard`.

Ogni sorgente viene compilato in un file oggetto in `build/obj/`. Le
dipendenze dagli header sono generate in automatico (`-MMD -MP`), quindi dopo
una modifica vengono ricompilati solo i file interessati. Le librerie esterne
(Net-SNMP, libcurl, json-c) sono trovate con `pkg-config`, che deve essere
installato.

Entrambi i programmi usano le stesse opzioni:

| Gruppo | Opzioni |
|---|---|
| Fisse del progetto | `-std=gnu99 -Iinclude -D_GNU_SOURCE` |
| Warning | `-Wall -Wextra -Wformat -Werror=format-security` |
| Hardening | `-fstack-protector-strong -fstack-clash-protection -fcf-protection` |
| `CFLAGS` (predefinito) | `-O2 -g` |
| `CPPFLAGS` (predefinito) | `-D_FORTIFY_SOURCE=3` |
| `LDFLAGS` (predefinito) | `-Wl,-z,relro -Wl,-z,now` |

`CC`, `CFLAGS`, `CPPFLAGS`, `LDFLAGS` e `LDLIBS` si possono sovrascrivere da
riga di comando senza perdere le opzioni fisse, i warning e l'hardening:

```bash
make CFLAGS='-O0 -g'   # build per il debug
make CC=clang          # altro compilatore
```

Per ricompilare da zero (`make clean` cancella l'intera cartella `build/`):

```bash
make clean
make
```

I sorgenti C sono in `src/`, gli header in `include/` e i test in `tests/`. Gli
eseguibili compilati vengono collocati in `build/` e i CSV generati dal daemon
in `output/`. Le altre cartelle hanno queste funzioni:

| Cartella | Contenuto |
|---|---|
| `scripts/` | strumenti ausiliari: `ecc-check` (lettura SNMP dei sensori) e `csv_analysis.py` (statistiche di un CSV) |
| `scripts/analisi/` | analisi già fatte sui CSV del daemon: script Python e relativi risultati |
| `packaging/systemd/` | unit del daemon e slice protetta, copiate da `make install` in `/etc/systemd/system` |
| `packaging/telemetria/` | modelli di `whitelist.conf` e `env`, copiati da `make install` in `/etc/telemetria` |

### Struttura dei sorgenti

Il daemon è diviso in moduli per argomento; ogni file `src/<modulo>.c` ha il
proprio header `include/<modulo>.h`.

| File | Contenuto |
|---|---|
| `fusionmodule_daemon.c` | `main`: sequenza di avvio, campionamento e arresto |
| `options.c` | opzioni da riga di comando e variabili d'ambiente, `--help`, validazione e configurazione SNMP |
| `startup.c` | percorsi di CSV ed eventi, apertura e chiusura delle risorse, modalità `--check` |
| `signals.c` | gestione di `SIGINT`/`SIGTERM` (flag `stopping`) e `report_error` |
| `time_utils.c` | timestamp, intervalli, attesa e avanzamento delle scadenze |
| `sampling.c` | ciclo di campionamento, campioni saltati, lettura periodica degli allarmi |
| `alarms.c` | eventi `NUOVO`/`RIENTRATO`, confronto tra allarmi, conteggi per gravità |
| `cpu_throttle.c` | sensore e allarme di temperatura, stato di limitazione CPU |
| `csv_writer.c` | apertura dei file di output (0600), righe e intestazione del CSV |
| `telegram_launcher.c` | avvio e arresto del processo `telegram-dashboard` |
| `snmp_metrics.c`, `snmp_oid.c` | sessione SNMPv3, lettura di sensori e allarmi ECC800 |
| `metrics.c` | contatori CPU e I/O da `/proc` |
| `process_scan.c` | whitelist e classificazione dei processi per la limitazione CPU (solo prova) |
| `daemon_log.c` | log del daemon |
| `cli.c` | conversione dei valori numerici delle opzioni |
| `telegram_dashboard.c` | programma separato della dashboard Telegram |

I tipi condivisi sono in `include/monitor.h` (stato del ciclo, `monitor_t`),
`include/alarms.h` (tracker allarmi), `include/options.h` (opzioni del
programma) e `include/startup.h` (risorse aperte, `daemon_resources_t`).
Il Makefile elenca i moduli in `MODULE_SRCS`: un nuovo modulo del daemon va
aggiunto a quella lista.

## Avvio

Il daemon usa **SNMPv3**. Imposta nell'ambiente l'indirizzo della centralina
e le credenziali corrispondenti alla configurazione ECC800, ad esempio:

```bash
# SNMPv3 (parametri comuni)
# Tutte le variabili vanno esportate (export) nella stessa shell che avvia il
# daemon: una variabile senza export non è visibile al programma.
# Le variabili SNMP_DORADO_HOST, DORADO_SNMP_AUTH_PASS e DORADO_SNMP_PRIV_PASS
# riguardano lo storage Dorado e non sono lette da fusionmodule-daemon.
# Non salvare le password reali nel repository.
export SNMP_USER='utente-snmp'
export SNMP_AUTH_PROTO='SHA256'
export SNMP_PRIV_PROTO='AES-256'
export SNMP_SEC_LEVEL='authPriv'

# SNMPv3 ECC800
export ECC_HOST='indirizzo-centralina'
read -rs -p 'Password autenticazione SNMP: ' ECC800_SNMP_AUTH_PASS; printf '\n'
read -rs -p 'Password cifratura SNMP: ' ECC800_SNMP_PRIV_PASS; printf '\n'
export ECC800_SNMP_AUTH_PASS ECC800_SNMP_PRIV_PASS

./build/fusionmodule-daemon
```

Sostituisci indirizzo, utente e protocolli con quelli configurati sulla tua
centralina. Non inserire password reali nel sorgente, nel README o negli
argomenti del comando.

Il livello di sicurezza può essere `noAuthNoPriv`, `authNoPriv` o `authPriv`.
Sono obbligatori host, utente e livello; protocollo e password di
autenticazione servono solo con `authNoPriv` e `authPriv`, protocollo e
password di cifratura solo con `authPriv`.

I nomi di protocollo riconosciuti sono:

- Autenticazione: `MD5`, `SHA`, `SHA-1`, `SHA-224`, `SHA-256`,
  `SHA-384`, `SHA-512`; sono accettate anche le forme senza trattino da
  `SHA224` a `SHA512`.
- Cifratura: `DES`, `AES`, `AES-128`, `AES-192`, `AES-256`.

La disponibilità effettiva dipende dalla libreria Net-SNMP installata e dalla
configurazione della centralina. `authPriv` usa autenticazione e cifratura;
`authNoPriv` non cifra i dati e `noAuthNoPriv` non offre né autenticazione né
cifratura. Proteggi adeguatamente le variabili d'ambiente e usa una rete
appropriata per i dati monitorati.

Il processo rimane in primo piano e termina con `Ctrl+C` o `SIGTERM`.

### Opzioni

```text
fusionmodule-daemon [opzioni] [agente]
```

L'agente si indica come argomento posizionale oppure con `-H`
(non entrambi); se manca si usa `ECC_HOST`. Sono accettati `host`,
`host:porta` e `udp:host:porta`. Le opzioni SNMP usano le stesse lettere di
`snmpget`/`snmpwalk` e hanno la precedenza sulle variabili d'ambiente.

| Opzione           | Significato | Variabile equivalente |
| --- | --- | --- |
| `-H host`                  | agente SNMP | `ECC_HOST` |
| `-u utente`                | utente SNMPv3 | `SNMP_USER` |
| `-l livello`               | `noAuthNoPriv`, `authNoPriv`, `authPriv` | `SNMP_SEC_LEVEL` |
| `-a protocollo`            | protocollo di autenticazione | `SNMP_AUTH_PROTO` |
| `-A password`              | password di autenticazione (almeno 8 caratteri) | `ECC800_SNMP_AUTH_PASS` |
| `-x protocollo`            | protocollo di cifratura | `SNMP_PRIV_PROTO` |
| `-X password`              | password di cifratura (almeno 8 caratteri) | `ECC800_SNMP_PRIV_PASS` |
| `-r numero`                | tentativi per richiesta (predefinito 0) | - |
| `-T secondi`, `--timeout`  | timeout per richiesta (predefinito 1) | - |
| `-E engineID`              | context engine ID in esadecimale | - |
| `-m moduli`                | moduli MIB separati da `:` (predefinito `ALL`) | - |
| `-M directory`             | directory MIB separate da `:` (predefinita `$HOME/MIB`) | - |
| `-o file`                  | file CSV; se esiste viene **sovrascritto** | - |
| `-i secondi`, `--interval` | intervallo tra i campioni, intero positivo (predefinito 1) | - |
| `-d secondi`, `--duration` | durata della raccolta; senza, continua fino a Ctrl+C o SIGTERM | - |
| `-t`, `--telegram`         | avvia anche la dashboard Telegram associata al CSV | - |
| `--check`                  | verifica la connessione e la lettura dei sensori, poi esce | - |
| `--whitelist file`         | whitelist dei processi protetti (predefinita `/etc/telemetria/whitelist.conf`) | - |
| `--process-limit-dry-run`  | classifica i processi e scrive il risultato nel log, senza limitare nulla | - |
| `-V`, `--version`          | mostra la versione ed esce | - |
| `-h`, `--help`             | mostra l'aiuto | - |

Le password passate con `-A` e `-X` restano visibili in `ps` e nella
cronologia della shell: per l'uso normale preferisci le variabili d'ambiente.

`--check` controlla opzioni e protocolli, apre la sessione SNMP, legge una
volta i sensori e stampa quanti sono stati letti e quali hanno dato errore.
Non crea CSV, log, file eventi né dashboard Telegram. Esce con 0 se tutti i
sensori sono stati letti, con 1 altrimenti:

```bash
./build/fusionmodule-daemon --check
```

Ad esempio, per raccogliere per un minuto con un campione ogni cinque secondi:

```bash
./build/fusionmodule-daemon -i 5 -d 60
```

La durata decorre dalla lettura iniziale dei contatori locali. Un campione
previsto esattamente alla scadenza può essere eseguito, a meno che un ciclo
precedente non abbia già raggiunto la fine della raccolta. Una richiesta SNMP
già avviata può far terminare il programma dopo la durata indicata. Se la
durata è inferiore all'intervallo, non viene registrato alcun campione.

## Installazione come servizio

Il daemon gira come root nella slice `telemetria-protected.slice`, che non
viene mai limitata; `telegram-dashboard` è un suo figlio e ci resta.

```bash
make
sudo make install MIB_SRC=$HOME/MIB
sudo nano /etc/telemetria/env        # credenziali SNMP e Telegram (0600)
sudo systemctl daemon-reload
sudo systemctl enable --now fusionmodule-daemon
systemd-cgls -u telemetria-protected.slice
```

`make install` copia i binari in `/usr/local/bin`, le unit in
`/etc/systemd/system`, i MIB in `/usr/local/share/telemetria/mib` e, solo se
non esistono già, `/etc/telemetria/whitelist.conf` e `/etc/telemetria/env`.
`MIB_SRC` va passato esplicitamente perché con `sudo` `$HOME` diventa `/root`.
CSV e log finiscono in `/var/lib/telemetria/output/`.
`sudo make uninstall` rimuove binari e unit, non la configurazione.

## Classificazione dei processi (prova)

Primo passo della limitazione dei processi non critici in base allo stato CPU.
Con `--process-limit-dry-run` il daemon legge una whitelist, scansiona `/proc`
e scrive nel log quali processi proteggerebbe e quali limiterebbe.
**Nessun processo viene spostato e nessun limite viene applicato.** Senza
l'opzione il daemon si comporta come prima e non legge la whitelist.

### Whitelist

File di testo, una regola per riga; `#` inizia un commento:

```text
unit dbus.service                     # unit systemd (dal cgroup del processo)
exe  /usr/local/bin/telegram-dashboard  # percorso assoluto dell'eseguibile reale
unit xrdp-sesman.service inherit no   # protegge il servizio ma non i processi figli
```

- `unit` confronta la unit systemd ricavata da `/proc/<pid>/cgroup`
  (ultimo componente `.service`, altrimenti `.scope`).
- `exe` confronta il percorso reale in `/proc/<pid>/exe`.
- `inherit no`: un figlio con la stessa unit o lo stesso eseguibile del padre
  resta limitabile (utile per non proteggere le sessioni desktop di xrdp).
- Il nome del processo non viene mai usato, perché qualsiasi utente può
  cambiarlo.
- Una riga non valida viene ignorata e segnalata nel log con il suo numero; se
  il file manca, la classificazione viene disattivata e il daemon continua.

Il file deve appartenere a root e non essere scrivibile dall'utente del daemon:

```bash
sudo mkdir -p /etc/telemetria
sudo cp whitelist.conf /etc/telemetria/whitelist.conf
sudo chmod 644 /etc/telemetria/whitelist.conf
```

### Avvio e risultato

```bash
./build/fusionmodule-daemon --process-limit-dry-run -d 30
grep -E 'Whitelist|Processo|Scansione processi' <log del daemon>
```

Ogni processo è classificato come:

| Classe | Processi |
| --- | --- |
| escluso | PID 1 e thread del kernel, mai toccati |
| protetto | corrisponde a una regola della whitelist |
| limitabile | tutti gli altri |

La scansione avviene al primo campione, ogni 10 campioni
(`PROCESS_SCAN_EVERY_SAMPLES`) e a ogni cambio di stato CPU. Al primo campione e
ai cambi di stato il log contiene una riga per processo, altrimenti solo il
riepilogo. Un errore di scansione è registrato nel log e non ferma il daemon.

Note:

- I processi protetti sono segnalati "fuori da `telemetria-protected.slice`"
  finché quella slice non viene creata (passo successivo).
- Senza root il daemon non legge l'eseguibile dei processi di altri utenti
  (`exe=?`): per questi valgono solo le regole `unit`. Con `sudo -E` vengono
  lette entrambe, ma log e CSV risultano di proprietà di root.

I test (`make test`) usano una `/proc` finta in `/tmp` e non richiedono root.

## Metriche, allarmi e file prodotti

Il programma crea `output/` nella directory corrente se necessario e scrive un
CSV e un log con nomi univoci. Ogni ciclo ha le colonne `timestamp`, `origine`,
`metrica`, `valore`, `unita` ed `errore`: due righe per CPU/I/O locali, una per
ognuno dei 50 OID del raccoglitore SNMP e tre conteggi (`alarms_critical`,
`alarms_major`, `alarms_minor`). Il timestamp identifica l'inizio del campione;
le richieste SNMP seguono la lettura delle metriche locali, quindi i valori non
sono necessariamente simultanei. Quando cambia l'elenco degli allarmi, il CSV
contiene anche una riga `origine=alarm` con l'evento, l'indice, la gravità e
il testo, oltre all'ora di inizio comunicata dall'ECC800, eventualmente
corretta dall'offset descritto sotto. Per `NUOVO` e `RIENTRATO` il campo
`timestamp` è l'ora in cui il daemon ha rilevato l'evento, così il CSV resta
in ordine cronologico; l'ora di inizio ECC800 è nella descrizione
(`ora ECC800: ...`, oppure `non disponibile`).
Il CSV è la sorgente dello storico consultabile da Telegram. Il log principale
rimane in `output/`; se si specifica un CSV con `-o`, il log eventi
`*.alarms.log` viene creato accanto a quel CSV. Anche il log eventi deve essere
un nuovo file.


Per impostazione predefinita il daemon sottrae 6 ore e 58 minuti dall'ora
degli allarmi ECC800. Il valore è un'**ipotesi**, stimata confrontando gli
orologi all'installazione (ECC800 in UTC+8, PC in UTC+1, circa 2 minuti di
deriva). È un offset fisso, non un adattamento automatico al fuso orario,
all'ora legale o a una regolazione dell'orologio della centralina: va
ricontrollato dopo ogni cambio d'ora. Per
adattarlo alla propria installazione, imposta
`ECC_CLOCK_OFFSET_SECONDS` (secondi da sommare all'ora ECC800; `0` la lascia
invariata). La correzione è applicata alle date riconosciute nel formato
`AAAA-MM-GG hh:mm:ss`; gli altri testi rimangono invariati. Il valore
risultante viene registrato nel CSV e mostrato da Telegram; modificare
l'offset non cambia i CSV già registrati.

Gli allarmi attivi dell'ECC800 vengono rilevati con una scansione `GETNEXT`
della colonna `hwActiveAlarmText` della tabella dinamica, al primo campione e
poi al primo ciclo utile dopo almeno tre secondi dalla lettura precedente.
Per ciascun indice trovato vengono letti livello, ora e posizione. Le
transizioni di allarme (nuovo e rientrato) sono registrate
nel CSV, nel log `*.alarms.log` accanto al CSV e nel log principale. Un errore
temporaneo SNMP conserva l'ultimo conteggio noto e viene riportato nel log;
prima di una prima lettura riuscita i conteggi sono inizialmente zero.
I conteggi nel CSV comprendono Critical, Major e Minor, non Warning.
La lettura gestisce fino a 128 allarmi attivi: se il limite viene superato,
la scansione fallisce e rimane valido l'ultimo stato noto.
La tabella espone soltanto gli allarmi ancora attivi, anche se iniziati prima
dell'avvio: non è una tabella storica. Gli allarmi già rientrati prima
dell'avvio non possono essere recuperati con questi OID. Lo storico nel CSV
contiene solo le transizioni osservate durante quella raccolta, oltre agli
allarmi attivi rilevati inizialmente; ogni avvio crea un nuovo CSV.

Il ciclo ha cadenza nominale di un secondo per impostazione predefinita. Il
throughput usa il tempo monotono effettivamente trascorso.

La centralina è letta da un **thread separato** (`src/snmp_reader.c`), che
possiede la sessione SNMP e legge sensori a ogni intervallo e allarmi ogni
`ALARM_POLL_SECONDS`. Il ciclo principale non attende la rete: a ogni campione
usa l'ultima lettura pubblicata, quindi CPU e I/O locali restano regolari
anche se la centralina è lenta o non risponde. La prima lettura avviene prima
dell'avvio del thread, così il primo campione contiene già nomi e unità dei
sensori. Una lettura nuova viene contata una sola volta per l'avviso di
centralina non raggiungibile e per lo storico allarmi. All'arresto
(`Ctrl+C` o `SIGTERM`) il thread viene fermato e atteso prima di chiudere la
sessione SNMP.

Se l'ultima lettura è più vecchia di 5 secondi (o di due intervalli più il
timeout SNMP, se più lungo), i sensori del campione sono registrati come non
disponibili con errore `dati SNMP non aggiornati da N s`; lo stato CPU si
comporta quindi come con il sensore mancante. Nel file eventi, e quindi su
Telegram, compare una sola volta `DATI NON AGGIORNATI` e, al ritorno di letture
recenti, `DATI AGGIORNATI`.

I test del thread si possono eseguire anche con ThreadSanitizer; su kernel
recenti serve disattivare la randomizzazione degli indirizzi per il processo:

```bash
make build-tsan/test-fusionmodule BUILD_DIR=build-tsan HARDENING= \
     CFLAGS='-O1 -g -fsanitize=thread' LDFLAGS='-fsanitize=thread'
setarch "$(uname -m)" -R ./build-tsan/test-fusionmodule
```

Per il throughput, per evitare doppi conteggi sono esclusi partizioni, dispositivi
loop/RAM e dispositivi a blocchi con dispositivi sottostanti; restano possibili
limitazioni legate alla particolare topologia di storage. CPU e I/O sono del
computer che esegue il programma, non dell'intero datacenter.

I 50 sensori configurati (elencati in `include/fusion_sensors.h`) sono letti a
ogni ciclo con più richieste SNMP GET da 16 OID ciascuna:

| Metriche ECC800 | Indici | Unità |
| --- | --- | --- |
| Temperatura media aria di mandata, ritorno e corridoio freddo | 4121, 4122 per ciascuna | °C |
| Potenza in ingresso PSU | 4121, 4122 | W |
| Temperatura sensori ambientali | 4123, 4124 | °C |
| Umidità dei sensori ambientali e relativa soglia minima | 4123, 4124 per ciascuna | % |
| Potenza attiva in uscita UPS | 4118, 4119 | kW |
| Carico relativo UPS | 4118, 4119 | % |
| Potenza in uscita del modulo DC | 111 | raw/10 |
| Contatti di sicurezza (fumo, perdite d'acqua), uscita digitale e relè DO1/DO2 | 0 | state |
| Stato UPS: comunicazione, modo di alimentazione, avvio, parallelo | 4118, 4119 | state |
| Temperatura interna UPS | 4118, 4119 | °C |
| Tensione di ingresso, bypass e uscita UPS; frequenza di ingresso | 4118, 4119 | V, Hz |
| Stato, carica residua, tensione e corrente delle batterie UPS | 4118, 4119 | state, %, V, A |

I sensori con unità `state` sono enumerazioni del MIB: il CSV conserva il codice
numerico (per esempio 1 = open, 2 = closed) e la dashboard lo mostra con il
nome (per esempio `chiuso`, `rete` o `in scarica`); un codice sconosciuto è
indicato come `sconosciuto`. Se una richiesta GET fallisce, l'errore è
registrato per tutti i sensori e la raccolta delle metriche locali continua.

Gli indici sono quelli configurati nel progetto e potrebbero non corrispondere
a quelli di un'altra installazione. Vengono applicate le scale indicate nel MIB.
Per la potenza DC il MIB indica un fattore 10 ma non specifica l'unità:
il CSV la identifica come `raw/10`, senza assumere che sia W. Nessuna di
queste potenze rappresenta necessariamente il consumo totale del datacenter.
Se SNMP non risponde o un OID non è disponibile, il valore è vuoto e l'errore
è registrato nel CSV e nel log; la raccolta delle metriche locali continua.
Se la centralina non risponde per `SNMP_FAILURE_ALERT_SAMPLES` letture di
fila (5 per impostazione predefinita), il log scrive un avviso
`ALLARME: centralina non raggiungibile`, una sola volta. Quando risponde
di nuovo il log registra il rientro. Lo stesso avviso e il rientro vanno nel
file eventi `*.alarms.log`, e da lì la dashboard Telegram li invia come
`Centralina ECC800: NON RAGGIUNGIBILE` e `Centralina ECC800: RAGGIUNGIBILE`.
Un errore di configurazione iniziale, lettura locale o scrittura termina invece
il programma con errore.

## Dashboard Telegram

La dashboard e un programma C separato: legge il CSV mentre il daemon lo
scrive e aggiorna un unico messaggio Telegram con l'ultimo campione completo;
inoltre invia un messaggio Telegram per ogni nuova transizione nel log
`*.alarms.log` (sia apertura sia rientro) e per gli avvisi di centralina non
raggiungibile e di rientro.
Il daemon continua a funzionare e salvare i dati senza dipendere da Telegram.
La dashboard mostra CPU e I/O locali, temperature, alimentazione, sicurezza e
stato UPS, e i conteggi degli allarmi attivi; i valori
non disponibili sono indicati come tali. I numeri sono arrotondati a due
decimali; il CSV conserva la precisione originale.

I messaggi sono in testo normale, una riga per valore
(`etichetta: valore unità`), di circa 31 caratteri per restare su una riga
anche sul telefono. Le etichette sono abbreviate
(es. `Mandata 4121`, `UPS P.out 4118`, `Batt car. 4119`) e un valore assente è
indicato come `n.d.`.

Per compilare soltanto la dashboard e verificarne i test:

```bash
make telegram-dashboard
make test-telegram-dashboard
```

Occorrono un bot Telegram e una chat che abbia gia avviato una conversazione
con il bot. Impostare `TELEGRAM_BOT_TOKEN` con il token completo e
`TELEGRAM_BOT_ID` con il **chat ID numerico** del destinatario, non con
l'ID o il token del bot. Un chat ID di gruppo puo essere negativo. Non
inserire il token nel sorgente, negli argomenti o nei log. Se si usa systemd,
configurare le credenziali anche per il servizio e proteggerle adeguatamente.

Per avviare automaticamente la dashboard con il daemon, imposta le variabili
Telegram e usa:

```bash
./build/fusionmodule-daemon -t
```

Il daemon cerca `telegram-dashboard` nella stessa directory del proprio
eseguibile e, se necessario, nel `PATH`. La dashboard è un processo separato:
se il processo figlio non riesce a eseguirla, il daemon continua la raccolta;
se invece la creazione del processo figlio fallisce, l'avvio del daemon
termina con errore.

Con `-t`, `Ctrl+C` arresta la raccolta e chiude CSV, log eventi, sessione SNMP
e log principale. Il daemon comunica quindi l'esito alla dashboard, che tenta
di inviare in chat l'avviso di arresto volontario e termina. Il completamento
della durata, `SIGTERM` e gli errori hanno messaggi distinti. Il daemon attende
la dashboard fino a 30 secondi; se la notifica non può essere inviata o la
dashboard non termina, segnala il problema sul terminale. La dashboard
continua a rispettare l'eventuale `retry_after`: se il limite supera il tempo
disponibile, non invia la richiesta. L'invio non può essere garantito in caso
di problemi di rete, arresto improvviso o limiti Telegram.

In alternativa, avvia il daemon senza `-t`, quindi avvia la dashboard in un
secondo terminale, indicando il percorso mostrato dal daemon dopo `CSV:`:

```bash
./build/telegram-dashboard percorso/del/file.csv
```

Il corrispondente file `percorso/del/file.alarms.log` deve esistere: viene
creato dal daemon accanto al CSV. La dashboard legge il campione completo piu
recente anche se e stato scritto prima dell'avvio, poi controlla il CSV e il
log eventi circa ogni secondo. All'avvio la dashboard invia l'elenco dei comandi:

- `/temperatura`, `/alimentazione`, `/sicurezza`, `/sistema`: creano una vista
  della categoria richiesta (`/sicurezza` mostra contatti di sicurezza, relè e
  stato UPS), aggiornata con i nuovi campioni. Solo l'ultima vista
  richiesta continua ad aggiornarsi; il messaggio principale rimane attivo.
- `/dashboard`: invia un nuovo messaggio con il campione completo, che da quel
  momento viene aggiornato al posto del precedente messaggio principale (che
  resta in chat come fotografia). Come le altre viste, è sostituito dall'ultima
  vista richiesta; in quel caso riprende l'aggiornamento il messaggio principale.
- `/allarmi`: mostra gli ultimi dieci eventi del CSV, in ordine di registrazione.
- `/aiuto` o `/start`: mostra i comandi disponibili.

Le viste riportano l'ora del campione e non interrogano direttamente l'ECC800:
usano i dati raccolti dal daemon. La dashboard principale viene aggiornata al
massimo ogni cinque secondi, configurabili tramite la macro
`TELEGRAM_DASHBOARD_UPDATE_INTERVAL_SECONDS` in `src/telegram_dashboard.c`.
La vista di categoria viene aggiornata al massimo ogni due secondi.
Rete e limiti Telegram possono ritardare gli aggiornamenti; se il daemon si
arresta, l'ora del campione rimane invariata. I messaggi delle viste
precedenti rimangono in chat come fotografie non aggiornate.
Lo storico e le notifiche mostrano l'ora di inizio
ECC800 separatamente dall'ora di rilevamento del rientro. Per i CSV precedenti
che non contengono l'ora ECC800, lo storico la indica come non disponibile.
I messaggi usano indicatori colorati insieme alle etichette: rosso Critical,
arancione Major, giallo Minor, blu Warning, grigio livello non riconosciuto
e verde per un evento rientrato. Telegram non permette di impostare colori
liberi per il testo. Uno storico lungo viene suddiviso in più messaggi,
senza spezzare gli eventi; in caso di limite Telegram riprende dalla parte
non ancora inviata.
Per le notifiche presenti nei vecchi log, la dashboard cerca l'ora di inizio
nel CSV associato; se l'evento non è presente nel CSV, segnala un errore.
I comandi vengono accettati solo dal chat ID
configurato in `TELEGRAM_BOT_ID`. La dashboard interroga Telegram con
`getUpdates`: non usare contemporaneamente un webhook o un'altra istanza che
consuma gli aggiornamenti dello stesso bot.

Il primo campione
crea un messaggio; i successivi modificano lo stesso messaggio. Un nuovo
avvio della dashboard crea un nuovo messaggio. Se il messaggio viene eliminato
e Telegram lo segnala come non trovato, la dashboard ne crea un altro.

La dashboard invia in chat e scrive sul terminale un avviso quando la
connessione viene confermata e quando termina, con il motivo dell'arresto.
In caso di errore di comunicazione, segnala subito il motivo sul terminale
e lo invia in chat dopo il ripristino. Gli errori HTTP, come il limite 429,
non indicano necessariamente una perdita di rete. Se avviata separatamente,
la dashboard tenta l'avviso di arresto una sola volta; con `-t` può riprovare
dopo un limite Telegram, entro il tempo disponibile. Gli avvisi di interruzione
in attesa sono conservati solo finché la dashboard rimane attiva.

Un invio puo essere ritardato da rete o limiti Telegram: in caso di errore
la dashboard riprova e usa il campione piu recente, rispettando l'eventuale
`retry_after` ricevuto. Durante un limite HTTP 429 sospende tutte le richieste
del bot fino alla scadenza indicata, inclusi aggiornamenti e comandi.
Le richieste Telegram hanno un timeout di connessione di 5 secondi e un timeout
complessivo di 10 secondi, configurabili tramite le macro in
`src/telegram_dashboard.c`; richieste lente possono ritardare gli aggiornamenti.
Gli errori sono riportati sul terminale della
dashboard. Se una risposta di creazione viene persa dopo che Telegram ha
accettato il messaggio, un tentativo successivo puo creare un duplicato.
La dashboard non rileva automaticamente la fine del daemon: l'ora mostrata
nel messaggio permette di riconoscere dati non piu aggiornati. Se avviata
separatamente, terminare anche la dashboard con `Ctrl+C` o `SIGTERM`; se il
daemon crea un nuovo CSV, riavviarla indicando il nuovo percorso.

L'uso della dashboard invia le metriche, i timestamp e i testi degli allarmi
ai server Telegram. Verificare che cio sia consentito per i dati monitorati.
Non implementa allerte a soglia sulle metriche, controllo cgroups v2 o
power-capping basato sugli allarmi.
In `include/fusion_thresholds.h` sono definite quattro fasce per una futura
limitazione CPU dei processi non critici, basate sulla temperatura
`hwTempHumTempSensor.4123`:

| Fascia | Ingresso in salita | Rientro in discesa |
| --- | --- | --- |
| Normale | Prima lettura valida sotto 37,9 °C | — |
| Leggera | ≥ 37,9 °C | ≤ 37,0 °C |
| Media | ≥ 38,9 °C | ≤ 38,0 °C |
| Alta | ≥ 39,9 °C | ≤ 39,0 °C |

Il daemon calcola la fascia in memoria; prima della prima lettura valida lo
stato è sconosciuto. Se il sensore non è disponibile, conserva lo stato
precedente e registra l'errore. Se resta non disponibile per
`SENSOR_MISSING_LIMIT_SAMPLES` campioni consecutivi (30 per impostazione
predefinita, circa 30 secondi con cadenza di un secondo), lo stato viene
portato almeno a **medio**; una fascia già alta non viene abbassata. Quando il
sensore torna disponibile il contatore si azzera e riprende la logica normale.
Il log principale riporta lo stato iniziale, le successive variazioni e il
motivo della forzatura, con il timestamp del campione. Gli allarmi non
influiscono ancora sulla fascia e non viene applicata alcuna limitazione CPU.

## Test del carico

Per provare la CPU o l'I/O, installa `stress-ng`:

```bash
sudo apt install stress-ng
```

Poi esegui uno dei comandi seguenti in un secondo terminale:

```bash
stress-ng --cpu 0 --timeout 45s --metrics-brief
stress-ng --hdd 1 --hdd-bytes 512M --temp-path /var/tmp --timeout 45s --metrics-brief
stress-ng --cpu 2 --hdd 2 --hdd-opts direct,sync --temp-path /var/tmp --timeout 60s
stress-ng --cpu 0 --hdd 4 --hdd-opts direct,sync --temp-path /var/tmp --timeout 60s
```

I primi due comandi provano separatamente CPU e I/O; gli ultimi due generano
un carico combinato moderato e massimo. Il test I/O usa file temporanei fino a
512 MB. In WSL, esegui il test su una directory del filesystem Linux, non su
un percorso `/mnt/c`, per misurare meglio il traffico del disco visto dal
programma.

## Pulizia

Per eliminare l'eseguibile generato:

```bash
make clean
```
