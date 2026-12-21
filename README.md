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

Su Ubuntu o Ubuntu in WSL 2 installa gli strumenti e le librerie per il
daemon e per la dashboard Telegram:

```bash
sudo apt update
sudo apt install build-essential pkg-config libsnmp-dev python3 python3-requests
```

## Compilazione

Dalla cartella del progetto compila il monitor (la dashboard Telegram è in
Python e non va compilata):

```bash
make
```

Per eseguire i test:

```bash
make check          # tutti i test
make test           # solo il daemon
make test-python    # solo la dashboard
```

`make check` esegue entrambe le suite; `make test` verifica il daemon e
`make test-python` la dashboard. I test non interrogano la centralina reale: il timeout SNMP viene
verificato con un socket UDP locale. Per il daemon e i test SNMP serve il MIB
Huawei in `$HOME/MIB`; per il daemon si può scegliere un'altra directory con
`-M`, mentre per i test si usa `ECC_MIB_DIR`. I test della dashboard usano un
server HTTP locale e non contattano Telegram.

Il Makefile crea `build/fusionmoduled`. La dashboard si trova già pronta in
`python/telegram-dashboard` e richiede solo Python 3; non esiste una build
separata.

Ogni sorgente viene compilato in un file oggetto in `build/obj/`. Le
dipendenze dagli header sono generate in automatico (`-MMD -MP`), quindi dopo
una modifica vengono ricompilati solo i file interessati. Le librerie esterne
(Net-SNMP) sono trovate con `pkg-config`, che deve essere installato.

Le opzioni di compilazione del daemon sono:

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
| `packaging/telemetry/` | modelli di `whitelist.conf` e `env`, copiati da `make install` in `/etc/telemetria` |
| `python/` | dashboard Telegram: script `telegram-dashboard`, pacchetto `telemetry_dashboard` e test |
| `src/old/` | vecchio programma C della dashboard, ritirato e non più compilato |

### Struttura dei sorgenti

Il daemon è diviso in moduli per argomento; ogni file `src/<modulo>.c` ha il
proprio header `include/<modulo>.h`.

| File | Contenuto |
|---|---|
| `fusionmoduled.c` | `main`: sequenza di avvio, campionamento e arresto |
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
| `process_scan.c` | whitelist, classificazione dei processi e spostamento dei protetti trovati in `user.slice` |
| `cgroup_limit.c` | limite CPU su `user.slice/cpu.max`, slice protetta, controlli di avvio |
| `daemon_log.c` | log del daemon |
| `cli.c` | conversione dei valori numerici delle opzioni |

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
# riguardano lo storage Dorado e non sono lette da fusionmoduled.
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

./build/fusionmoduled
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
fusionmoduled [opzioni] [agente]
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
| `--process-limit`          | limita la CPU di `user.slice` in base allo stato CPU (richiede root; esclusiva con la precedente) | - |
| `--cpu-sensor oid`         | sensore usato per lo stato CPU e la limitazione (predefinito `HUAWEI-ECC-MIB::hwTempHumTempSensor.4123`) | - |
| `--cgroup-root dir`        | radice dei cgroup v2 (predefinita `/sys/fs/cgroup`) | - |
| `-V`, `--version`          | mostra la versione ed esce | - |
| `-h`, `--help`             | mostra l'aiuto | - |

Le password passate con `-A` e `-X` restano visibili in `ps` e nella
cronologia della shell: per l'uso normale preferisci le variabili d'ambiente.

`--check` controlla opzioni e protocolli, apre la sessione SNMP, legge una
volta i sensori e stampa quanti sono stati letti e quali hanno dato errore.
Non crea CSV, log, file eventi né dashboard Telegram. Esce con 0 se tutti i
sensori sono stati letti, con 1 altrimenti:

```bash
./build/fusionmoduled --check
```

Ad esempio, per raccogliere per un minuto con un campione ogni cinque secondi:

```bash
./build/fusionmoduled -i 5 -d 60
```

La durata decorre dalla lettura iniziale dei contatori locali. Un campione
previsto esattamente alla scadenza può essere eseguito, a meno che un ciclo
precedente non abbia già raggiunto la fine della raccolta. Una richiesta SNMP
già avviata può far terminare il programma dopo la durata indicata. Se la
durata è inferiore all'intervallo, non viene registrato alcun campione.

## Installazione come servizio

Il daemon gira come root nella slice `telemetria-protected.slice`, che non
viene mai limitata; `telegram-dashboard` è un suo figlio e ci resta. Questa
guida porta da zero a un servizio attivo e verificato: i passi vanno fatti
in ordine, sulla macchina dove il monitor deve girare (Ubuntu o Ubuntu in
WSL 2).

Serve anche materiale che il repository non contiene:

- le **credenziali SNMPv3** della centralina ECC800: indirizzo, utente,
  livello di sicurezza e password, esattamente come configurati sulla
  centralina;
- un **bot Telegram** e il **chat ID numerico** del destinatario, con una
  conversazione già avviata tra i due (vedi la sezione "Dashboard
  Telegram");
- i **file MIB Huawei** della centralina (`HUAWEI-ECC-MIB` e i moduli che
  importa): Huawei li fornisce con la documentazione del FusionModule800 e
  non sono inclusi nel repository.

### Passo 1 — Pacchetti e codice

```bash
sudo apt update
sudo apt install build-essential pkg-config libsnmp-dev git python3 python3-requests
git clone https://github.com/ruggi-dev/telemetria-integrata.git
cd telemetria-integrata
```

Se il progetto è già sulla macchina, salta il `git clone` ed entra nella
sua cartella.

### Passo 2 — File MIB in $HOME/MIB

```bash
mkdir -p "$HOME/MIB"
# copia qui i file MIB della centralina, poi controlla:
ls "$HOME/MIB"
```

Nell'elenco deve comparire almeno `HUAWEI-ECC-MIB` (con i moduli che
importa); i file in genere hanno estensione `.mib` o `.txt`. Servono al
daemon per tradurre i nomi simbolici dei 50 OID dei sensori: senza di essi
le letture SNMP falliscono.

### Passo 3 — Compilazione

```bash
make
./build/fusionmoduled --version
```

Il secondo comando deve stampare la versione (`fusionmoduled 1.0.0`): se
compare, il daemon è compilato correttamente.

### Passo 4 — Test (consigliato)

```bash
make check
```

Alla fine devono comparire `Tutti i test fusionmodule sono stati superati.`
per il daemon e `OK` per la dashboard. I test usano una `/proc` finta e un
server HTTP locale: non toccano la centralina, non contattano Telegram e
non richiedono root.

### Passo 5 — Installazione

```bash
sudo make install MIB_SRC=$HOME/MIB
```

Cosa finisce al posto giusto:

| Percorso | Contenuto |
|---|---|
| `/usr/local/bin/fusionmoduled` | il daemon |
| `/usr/local/bin/telegram-dashboard` | lo script della dashboard |
| `/usr/local/lib/telemetry-dashboard/` | il pacchetto Python della dashboard |
| `/etc/systemd/system/` | le unit `fusionmoduled.service` e `telemetria-protected.slice` |
| `/usr/local/share/telemetria/mib/` | i MIB copiati da `MIB_SRC` |
| `/etc/telemetria/whitelist.conf` e `env` | creati **solo se non esistono già**: le modifiche successive non vengono mai sovrascritte |

`MIB_SRC` va passato esplicitamente perché con `sudo` `$HOME` diventa
`/root`: senza di esso i MIB non verrebbero copiati.

### Passo 6 — Credenziali in /etc/telemetria/env

Apri il file che l'installazione ha già creato:

```bash
sudo nano /etc/telemetria/env
```

e sostituisci i valori di esempio con quelli veri (il file è già `0600`
proprietario root, solo root può leggerlo):

| Variabile | Significato |
|---|---|
| `ECC_HOST` | indirizzo della centralina |
| `SNMP_USER` | utente SNMPv3 configurato sulla centralina |
| `SNMP_SEC_LEVEL` | `noAuthNoPriv`, `authNoPriv` o `authPriv` |
| `SNMP_AUTH_PROTO` | `MD5`, `SHA`, `SHA-1`, `SHA-224`, `SHA-256`, `SHA-384`, `SHA-512` |
| `ECC800_SNMP_AUTH_PASS` | password di autenticazione |
| `SNMP_PRIV_PROTO` | `DES`, `AES`, `AES-128`, `AES-192`, `AES-256` |
| `ECC800_SNMP_PRIV_PASS` | password di cifratura |
| `TELEGRAM_BOT_TOKEN` | token completo del bot (da @BotFather) |
| `TELEGRAM_BOT_ID` | chat ID **numerico del destinatario**, non del bot; negativo se è un gruppo |

Con `authPriv` servono tutte e quattro le voci di autenticazione e
cifratura; con livelli inferiori le corrispondenti si possono omettere.
Facoltativa: `ECC_CLOCK_OFFSET_SECONDS`, la correzione dell'ora della
centralina. Le password vanno solo in questo file: mai nel repository,
negli argomenti del comando o nei log.

Il file viene letto all'avvio del servizio: dopo ogni modifica serve
riavviare con `sudo systemctl restart fusionmoduled`.

### Passo 7 — Avvio del servizio

```bash
sudo systemctl daemon-reload
sudo systemctl enable --now fusionmoduled
systemctl status fusionmoduled
```

Lo stato deve essere `active (running)`. Se invece compare `failed`, lo
stesso `status` mostra in fondo le ultime righe di errore del journal,
utili per la tabella del Passo 9.

### Passo 8 — Verifica

```bash
journalctl -u fusionmoduled.service -b
systemd-cgls -u telemetria-protected.slice
ls -lt /var/lib/telemetria/output/ | head
```

Nel journal, in quest'ordine, devono comparire:

- `Avvio; host SNMP: ...; CSV: ...`, seguita dalle righe `Eventi allarmi:`,
  `CSV:` e `Log:` con i percorsi reali dei tre file: sono la verità su dove
  il daemon sta scrivendo;
- una riga sulla limitazione CPU, attiva o disattivata;
- `Monitor Telegram avviato (PID: ...)`;
- `Dashboard Telegram creata.` e `Connessione Telegram riuscita.`

`systemd-cgls` deve mostrare **due** processi nella slice: il daemon e
`telegram-dashboard`. In `/var/lib/telemetria/output/` compaiono i file di
questo avvio, con data e ora nel nome; il CSV cresce di righe ogni 10
secondi. In chat arrivano il messaggio di connessione e il messaggio
della dashboard, aggiornato al massimo ogni 60 secondi.

### Passo 9 — Se qualcosa va storto

| Sintomo nel journal | Causa probabile | Rimedio |
|---|---|---|
| `Imposta l'host come argomento, con -H o con ECC_HOST.` (o la riga analoga per le altre variabili) | `env` vuoto, o una variabile con il nome scritto male | ricontrolla i nomi esatti della tabella del Passo 6 |
| `ERRORE: inizializzazione SNMP fallita (vedi stderr)` | centralina irraggiungibile o credenziali errate | prova l'indirizzo con `ping` e le credenziali con `scripts/ecc-check` |
| `ERRORE: protocollo SNMP v3 non valido` | protocollo fuori dagli elenchi del Passo 6 | usa uno dei valori indicati |
| `Imposta TELEGRAM_BOT_TOKEN e TELEGRAM_BOT_ID` | variabili Telegram mancanti in `env` | aggiungile, poi `sudo systemctl restart fusionmoduled` |
| manca `Connessione Telegram riuscita.` | la chat non ha mai scritto al bot, oppure il chat ID è sbagliato | vedi la sezione "Dashboard Telegram" |
| `Limitazione CPU disattivata: ...` | cgroup v1, o WSL senza cgroup v2 | previsto in quel caso: la raccolta continua senza limiti |

### Aggiornare un'installazione esistente

Dopo ogni modifica al codice:

```bash
make
sudo make install MIB_SRC=$HOME/MIB
sudo systemctl restart fusionmoduled
```

Il riavvio crea nuovi CSV, log ed eventi con il nuovo timestamp: i file
degli avvii precedenti restano in `/var/lib/telemetria/output/`.

### Disinstallazione

```bash
sudo systemctl disable --now fusionmoduled
sudo make uninstall
```

Rimuove binari e unit; non tocca `/etc/telemetria/` (credenziali,
whitelist) né i dati in `/var/lib/telemetria/`.

## Limitazione CPU dei processi utente

Quando la temperatura del sensore `hwTempHumTempSensor.4123` sale, il daemon
riduce la CPU che possono usare **i processi degli utenti** (sessioni ssh,
xrdp, desktop, comandi lanciati a mano). I servizi di sistema, il daemon stesso
e i processi in whitelist non vengono mai limitati. Il sensore si può cambiare
con `--cpu-sensor oid` (predefinito `HUAWEI-ECC-MIB::hwTempHumTempSensor.4123`);
deve essere uno dei 50 sensori configurati. La dashboard avviata con `-t` riceve
lo stesso sensore per il comando `/limitazione`.

La funzione si attiva con `--process-limit` (già presente nel servizio
installato da `make install`). Senza l'opzione il daemon non tocca i cgroup.

### Modello: cosa viene limitato

Su Linux con cgroup v2 systemd organizza tutti i processi in un albero sotto
`/sys/fs/cgroup`. Il daemon usa questo albero così com'è e scrive in **un solo
file**: `user.slice/cpu.max`.

```text
/sys/fs/cgroup
├── init.scope                   PID 1: mai toccato
├── system.slice                 servizi (sshd, journald, cron, ...): mai limitata
├── telemetria.slice             contiene solo la slice protetta
│   └── telemetria-protected.slice   mai limitata; al suo interno due cgroup:
│       ├── fusionmoduled.service    il daemon e telegram-dashboard
│       └── protected-processes      i processi in whitelist spostati dal daemon
└── user.slice                   tutte le sessioni degli utenti: LIMITATA
    └── user-1000.slice
        ├── session-3.scope      login ssh / xrdp / tty e i comandi lanciati
        └── user@1000.service    applicazioni del desktop
```

systemd colloca ogni slice dentro la slice del prefisso del nome, quindi
`telemetria-protected.slice` sta in
`/sys/fs/cgroup/telemetria.slice/telemetria-protected.slice/` e non alla radice
dell'albero.

I processi non possono stare direttamente nel cgroup di una slice: se systemd
tiene attivi dei controller per i suoi figli (`memory`, `pids`), il kernel li
rifiuta. Il daemon sposta quindi i processi protetti in `protected-processes`,
un cgroup foglia dentro la slice protetta, e lo crea al bisogno.

Non è il daemon a scegliere i singoli processi da limitare: li sceglie systemd
quando li avvia. Un processo che nasce in una sessione utente finisce in
`user.slice` ed è limitato **dal primo istante**, senza attendere scansioni.
Un servizio avviato da systemd finisce in `system.slice` e resta libero.

| Dove sta il processo | Chi ce lo mette | Limitato? |
| --- | --- | --- |
| `system.slice` | systemd all'avvio del servizio | no |
| `telemetria-protected.slice` | unit del daemon, oppure il daemon stesso | no |
| `user.slice` | systemd-logind al login dell'utente | sì |
| `init.scope`, thread del kernel | kernel / systemd | no, mai toccati |

Per far girare un programma senza limiti va avviato come servizio, non dalla
sessione: ad esempio `sudo systemd-run --unit=mio-job /percorso/programma`,
oppure con un file `.service`. In alternativa va aggiunto alla whitelist (vedi
sotto).

L'albero reale si vede con `systemd-cgls`; il cgroup di un processo con
`cat /proc/<pid>/cgroup`, con `self` al posto di `<pid>`ci si riferisce al processo stesso che lancia il comando .

### Quote per stato

Lo stato CPU è calcolato a ogni campione da `src/cpu_throttle.c` (soglie con
isteresi descritte più avanti, override degli allarmi di temperatura e
politica del sensore assente). Ogni stato corrisponde a una percentuale della
capacità **totale** della macchina:

| Stato CPU | Percentuale | `cpu.max` con 4 CPU |
| --- | --- | --- |
| sconosciuto / normale | 100% | `max 100000` (nessun limite) |
| limitazione leggera | 95% | `380000 100000` |
| limitazione media | 90% | `360000 100000` |
| limitazione alta | 85% | `340000 100000` |

Le percentuali sono le costanti `CGROUP_LIMIT_PCT_*` in
`include/cgroup_limit.h`.

Come si legge `cpu.max`: `<quota> <periodo>` in microsecondi. In ogni periodo
di 100 ms tutti i processi di `user.slice` insieme possono usare al massimo
`quota` µs di CPU, sommando tutti i core. La quota vale
`periodo / 100 × percentuale × numero di CPU` (`sysconf(_SC_NPROCESSORS_ONLN)`).
Esempio: con 4 CPU e limitazione alta le sessioni utente possono usare al
massimo 3,4 core equivalenti; il resto resta ai servizi.

Il limite è un **tetto**, non una riserva: finché gli utenti usano meno della
quota non cambia nulla. Quando la superano, il kernel sospende i loro processi
fino al periodo successivo (throttling), quindi rallentano ma non vengono
terminati.

### Whitelist: sicurezza contro la limitazione

La whitelist non decide chi viene limitato (lo decidono le slice), ma
garantisce che i processi elencati **non restino mai limitati**.

A ogni scansione il daemon cerca i processi protetti (che corrispondono a una
regola) il cui cgroup inizia con `/user.slice/`. Con `--process-limit` li
sposta nel cgroup `protected-processes`, dentro `telemetria-protected.slice`,
scrivendo il loro PID in
`/sys/fs/cgroup/telemetria.slice/telemetria-protected.slice/protected-processes/cgroup.procs`,
lo scrive nel log e lo segnala su Telegram. Esempio tipico:
`telegram-dashboard` o uno strumento di diagnostica lanciati a mano da una shell.

Regole della sicurezza:

- vengono spostati **solo** i processi protetti che si trovano in `user.slice`;
  quelli in `system.slice` sono già al sicuro e non vengono toccati, così non
  si interferisce con la gestione dei servizi di systemd;
- i processi limitabili e quelli esclusi (PID 1, thread del kernel) non vengono
  mai spostati;
- lo spostamento è definitivo: un processo spostato resta nella slice protetta
  fino alla sua fine, anche quando lo stato torna normale;
- i figli creati **dopo** lo spostamento nascono nella slice protetta; quelli
  già esistenti vengono spostati alla scansione successiva solo se
  corrispondono anche loro a una regola;
- un processo nato in `user.slice` resta limitato fino alla scansione
  successiva (al massimo `PROCESS_SCAN_EVERY_SAMPLES` campioni, cioè 10);
- se il processo termina durante lo spostamento (`ESRCH`) non è un errore.

#### Formato del file

Una regola per riga; `#` inizia un commento:

```text
unit dbus.service                       # unit systemd (dal cgroup del processo)
exe  /usr/local/bin/telegram-dashboard  # percorso assoluto dell'eseguibile reale
unit xrdp-sesman.service inherit no     # protegge il servizio ma non i figli
```

- `unit` confronta la unit systemd ricavata da `/proc/<pid>/cgroup`
  (ultimo componente `.service`, altrimenti `.scope`). Vale solo fuori da
  `user.slice`: lì il nome appartiene a una sessione o a un'unit del gestore
  utente, che può avere lo stesso nome di un servizio di sistema (per esempio
  il `dbus.service` della sessione desktop).
- `exe` confronta il percorso reale in `/proc/<pid>/exe`.
- `inherit no`: un figlio con la stessa unit o lo stesso eseguibile del padre
  resta limitabile. Serve per `xrdp-sesman`: il servizio è protetto, le
  sessioni desktop che apre no.
- Il nome del processo non viene mai usato, perché qualsiasi utente può
  cambiarlo.
- Una riga non valida viene ignorata e segnalata nel log con il suo numero.

La whitelist di esempio è [packaging/telemetria/whitelist.conf](packaging/telemetria/whitelist.conf);
`make install` la copia in `/etc/telemetria/whitelist.conf` solo se non esiste.
Il file deve appartenere a root e non essere scrivibile da altri:

```bash
sudo chown root:root /etc/telemetria/whitelist.conf
sudo chmod 644 /etc/telemetria/whitelist.conf
```

Se la whitelist manca o non è leggibile, **la limitazione non viene attivata**:
senza l'elenco dei processi da proteggere non si limita nulla.

### Il daemon non viene mai limitato

- Installato come servizio, il daemon parte con
  `Slice=telemetria-protected.slice` e non passa mai da `user.slice`.
- Avviato a mano da una shell (`sudo ./build/fusionmoduled
  --process-limit`), il daemon nasce nella sessione dell'utente, quindi in
  `user.slice`. All'avvio legge `/proc/self/cgroup` e si sposta da solo nella
  slice protetta.
- Lo spostamento avviene **prima** di avviare `telegram-dashboard`: il figlio
  nasce già nella slice protetta.
- Se lo spostamento fallisce, la limitazione non viene attivata.
- La whitelist contiene comunque `unit fusionmoduled.service`,
  `exe /usr/local/bin/fusionmoduled` ed
  `exe /usr/local/bin/telegram-dashboard` come ulteriore controllo.

### Avvio

Con `--process-limit` il daemon esegue questi controlli, in quest'ordine:

1. **root**: se `geteuid() != 0` stampa un errore ed esce subito;
2. **opzioni**: `--process-limit` e `--process-limit-dry-run` insieme sono un
   errore;
3. **whitelist**: deve essere caricata;
4. **cgroup v2**: `user.slice/cpu.max` deve essere scrivibile e il cgroup
   `protected-processes` deve poter essere creato dentro
   `telemetria.slice/telemetria-protected.slice`;
5. **auto-protezione** del daemon, come sopra;
6. **ripristino iniziale**: scrive `max 100000` in `user.slice/cpu.max`, così
   un limite rimasto da un arresto anomalo precedente viene cancellato;
7. solo ora avvia `telegram-dashboard` e il ciclo di campionamento.

Se un controllo dal 3 al 6 fallisce il daemon **non si ferma**: scrive il
motivo nel log (`Limitazione CPU disattivata: ...`) e continua a monitorare
senza applicare limiti. Con tutti i controlli superati il log contiene
`Limitazione CPU attiva su /sys/fs/cgroup/user.slice.`

### Durante il funzionamento

A ogni campione:

1. `update_cpu_state()` calcola lo stato CPU dalla temperatura;
2. il daemon converte lo stato in percentuale;
3. se la percentuale è diversa dall'ultima scritta con successo, scrive il
   nuovo valore in `user.slice/cpu.max`, lo annota nel log e lo segnala su
   Telegram;
4. se la scrittura fallisce, il valore precedente resta valido e il daemon
   riprova al campione successivo, senza fermarsi.

A ogni scansione dei processi (primo campione, ogni 10 campioni e a ogni cambio
di stato):

1. il daemon rilegge `user.slice/cpu.max`; se il valore è stato cambiato
   dall'esterno (ad esempio un `systemctl daemon-reload` può riportarlo a
   `max`), lo riscrive e lo annota nel log;
2. classifica i processi e sposta i protetti trovati in `user.slice`.

### Arresto

- Con `Ctrl+C`, `SIGTERM` o `systemctl stop` il daemon, alla fine del ciclo,
  riscrive `max 100000`: nessun limite sopravvive al daemon.
- Dopo un arresto anomalo (crash, `SIGKILL`) il limite resta in vigore finché
  il daemon non riparte: il servizio ha `Restart=on-failure` e al riavvio il
  ripristino iniziale lo cancella.
- Per rimuovere il limite a mano:

  ```bash
  echo 'max 100000' | sudo tee /sys/fs/cgroup/user.slice/cpu.max
  ```

### Modalità di prova

`--process-limit-dry-run` carica la whitelist, scansiona `/proc` e scrive nel
log cosa farebbe, ma **non scrive nei cgroup**: nessun limite e nessuno
spostamento. Serve per controllare la whitelist prima di attivare la
limitazione. Non richiede root, ma senza root l'eseguibile dei processi di
altri utenti non è leggibile (`exe=?`) e per loro valgono solo le regole `unit`.

```bash
./build/fusionmoduled --process-limit-dry-run -d 30
grep -E 'Whitelist|Processo|Scansione processi' <log del daemon>
```

Ogni processo è classificato come:

| Classe | Processi |
| --- | --- |
| escluso | PID 1 e thread del kernel, mai toccati |
| protetto | corrisponde a una regola della whitelist |
| limitabile | tutti gli altri |

Al primo campione e ai cambi di stato il log contiene una riga per processo,
altrimenti solo il riepilogo. Un processo protetto in `user.slice` è indicato
con `(in user.slice)`.

### Messaggi

| Nel log | Su Telegram | Quando |
| --- | --- | --- |
| `Limitazione CPU attiva su ...` | - | avvio riuscito |
| `Limitazione CPU disattivata: ...` | - | un controllo di avvio fallito |
| `Limite CPU user.slice: 90% (cpu.max = ...)` | - | cambio di percentuale |
| `Stato CPU aggiornato: ...` | `STATO CPU: <nuovo stato>` | cambio di stato CPU |
| `Processo N spostato in telemetria-protected.slice.` | `PROCESSI PROTETTI SPOSTATI` | protetto trovato in `user.slice` |
| `cpu.max di user.slice modificato dall'esterno: limite riscritto.` | - | valore cambiato da altri |
| `Scansione processi: ...` | - | riepilogo della prima scansione, ai cambi di stato CPU e quando vengono spostati processi |

I messaggi Telegram passano dal file eventi `*.alarms.log`, come quelli della
centralina.

Il messaggio `STATO CPU` arriva a ogni cambio di stato, anche con la
limitazione disattivata, e riporta il limite applicato a `user.slice` (`prima`
indica quello precedente). All'avvio in stato normale non viene inviato.

### Requisiti e limiti

- **root** e **cgroup v2** (`stat -fc %T /sys/fs/cgroup` deve dire
  `cgroup2fs`). Su cgroup v1 e su WSL senza cgroup v2 `cpu.max` non esiste e
  la limitazione resta disattivata.
- Il controller `cpu` deve essere attivo: `cat /sys/fs/cgroup/cgroup.subtree_control`
  deve contenere `cpu`. systemd lo attiva perché `telemetria-protected.slice`
  usa `CPUWeight`.
- La slice protetta deve essere installata (`make install`,
  `systemctl daemon-reload`).
- Il limite vale per tutta `user.slice`: tutti gli utenti insieme condividono
  la quota, non c'è una quota per utente.
- Con l'isteresi lo stato scende solo quando la temperatura passa sotto la
  soglia di rientro: durante una prova il limite può restare attivo a lungo.

### Verifica sul sistema reale

```bash
# 1. daemon e dashboard nella slice protetta
systemd-cgls -u telemetria-protected.slice
# 2. limite corrente
cat /sys/fs/cgroup/user.slice/cpu.max
# 3. carico da utente normale (con soglie abbassate per la prova)
stress-ng --cpu 0 -t 120 &
top          # l'uso CPU dei processi utente si ferma alla quota
# 4. messaggi
grep -E 'Limit|spostato|Scansione processi' <log del daemon>
# 5. arresto: deve tornare 'max 100000'
sudo systemctl stop fusionmoduled
cat /sys/fs/cgroup/user.slice/cpu.max
```

I test (`make test`) usano una `/proc` finta e un albero cgroup finto in
`/tmp` e non richiedono root.

## Metriche, allarmi e file prodotti

Il programma crea `output/` nella directory corrente se necessario e scrive un
log chiamato `fusionmoduled_DD_MM_YYYY_HH_MM_SS.log`; il CSV predefinito usa lo
stesso nome con estensione `.csv`. Il log non viene sovrascritto: se esiste già
un log con lo stesso timestamp al secondo, l'avvio fallisce. Ogni ciclo ha le
colonne `timestamp`, `origine`,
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

All'avvio il daemon stampa i percorsi assoluti di questi tre file, nelle righe
`Eventi allarmi:`, `CSV:` e `Log:`; avviato come servizio, le stesse righe si
leggono con `journalctl -u fusionmoduled`.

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

La dashboard è scritta in Python e non va compilata. Per eseguire i suoi test:

```bash
make test-python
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
./build/fusionmoduled -t
```

Il daemon cerca `telegram-dashboard` nella stessa directory del proprio
eseguibile e, se necessario, nel `PATH`. Da sorgenti la dashboard non è in
`build/`: occorre installarla con `make install` oppure assicurarsi che
`python/telegram-dashboard` sia raggiungibile dal `PATH`. La dashboard è un processo separato:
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
python/telegram-dashboard percorso/del/file.csv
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
- `/limitazione`: mostra il livello di limitazione applicato ai processi
  utente, letto da `user.slice/cpu.max`, quante volte sono stati rallentati e
  la temperatura del sensore che determina lo stato.
- `/aiuto` o `/start`: mostra i comandi disponibili.

Le viste riportano l'ora del campione e non interrogano direttamente l'ECC800:
usano i dati raccolti dal daemon. La dashboard principale viene aggiornata al
massimo ogni sessanta secondi, configurabili tramite
`DASHBOARD_UPDATE_INTERVAL_SECONDS` in `python/telemetry_dashboard/config.py`.
La vista di categoria viene aggiornata al massimo ogni sessanta secondi
(`LIVE_VIEW_UPDATE_INTERVAL_SECONDS` nello stesso file).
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
complessivo di 10 secondi, configurabili in
`python/telemetry_dashboard/config.py` (`CONNECT_TIMEOUT_SECONDS` e
`REQUEST_TIMEOUT_SECONDS`); richieste lente possono ritardare gli aggiornamenti.
Gli errori sono riportati sul terminale della
dashboard. Se una risposta di creazione viene persa dopo che Telegram ha
accettato il messaggio, un tentativo successivo puo creare un duplicato.
La dashboard non rileva automaticamente la fine del daemon: l'ora mostrata
nel messaggio permette di riconoscere dati non piu aggiornati. Se avviata
separatamente, terminare anche la dashboard con `Ctrl+C` o `SIGTERM`; se il
daemon crea un nuovo CSV, riavviarla indicando il nuovo percorso.

L'uso della dashboard invia le metriche, i timestamp e i testi degli allarmi
ai server Telegram. Verificare che cio sia consentito per i dati monitorati.
Non implementa allerte a soglia sulle metriche o power-capping basato sugli
allarmi. La limitazione CPU dei processi utente è descritta in
"Limitazione CPU dei processi utente".
In `include/fusion_thresholds.h` sono definite quattro fasce (stati CPU) usate
per la limitazione CPU dei processi utente, basate sulla temperatura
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
motivo della forzatura, con il timestamp del campione. Un allarme di
temperatura attivo porta la fascia almeno a **media** (resta alta se lo era).
Con `--process-limit` ogni fascia corrisponde a una quota di `user.slice`
(vedi "Limitazione CPU dei processi utente"); senza l'opzione la fascia
viene solo registrata nel log.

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

## English summary

The complete documentation is in Italian; this section is an overview.

Telemetria integrata is a monitoring daemon for Linux that samples
local CPU and I/O usage and reads, via SNMPv3, the sensors of a Huawei
FusionModule800 ECC800 controller: temperatures, humidity, PSU input power,
UPS and battery states, physical-security contacts and active alarms. Samples
and alarm transitions are recorded in CSV and log files; an optional Telegram
dashboard shows the latest sample, per-category views, the alarm history and
open/close notifications in a private Telegram chat. When the reference temperature
rises, the daemon can throttle the CPU available to user processes.

Components:

- `fusionmoduled` (C): samples on a configurable interval (`-i`, default 1
  second; the installed service uses 10), writes CSV, log and alarm-event
  files, manages CPU throttling on cgroup v2 and, with `-t`, starts the
  Telegram dashboard as a child process.
- `telegram-dashboard` (Python 3): the Telegram bot. It keeps one main message
  up to date, answers `/temperatura`, `/alimentazione`, `/sicurezza`,
  `/sistema`, `/dashboard`, `/allarmi`, `/limitazione` and `/aiuto`, and
  delivers alarm transitions and CPU-state changes as soon as they happen,
  independently of the periodic refresh.

Quick start:

```bash
sudo apt update
sudo apt install build-essential pkg-config libsnmp-dev python3 python3-requests
make
sudo make install MIB_SRC=$HOME/MIB
sudo nano /etc/telemetria/env        # SNMP credentials and Telegram token (0600)
sudo systemctl daemon-reload
sudo systemctl enable --now fusionmoduled
```

Notes:

- When run as a service, CSV, log and event files are created under
  `/var/lib/telemetria/output/` with a timestamp in the name at every start;
  a new set is written only when the daemon restarts.
- The daemon journal is read with `journalctl -u fusionmoduled.service`.
- The main Telegram message is refreshed at most every 60 seconds
  (`DASHBOARD_UPDATE_INTERVAL_SECONDS` and `LIVE_VIEW_UPDATE_INTERVAL_SECONDS`
  in `python/telemetry_dashboard/config.py`). Alarm notifications, CPU-state
  changes and command replies are event-driven and do not wait for that
  interval. On HTTP 429 the bot suspends every request until the
  `retry_after` delay expires.
- CPU throttling requires root and cgroup v2; with cgroup v1, or on WSL
  without cgroup v2, data collection continues with throttling disabled.

For architecture, command-line options, the whitelist format, alarm
thresholds and troubleshooting, see the Italian sections above.
