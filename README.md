# DBA Viewer

Visualizzatore dei backup **`.dba`** esportati dai registratori video di bordo **DResearch HydraIP**: video e posizione GPS sincronizzati, letti **direttamente dal file**, senza conversioni e senza installare nulla.

Un solo eseguibile per **Windows**, **Linux** e **macOS**: avvia un piccolo server locale e apre l'interfaccia nel browser.

![Interfaccia](docs/screenshot.png)

## Funzioni

- Elenco dei `.dba` nella cartella, aggiornato in tempo reale
- Riproduzione del video H.264 direttamente dal backup (0,5× → 32×), avanzamento frame per frame, salto di 10 s, schermo intero, salvataggio del fotogramma in PNG
- **Posizione in tempo reale** sulla mappa (OpenStreetMap), sincronizzata con il video: data e ora italiana, coordinate, velocità, direzione, altitudine
- Clic sul percorso o sul grafico della velocità per saltare a quel punto del video
- Copia coordinate, apertura in Google Maps, esportazione della traccia in **GPX**
- Più telecamere nello stesso backup: selettore dedicato
- Interfaccia responsive (desktop e smartphone)

## Download

Dalla pagina [Releases](../../releases/latest):

| Sistema | File |
|---|---|
| Windows 64 bit | `dba-viewer-windows-amd64.exe` |
| Linux 64 bit | `dba-viewer-linux-amd64` |
| Linux ARM 64 (Raspberry Pi 4/5) | `dba-viewer-linux-arm64` |
| macOS Apple Silicon (M1–M4) | `dba-viewer-macos-arm64` |
| macOS Intel | `dba-viewer-macos-amd64` |

## Uso

1. Metti l'eseguibile nella cartella con i file `.dba` (oppure trascina un `.dba` sull'eseguibile).
2. Avvialo: si apre il browser su `http://127.0.0.1:8765`.
3. Scegli il backup dall'elenco.

Per chiudere, chiudi la finestra del terminale (o `Ctrl+C`).

```
dba-viewer [opzioni] [file.dba | cartella]

  -dir CARTELLA   cartella con i .dba (default: cartella dell'eseguibile)
  -port 8765      porta HTTP (se occupata ne usa una libera)
  -listen IP      indirizzo di ascolto (default 127.0.0.1, solo questo computer)
  -no-browser     non aprire il browser
```

### Linux e macOS

```bash
chmod +x dba-viewer-*
./dba-viewer-linux-amd64 /percorso/backup.dba
```

Su macOS l'eseguibile non è firmato: al primo avvio togli la quarantena con

```bash
xattr -d com.apple.quarantine dba-viewer-macos-arm64
```

### Browser supportati

La decodifica video usa **WebCodecs**: Chrome / Edge (consigliati), Safari 16.4+, Firefox 130+.
Con browser più vecchi mappa e GPS funzionano comunque.

## Sicurezza e privacy

- Il server ascolta solo su `127.0.0.1`: i dati **non lasciano il computer** (l'unica connessione esterna sono le tessere della mappa OpenStreetMap e i CDN di Bootstrap/Leaflet).
- Con `-listen 0.0.0.0` l'interfaccia diventa raggiungibile dalla rete locale **senza autenticazione**: usalo solo su reti fidate.
- I video di bordo contengono dati personali: trattali secondo le regole privacy della tua azienda.

## Come funziona il formato `.dba`

Il file è un archivio **tar** con questa struttura:

```
backup-HERA-xxxxxxxxxx/
├── BackupInfo.dbx          informazioni sul backup (XML)
├── Tracks.dat              elenco tracce (XML): video e dati IBIS/GPS
├── Track0000/              traccia dati: GPS_LA, GPS_LG, GPS_AL, GPS_CO, GPS_SP (km/h), 1 punto/s
│   ├── Sequences.xml
│   └── 00000000.xml
└── Track0001/              traccia video
    ├── Sequences.xml       ordine dei segmenti
    ├── 00000000.xml        indice GOP: offset, dimensione, offset dei frame, timestamp UTC di ogni frame
    └── 00000000.av         H.264 Annex-B
```

I dati `.av` sono offuscati con uno **XOR a 4 byte** che riparte all'inizio di ogni GOP; la chiave si ricava dai primi 4 byte del GOP, che in chiaro sono sempre lo start code `00 00 00 01`.
Il campo `Password` di `BackupInfo.dbx` è lo SHA-256 della stringa vuota.

## Strumento da riga di comando: `dba2mp4`

In [`tools/dba2mp4`](tools/dba2mp4) c'è un convertitore C++ che crea un **MP4** leggero (H.264 Main@3.0) con metadati (data di ripresa, descrizione, posizione) e una traccia sottotitoli con data/ora e GPS. Richiede **ffmpeg**.

```
dba2mp4 [--orig] [--frame] [--png] [--hw] [--preset faster] [--crf 30] [--ffmpeg PATH] file.dba ...
```

Gli eseguibili per Windows, Linux e macOS sono nelle [Releases](../../releases/latest).

## Compilazione

Requisiti: Go 1.24+ (viewer), g++/clang con C++17 (dba2mp4).

```bash
./build.sh            # crea tutto in dist/
go run . -dir /percorso/backup
```

## Note

Progetto indipendente, non affiliato a DResearch Fahrzeugelektronik GmbH. Il software ufficiale per l'analisi delle registrazioni HydraIP è ImageFinder NX, fornito da DResearch con i registratori.
Il formato è stato ricavato, per interoperabilità, dall'analisi di backup a cui l'autore ha accesso legittimo. Il repository non contiene registrazioni.

`dba2mp4` avvia **ffmpeg** come programma esterno; ffmpeg non è incluso ed è distribuito con la propria licenza (LGPL/GPL).

## Licenza

[MIT](LICENSE) © 2026 Massimiliano Montaleone ([Fast0n](https://github.com/Fast0n))
