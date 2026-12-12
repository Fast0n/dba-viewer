// dba-viewer - Visualizzatore dei backup .dba (DResearch HydraIP):
// video e posizione GPS sincronizzati, direttamente dal file, senza conversioni.
//
// Uso:
//
//	dba-viewer                     elenca i .dba nella cartella dell'eseguibile
//	dba-viewer file.dba            apre direttamente il file (anche trascinandolo sull'eseguibile)
//	dba-viewer -dir C:\video       usa un'altra cartella
//	dba-viewer -port 8765 -no-browser -listen 127.0.0.1
//
// Autore: Massimiliano Montaleone (https://github.com/Fast0n) - Licenza MIT
package main

import (
	"embed"
	"encoding/binary"
	"encoding/json"
	"flag"
	"fmt"
	"log"
	"math"
	"net"
	"net/http"
	"net/url"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"sort"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/Fast0n/dba-viewer/dba"
)

//go:embed web/index.html
var web embed.FS

var version = "dev"

var (
	baseDir string
	cache   = map[string]*dba.Backup{}
	cacheMu sync.Mutex
)

// ---------------------------------------------------------------- utilità

func exeDir() string {
	p, err := os.Executable()
	if err != nil {
		return "."
	}
	if r, err := filepath.EvalSymlinks(p); err == nil {
		p = r
	}
	return filepath.Dir(p)
}

func apriBrowser(u string) {
	var cmd *exec.Cmd
	switch runtime.GOOS {
	case "windows":
		cmd = exec.Command("rundll32", "url.dll,FileProtocolHandler", u)
	case "darwin":
		cmd = exec.Command("open", u)
	default:
		cmd = exec.Command("xdg-open", u)
	}
	_ = cmd.Start()
}

func jsonOut(w http.ResponseWriter, v any) {
	w.Header().Set("Content-Type", "application/json; charset=utf-8")
	w.Header().Set("Cache-Control", "no-store")
	_ = json.NewEncoder(w).Encode(v)
}

func errOut(w http.ResponseWriter, code int, msg string) {
	w.Header().Set("Content-Type", "application/json; charset=utf-8")
	w.WriteHeader(code)
	_ = json.NewEncoder(w).Encode(map[string]string{"errore": msg})
}

// percorso sicuro: solo file .dba dentro la cartella di lavoro
func percorso(nome string) (string, bool) {
	nome = filepath.Base(filepath.Clean("/" + nome))
	if !strings.EqualFold(filepath.Ext(nome), ".dba") {
		return "", false
	}
	return filepath.Join(baseDir, nome), true
}

// apre (o riprende dalla cache) un backup; se il file e' cambiato lo rilegge
func backup(nome string) (*dba.Backup, error) {
	p, ok := percorso(nome)
	if !ok {
		return nil, fmt.Errorf("nome file non valido")
	}
	st, err := os.Stat(p)
	if err != nil {
		return nil, fmt.Errorf("file non trovato")
	}
	cacheMu.Lock()
	defer cacheMu.Unlock()
	if b, ok := cache[p]; ok {
		if b.Size == st.Size() && b.ModTime.Equal(st.ModTime()) {
			return b, nil
		}
		// Niente Close qui: altre richieste potrebbero ancora leggere dal vecchio
		// backup (es. un GOP in download). Il file viene chiuso dal finalizer di
		// os.File quando non e' piu' referenziato.
		delete(cache, p)
	}
	b, err := dba.Open(p)
	if err != nil {
		return nil, err
	}
	cache[p] = b
	return b, nil
}

// ---------------------------------------------------------------- API

type fileInfo struct {
	Nome  string `json:"nome"`
	Byte  int64  `json:"byte"`
	Modif string `json:"modificato"`
}

func apiFiles(w http.ResponseWriter, r *http.Request) {
	ents, err := os.ReadDir(baseDir)
	if err != nil {
		errOut(w, 500, err.Error())
		return
	}
	out := []fileInfo{}
	for _, e := range ents {
		if e.IsDir() || !strings.EqualFold(filepath.Ext(e.Name()), ".dba") {
			continue
		}
		if i, err := e.Info(); err == nil {
			out = append(out, fileInfo{e.Name(), i.Size(), i.ModTime().UTC().Format(time.RFC3339)})
		}
	}
	sort.Slice(out, func(i, j int) bool { return out[i].Modif > out[j].Modif })
	jsonOut(w, map[string]any{"cartella": baseDir, "file": out, "versione": version})
}

func apiOpen(w http.ResponseWriter, r *http.Request) {
	b, err := backup(r.URL.Query().Get("f"))
	if err != nil {
		errOut(w, 404, err.Error())
		return
	}
	type vt struct {
		Nome   string  `json:"nome"`
		W      int     `json:"w"`
		H      int     `json:"h"`
		Codec  string  `json:"codec"`
		Inizio int64   `json:"inizio"`
		Fine   int64   `json:"fine"`
		Frame  int     `json:"frame"`
		Gop    []int64 `json:"gop"` // istante del primo frame di ogni GOP
	}
	var video []vt
	for i, v := range b.Video {
		g := make([]int64, len(v.Gops))
		for j := range v.Gops {
			g[j] = v.Gops[j].Frames[0].TimeMs
		}
		video = append(video, vt{v.Name, v.Width, v.Height, b.Codec(i), v.StartMs, v.EndMs, v.NFrames, g})
	}
	gps := b.Gps
	if gps == nil {
		gps = []dba.GpsPoint{}
	}
	jsonOut(w, map[string]any{
		"file": filepath.Base(b.Path), "byte": b.Size, "creato": b.Created,
		"inizio": b.StartUTC, "fine": b.EndUTC, "utente": b.User,
		"video": video, "gpsNome": b.GpsName, "gps": gps,
	})
}

// Formato binario (little endian):
//
//	uint32 numero frame
//	per ogni frame: float64 istante ms, uint32 offset, uint32 lunghezza
//	dati H.264 Annex-B in chiaro
func apiGop(w http.ResponseWriter, r *http.Request) {
	q := r.URL.Query()
	b, err := backup(q.Get("f"))
	if err != nil {
		errOut(w, 404, err.Error())
		return
	}
	tr, _ := strconv.Atoi(q.Get("v"))
	i, _ := strconv.Atoi(q.Get("i"))
	data, g, err := b.GopData(tr, i)
	if err != nil {
		errOut(w, 400, err.Error())
		return
	}
	frames := g.Frames
	if q.Get("k") == "1" && len(frames) > 0 { // solo il fotogramma chiave (riproduzione veloce)
		frames = frames[:1]
		data = data[:frames[0].Off+frames[0].Len]
	}
	hdr := make([]byte, 4+16*len(frames))
	binary.LittleEndian.PutUint32(hdr, uint32(len(frames)))
	for k, f := range frames {
		o := 4 + 16*k
		binary.LittleEndian.PutUint64(hdr[o:], math.Float64bits(float64(f.TimeMs)))
		binary.LittleEndian.PutUint32(hdr[o+8:], uint32(f.Off))
		binary.LittleEndian.PutUint32(hdr[o+12:], uint32(f.Len))
	}
	w.Header().Set("Content-Type", "application/octet-stream")
	w.Header().Set("Content-Length", strconv.Itoa(len(hdr)+len(data)))
	w.Header().Set("Cache-Control", "private, max-age=3600")
	_, _ = w.Write(hdr)
	_, _ = w.Write(data)
}

func apiGpx(w http.ResponseWriter, r *http.Request) {
	b, err := backup(r.URL.Query().Get("f"))
	if err != nil {
		errOut(w, 404, err.Error())
		return
	}
	nome := strings.TrimSuffix(filepath.Base(b.Path), filepath.Ext(b.Path))
	w.Header().Set("Content-Type", "application/gpx+xml")
	w.Header().Set("Content-Disposition", "attachment; filename=\""+url.PathEscape(nome)+".gpx\"")
	fmt.Fprintf(w, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<gpx version=\"1.1\" creator=\"dba-viewer\" xmlns=\"http://www.topografix.com/GPX/1/1\">\n<trk><name>%s</name><trkseg>\n", xmlEsc(b.GpsName))
	for _, p := range b.Gps {
		fmt.Fprintf(w, "<trkpt lat=\"%.6f\" lon=\"%.6f\"><ele>%.1f</ele><time>%s</time></trkpt>\n",
			p.Lat, p.Lon, p.Alt, time.UnixMilli(p.TimeMs).UTC().Format("2006-01-02T15:04:05.000Z"))
	}
	fmt.Fprint(w, "</trkseg></trk>\n</gpx>\n")
}

func xmlEsc(s string) string {
	return strings.NewReplacer("&", "&amp;", "<", "&lt;", ">", "&gt;", "\"", "&quot;").Replace(s)
}

func pagina(w http.ResponseWriter, r *http.Request) {
	if r.URL.Path != "/" {
		http.NotFound(w, r)
		return
	}
	d, _ := web.ReadFile("web/index.html")
	w.Header().Set("Content-Type", "text/html; charset=utf-8")
	w.Header().Set("Cache-Control", "no-store")
	_, _ = w.Write(d)
}

// Protezione DNS rebinding: con ascolto su loopback accetta solo richieste
// indirizzate a localhost, cosi' una pagina web esterna non puo' leggere i
// backup tramite il server locale.
func soloLocale(next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		host := r.Host
		if h, _, err := net.SplitHostPort(host); err == nil {
			host = h
		}
		host = strings.Trim(host, "[]")
		if !strings.EqualFold(host, "localhost") {
			if ip := net.ParseIP(host); ip == nil || !ip.IsLoopback() {
				http.Error(w, "host non consentito", http.StatusForbidden)
				return
			}
		}
		next.ServeHTTP(w, r)
	})
}

// ---------------------------------------------------------------- main

func main() {
	dir := flag.String("dir", "", "cartella con i file .dba (default: cartella dell'eseguibile)")
	port := flag.Int("port", 8765, "porta HTTP")
	listen := flag.String("listen", "127.0.0.1", "indirizzo di ascolto (0.0.0.0 = rete locale, senza autenticazione!)")
	noBrowser := flag.Bool("no-browser", false, "non aprire il browser")
	flag.Parse()

	apri := ""
	if flag.NArg() > 0 { // file trascinato sull'eseguibile
		p, _ := filepath.Abs(flag.Arg(0))
		if st, err := os.Stat(p); err == nil && st.IsDir() {
			baseDir = p
		} else {
			baseDir, apri = filepath.Dir(p), filepath.Base(p)
		}
	}
	if *dir != "" {
		baseDir, _ = filepath.Abs(*dir)
	}
	if baseDir == "" {
		baseDir = exeDir()
		if wd, err := os.Getwd(); err == nil && runtime.GOOS != "darwin" {
			// avviato da terminale in un'altra cartella: usa quella corrente se contiene .dba
			if m, _ := filepath.Glob(filepath.Join(wd, "*.dba")); len(m) > 0 {
				baseDir = wd
			}
		}
	}

	ln, err := net.Listen("tcp", fmt.Sprintf("%s:%d", *listen, *port))
	if err != nil {
		ln, err = net.Listen("tcp", *listen+":0") // porta occupata: una libera qualsiasi
		if err != nil {
			log.Fatal(err)
		}
	}
	host := *listen
	if host == "0.0.0.0" || host == "" {
		host = "127.0.0.1"
	}
	u := fmt.Sprintf("http://%s:%d/", host, ln.Addr().(*net.TCPAddr).Port)
	if apri != "" {
		u += "?f=" + url.QueryEscape(apri)
	}

	mux := http.NewServeMux()
	mux.HandleFunc("/", pagina)
	mux.HandleFunc("/api/files", apiFiles)
	mux.HandleFunc("/api/open", apiOpen)
	mux.HandleFunc("/api/gop", apiGop)
	mux.HandleFunc("/api/gpx", apiGpx)

	fmt.Printf("dba-viewer %s\n", version)
	fmt.Printf("Cartella: %s\n", baseDir)
	fmt.Printf("Apri:     %s\n", u)
	fmt.Println("Chiudi questa finestra (o Ctrl+C) per terminare.")
	if !*noBrowser {
		go func() { time.Sleep(300 * time.Millisecond); apriBrowser(u) }()
	}
	var handler http.Handler = mux
	if ip := net.ParseIP(*listen); *listen == "localhost" || (ip != nil && ip.IsLoopback()) {
		handler = soloLocale(mux)
	}
	srv := &http.Server{
		Handler:           handler,
		ReadHeaderTimeout: 10 * time.Second,
	}
	log.Fatal(srv.Serve(ln))
}
