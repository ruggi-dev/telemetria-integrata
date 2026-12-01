# Telemetria integrata

Monitor integrato delle metriche CPU e I/O locali e dei sensori SNMP del
FusionModule800 per Linux e WSL 2.

## Requisiti

Il programma legge `/proc/stat`, `/proc/diskstats` e `/sys/dev/block`, quindi
non funziona come applicazione nativa Windows.

Su Ubuntu o Ubuntu in WSL 2 installa gli strumenti e le librerie per entrambi
i programmi:

```bash
sudo apt update
sudo apt install build-essential libsnmp-dev libcurl4-openssl-dev libjson-c-dev
```

## Compilazione

Dalla cartella del progetto compila il monitor e la dashboard Telegram:

```bash
make
```

Per eseguire i test:

```bash
make test
```

I test non interrogano la centralina reale: il timeout SNMP viene verificato
con un socket UDP locale. Per i test SNMP serve il MIB Huawei in
`$HOME/MIB`; se si trova altrove, impostare `ECC_MIB_DIR`.

Il Makefile usa GCC con le opzioni `-std=gnu99 -Wall -Wextra -O2` e crea
`build/fusionmodule-daemon` e `build/telegram-dashboard`. Per compilare solo
il daemon, senza le librerie Telegram, usare `make fusionmodule-daemon`.
Per ricompilare da zero:

```bash
make clean
make
```

I sorgenti C sono in `src/`, gli header in `include/`, lo script Bash originale
in `scripts/`, i test in `tests/` e i CSV generati in `output/`. Gli eseguibili
compilati vengono collocati in `build/`.

## Avvio

Per la raccolta integrata, impostare `ECC_HOST` (IP della centralina) e `ECC_COMMUNITY` nell'ambiente e avviare:

```bash
./build/fusionmodule-daemon
```

Il processo rimane in primo piano e termina con `Ctrl+C` o `SIGTERM`.
L'host è letto da `ECC_HOST`; `-H` ha la precedenza,
`-M` seleziona la directory MIB (predefinita `$HOME/MIB`) e `-o`
seleziona un **nuovo** file CSV. Un file CSV già esistente non viene
sovrascritto. `-h` mostra l'aiuto. Sono disponibili anche:

- `-c community`: specifica la community SNMPv2c, con precedenza su
  `ECC_COMMUNITY`. Preferire la variabile d'ambiente: gli argomenti possono
  essere visibili nella lista dei processi e nella cronologia della shell.
- `-i secondi`: intervallo nominale tra i campioni, intero positivo
  (predefinito: 1).
- `-d secondi`: durata della raccolta, intero positivo. Senza questa opzione
  il programma continua fino a Ctrl+C o SIGTERM.

Ad esempio, per raccogliere per un minuto con un campione ogni cinque secondi:

```bash
./build/fusionmodule-daemon -i 5 -d 60
```

La durata decorre dalla lettura iniziale dei contatori locali. Un campione
previsto esattamente alla scadenza può essere eseguito, a meno che un ciclo
precedente non abbia già raggiunto la fine della raccolta. Una richiesta SNMP
già avviata può far terminare il programma dopo la durata indicata. Se la
durata è inferiore all'intervallo, non viene registrato alcun campione.

Il programma crea `output/` nella directory corrente se necessario e scrive un
CSV e un log con nomi univoci. Ogni ciclo ha le colonne `timestamp`, `origine`,
`metrica`, `valore`, `unita` ed `errore`: due righe per CPU/I/O locali, una per
ognuno dei 15 OID del raccoglitore SNMP e tre conteggi (`alarms_critical`,
`alarms_major`, `alarms_minor`). Il timestamp identifica l'inizio del campione;
le richieste SNMP seguono la lettura delle metriche locali, quindi i valori non
sono necessariamente simultanei. Quando cambia l'elenco degli allarmi, il CSV
contiene anche una riga `origine=alarm` con l'evento, l'indice, la gravità e
il testo, oltre all'ora originale comunicata dall'ECC800. Per `NUOVO`, il campo
`timestamp` riporta l'ora di inizio comunicata dall'ECC800. Se l'ora ECC800
non è disponibile, `timestamp` e descrizione indicano `non disponibile`.
Per `RIENTRATO`, `timestamp` è l'ora in cui il daemon ha rilevato il rientro,
mentre la descrizione conserva l'ora di inizio dell'allarme.
Il CSV è la sorgente dello storico consultabile da Telegram.

L'orologio dell'ECC800 è avanti di circa 6 h 58 min rispetto al PC (fuso
UTC+8 contro UTC+1, con ~2 min di scarto). Il daemon sottrae questo offset
dall'ora degli allarmi, quindi CSV e Telegram mostrano l'ora locale del PC
(la voce `ora ECC800` è già convertita). Per cambiarlo, imposta
`ECC_CLOCK_OFFSET_SECONDS` (secondi da sommare all'ora ECC800; `0` la lascia
invariata). I CSV già registrati conservano l'ora originale dell'ECC800.

Gli allarmi attivi dell'ECC800 vengono rilevati con una scansione `GETNEXT`
della colonna `hwActiveAlarmText` ogni tre secondi circa, indipendentemente
dalla lettura dei sensori. Per ciascun indice trovato vengono letti livello,
ora e posizione. Le transizioni di allarme (nuovo e rientrato) sono registrate
nel CSV, nel log `*.alarms.log` accanto al CSV e nel log principale. Un errore
temporaneo SNMP conserva l'ultimo conteggio noto e viene riportato nel log.
La tabella espone soltanto gli allarmi ancora attivi, anche se iniziati prima
dell'avvio: non è una tabella storica. Gli allarmi già rientrati prima
dell'avvio non possono essere recuperati con questi OID. Lo storico nel CSV
contiene solo le transizioni osservate durante quella raccolta, oltre agli
allarmi attivi rilevati inizialmente; ogni avvio crea un nuovo CSV.

Il ciclo ha cadenza nominale di un secondo per impostazione predefinita; se la
richiesta SNMP è lenta può durare più a lungo. Il throughput usa il tempo monotono effettivamente
trascorso. Per evitare doppi conteggi sono esclusi partizioni, dispositivi
loop/RAM e dispositivi a blocchi con dispositivi sottostanti; restano possibili
limitazioni legate alla particolare topologia di storage. CPU e I/O sono del
computer che esegue il programma, non dell'intero datacenter.

Le temperature sono in °C, la potenza PSU in W, la potenza UPS in kW e il
carico UPS in percentuale; vengono applicate le scale indicate nel MIB.
Per la potenza DC il MIB indica un fattore 10 ma non specifica l'unità:
il CSV la identifica come `raw/10`, senza assumere che sia W. Nessuna di
queste potenze rappresenta necessariamente il consumo totale del datacenter.
Se SNMP non risponde o un OID non è disponibile, il valore è vuoto e l'errore
è registrato nel CSV e nel log; la raccolta delle metriche locali continua.
Un errore di configurazione iniziale, lettura locale o scrittura termina invece
il programma con errore.

SNMPv2c non cifra la community: usare il programma solo su una rete protetta
e sostituire la vecchia community se era stata condivisa.

## Dashboard Telegram

La dashboard e un programma C separato: legge il CSV mentre il daemon lo
scrive e aggiorna un unico messaggio Telegram con l'ultimo campione completo;
inoltre invia un messaggio Telegram per ogni nuova transizione nel log
`*.alarms.log` (sia apertura sia rientro).
Il daemon continua a funzionare e salvare i dati senza dipendere da Telegram.
La dashboard mostra CPU e I/O locali, temperature e alimentazione; i valori
non disponibili sono indicati come tali. I numeri sono arrotondati a due
decimali; il CSV conserva la precisione originale.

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

Avviare il daemon normalmente, quindi avviare la dashboard in un secondo
terminale, indicando il percorso mostrato dal daemon dopo `CSV:`:

```bash
./build/telegram-dashboard percorso/del/file.csv
```

Il corrispondente file `percorso/del/file.alarms.log` deve esistere: viene
creato dal daemon accanto al CSV. La dashboard legge il campione completo piu
recente anche se e stato scritto prima dell'avvio, poi controlla il CSV e il
log eventi circa ogni secondo. All'avvio la dashboard invia l'elenco dei comandi:

- `/temperatura`, `/alimentazione`, `/sistema`: creano una vista della
  categoria richiesta, aggiornata con i nuovi campioni. Solo l'ultima vista
  richiesta continua ad aggiornarsi; la dashboard completa rimane attiva.
- `/dashboard`: invia una copia dell'ultimo campione completo; il messaggio
  principale della dashboard continua ad aggiornarsi.
- `/allarmi`: mostra gli ultimi dieci eventi del CSV, in ordine di registrazione.
- `/aiuto` o `/start`: mostra i comandi disponibili.

Le viste riportano l'ora del campione e non interrogano direttamente l'ECC800:
usano i dati raccolti dal daemon. La vista di categoria viene aggiornata al
massimo ogni due secondi; mentre è attiva, anche la dashboard completa viene
aggiornata al massimo ogni due secondi per ridurre le richieste Telegram.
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
non indicano necessariamente una perdita di rete. L'avviso di arresto viene
tentato una sola volta: non può essere garantito se Telegram è irraggiungibile
o se il processo viene terminato improvvisamente. Gli avvisi di interruzione
in attesa sono conservati solo finché la dashboard rimane attiva.

Un invio puo essere ritardato da rete o limiti Telegram: in caso di errore
la dashboard riprova e usa il campione piu recente, rispettando l'eventuale
`retry_after` ricevuto. Durante un limite HTTP 429 sospende tutte le richieste
del bot fino alla scadenza indicata, inclusi aggiornamenti e comandi.
Gli errori sono riportati sul terminale della
dashboard. Se una risposta di creazione viene persa dopo che Telegram ha
accettato il messaggio, un tentativo successivo puo creare un duplicato.
La dashboard non rileva automaticamente la fine del daemon: l'ora mostrata
nel messaggio permette di riconoscere dati non piu aggiornati. Terminare
anche la dashboard con `Ctrl+C` o `SIGTERM`; se il daemon crea un nuovo CSV,
riavviarla indicando il nuovo percorso.

L'uso della dashboard invia le metriche, i timestamp e i testi degli allarmi
ai server Telegram. Verificare che cio sia consentito per i dati monitorati.
Non implementa allerte a soglia, controllo cgroups v2 o power-capping basato
sugli allarmi.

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
