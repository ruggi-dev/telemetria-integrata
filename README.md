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

Per la raccolta integrata, impostare `ECC_COMMUNITY` nell'ambiente e avviare:

```bash
./build/fusionmodule-daemon
```

Il processo rimane in primo piano e termina con `Ctrl+C` o `SIGTERM`.
Il valore predefinito dell'host è `172.29.2.30`; `-H` lo modifica,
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
`metrica`, `valore`, `unita` ed `errore`: due righe per CPU/I/O locali e una
per ognuno dei 15 OID del raccoglitore SNMP. Il timestamp identifica l'inizio
del campione; la richiesta SNMP segue la lettura delle metriche locali, quindi
i valori non sono necessariamente simultanei.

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
scrive e aggiorna un unico messaggio Telegram con l'ultimo campione completo.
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

La dashboard legge il campione completo piu recente anche se e stato scritto
prima dell'avvio, poi controlla il CSV circa ogni secondo. Il primo campione
crea un messaggio; i successivi modificano lo stesso messaggio. Un nuovo
avvio della dashboard crea un nuovo messaggio. Se il messaggio viene eliminato
e Telegram lo segnala come non trovato, la dashboard ne crea un altro.

Un invio puo essere ritardato da rete o limiti Telegram: in caso di errore
la dashboard riprova e usa il campione piu recente, rispettando l'eventuale
`retry_after` ricevuto. Gli errori sono riportati sul terminale della
dashboard. Se una risposta di creazione viene persa dopo che Telegram ha
accettato il messaggio, un tentativo successivo puo creare un duplicato.
La dashboard non rileva automaticamente la fine del daemon: l'ora mostrata
nel messaggio permette di riconoscere dati non piu aggiornati. Terminare
anche la dashboard con `Ctrl+C` o `SIGTERM`; se il daemon crea un nuovo CSV,
riavviarla indicando il nuovo percorso.

L'uso della dashboard invia le metriche e il timestamp ai server Telegram.
Verificare che cio sia consentito per i dati monitorati. Non implementa
allerte a soglia o controllo del carico.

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
