// Package dba legge i backup .dba esportati dai registratori DResearch HydraIP.
//
// Il file .dba e' un archivio tar con:
//   - BackupInfo.dbx          informazioni sul backup (XML)
//   - Tracks.dat              elenco tracce (video e dati GPS/IBIS)
//   - TrackNNNN/Sequences.xml ordine dei segmenti
//   - TrackNNNN/XXXXXXXX.xml  indice dei GOP (offset, frame, timestamp)
//   - TrackNNNN/XXXXXXXX.av   dati H.264 Annex-B "cifrati" con XOR a 4 byte
//
// La chiave XOR riparte da ogni GOP e si ricava dai suoi primi 4 byte,
// che in chiaro sono sempre lo start code 00 00 00 01.
package dba

import (
	"bytes"
	"errors"
	"fmt"
	"io"
	"os"
	"path"
	"sort"
	"strconv"
	"strings"
	"sync"
	"time"
)

// ---------------------------------------------------------------- tipi pubblici

// Frame e' un singolo fotogramma dentro un GOP.
type Frame struct {
	TimeMs int64 // istante reale (ms dall'epoca Unix, UTC)
	Off    int64 // offset relativo all'inizio del GOP
	Len    int64
}

// Gop e' un gruppo di fotogrammi che inizia con un fotogramma chiave.
type Gop struct {
	Seg    int   // indice del segmento (.av)
	Off    int64 // offset nel file .av
	Size   int64
	Frames []Frame
}

// VideoTrack e' una telecamera.
type VideoTrack struct {
	Name    string
	Dir     string
	Width   int
	Height  int
	Segs    []string // percorsi dei file .av nell'archivio
	Gops    []Gop
	StartMs int64
	EndMs   int64
	NFrames int
}

// GpsPoint e' un punto della traccia GPS.
type GpsPoint struct {
	TimeMs int64   `json:"t"`
	Lat    float64 `json:"la"`
	Lon    float64 `json:"lo"`
	Alt    float64 `json:"al"`
	Course float64 `json:"co"`
	Speed  float64 `json:"sp"` // km/h
}

// Backup e' un file .dba aperto.
type Backup struct {
	Path     string
	Size     int64
	ModTime  time.Time
	Created  string
	StartUTC string
	EndUTC   string
	User     string
	Video    []*VideoTrack
	GpsName  string
	Gps      []GpsPoint

	mu   sync.Mutex
	f    *os.File
	tar  map[string]entry
	root string
}

// ---------------------------------------------------------------- tar

type entry struct{ off, size int64 }

func readTar(f *os.File) (map[string]entry, error) {
	idx := map[string]entry{}
	h := make([]byte, 512)
	var pos int64
	longName := ""
	for {
		if _, err := f.ReadAt(h, pos); err != nil {
			break
		}
		if bytes.Count(h, []byte{0}) == 512 {
			break
		}
		var sz int64
		if h[124]&0x80 != 0 { // base-256
			for _, c := range h[125:136] {
				sz = sz<<8 | int64(c)
			}
		} else {
			for _, c := range h[124:136] {
				if c >= '0' && c <= '7' {
					sz = sz*8 + int64(c-'0')
				} else if c == 0 {
					break
				}
			}
		}
		typ := h[156]
		name := cstr(h[0:100])
		if string(h[257:262]) == "ustar" && h[345] != 0 {
			name = cstr(h[345:500]) + "/" + name
		}
		data := pos + 512
		if sz < 0 {
			return nil, errors.New("intestazione tar non valida")
		}
		if typ == 'L' {
			if sz > 1<<16 { // nome lungo GNU: con un file corrotto eviterebbe allocazioni enormi
				return nil, errors.New("nome lungo tar non valido")
			}
			b := make([]byte, sz)
			if _, err := f.ReadAt(b, data); err != nil {
				return nil, err
			}
			longName = cstr(b)
		} else {
			if longName != "" {
				name, longName = longName, ""
			}
			name = strings.TrimPrefix(name, "./")
			if typ == '0' || typ == 0 {
				idx[name] = entry{data, sz}
			}
		}
		pos = data + (sz+511)/512*512
	}
	if len(idx) == 0 {
		return nil, errors.New("archivio vuoto o non valido")
	}
	return idx, nil
}

func cstr(b []byte) string {
	if i := bytes.IndexByte(b, 0); i >= 0 {
		b = b[:i]
	}
	return string(b)
}

func (b *Backup) has(name string) bool { _, ok := b.tar[name]; return ok }

func (b *Backup) readAll(name string) ([]byte, error) {
	e, ok := b.tar[name]
	if !ok {
		return nil, fmt.Errorf("%s non trovato", name)
	}
	buf := make([]byte, e.size)
	_, err := b.f.ReadAt(buf, e.off)
	return buf, err
}

func (b *Backup) text(name string) string {
	d, _ := b.readAll(name)
	return string(d)
}

// ---------------------------------------------------------------- mini-parser XML (veloce, senza DOM)

// blocks restituisce i contenuti di tutti i <tag ...>...</tag>
func blocks(s, tag string) []string {
	var out []string
	open, close := "<"+tag, "</"+tag+">"
	p := 0
	for {
		i := strings.Index(s[p:], open)
		if i < 0 {
			break
		}
		i += p
		j := i + len(open)
		if j >= len(s) || (s[j] != '>' && s[j] != ' ') {
			p = j
			continue
		}
		a := strings.IndexByte(s[j:], '>')
		if a < 0 {
			break
		}
		a += j
		if s[a-1] == '/' { // tag vuoto <tag />
			out = append(out, "")
			p = a + 1
			continue
		}
		e := strings.Index(s[a:], close)
		if e < 0 {
			break
		}
		e += a
		out = append(out, s[a+1:e])
		p = e + len(close)
	}
	return out
}

func first(s, tag string) string {
	open := "<" + tag + ">"
	i := strings.Index(s, open)
	if i < 0 {
		v := blocks(s, tag)
		if len(v) > 0 {
			return v[0]
		}
		return ""
	}
	i += len(open)
	j := strings.Index(s[i:], "</"+tag+">")
	if j < 0 {
		return ""
	}
	return s[i : i+j]
}

func atoi(s string) int64 { v, _ := strconv.ParseInt(strings.TrimSpace(s), 10, 64); return v }

func parseTime(s string) int64 {
	t, err := time.Parse(time.RFC3339Nano, strings.TrimSpace(s))
	if err != nil {
		return 0
	}
	return t.UnixMilli()
}

// ---------------------------------------------------------------- apertura

// Open apre un file .dba e ne legge indice, tracce e GPS (non i dati video).
func Open(p string) (*Backup, error) {
	f, err := os.Open(p)
	if err != nil {
		return nil, err
	}
	st, _ := f.Stat()
	b := &Backup{Path: p, f: f, Size: st.Size(), ModTime: st.ModTime()}
	if b.tar, err = readTar(f); err != nil {
		f.Close()
		return nil, err
	}
	for n := range b.tar {
		if n == "Tracks.dat" || strings.HasSuffix(n, "/Tracks.dat") {
			b.root = strings.TrimSuffix(n, "Tracks.dat")
			break
		}
	}
	info := b.text(b.root + "BackupInfo.dbx")
	b.Created, b.StartUTC, b.EndUTC, b.User = first(info, "Creation"), first(info, "Start"), first(info, "End"), first(info, "User")

	tracks := b.text(b.root + "Tracks.dat")
	for _, t := range blocks(tracks, "TrackDBB") {
		dir := first(t, "trackDirectory")
		name := first(t, "trackName")
		if dir == "" {
			continue
		}
		if strings.Contains(t, "GPS_LA") || strings.Contains(t, "GPS_LG") {
			b.GpsName = name
			b.readGps(b.root + dir + "/")
		}
	}
	// le tracce video vanno cercate nel testo completo per riconoscerne il tipo
	for _, part := range strings.Split(tracks, "<TrackDBB")[1:] {
		if !strings.Contains(part, "VideoTrackDBB") {
			continue
		}
		dir, name := first(part, "trackDirectory"), first(part, "trackName")
		if dir == "" {
			continue
		}
		if v := b.readVideo(name, b.root+dir+"/"); v != nil {
			b.Video = append(b.Video, v)
		}
	}
	if len(b.Video) == 0 { // ripiego: qualunque cartella con file .av
		dirs := map[string]bool{}
		for n := range b.tar {
			if strings.HasSuffix(n, ".av") {
				dirs[path.Dir(n)+"/"] = true
			}
		}
		for d := range dirs {
			if v := b.readVideo(strings.TrimSuffix(path.Base(d), "/"), d); v != nil {
				b.Video = append(b.Video, v)
			}
		}
	}
	if len(b.Video) == 0 && len(b.Gps) == 0 {
		f.Close()
		return nil, errors.New("nessuna traccia video o GPS trovata")
	}
	return b, nil
}

// Close chiude il file.
func (b *Backup) Close() error { return b.f.Close() }

func (b *Backup) segments(dir, ext string) []string {
	var names []string
	for _, n := range blocks(b.text(dir+"Sequences.xml"), "filename") {
		names = append(names, strings.TrimSpace(n))
	}
	if len(names) == 0 {
		for n := range b.tar {
			if strings.HasPrefix(n, dir) && strings.HasSuffix(n, ".xml") && !strings.HasSuffix(n, "Sequences.xml") {
				names = append(names, strings.TrimSuffix(strings.TrimPrefix(n, dir), ".xml"))
			}
		}
		sort.Strings(names)
	}
	return names
}

func (b *Backup) readVideo(name, dir string) *VideoTrack {
	v := &VideoTrack{Name: name, Dir: dir}
	for _, n := range b.segments(dir, ".av") {
		av, xml := dir+n+".av", dir+n+".xml"
		if !b.has(av) || !b.has(xml) {
			continue
		}
		seg := len(v.Segs)
		v.Segs = append(v.Segs, av)
		for _, g := range blocks(b.text(xml), "GOPDBB") {
			gop := Gop{Seg: seg, Off: atoi(first(g, "avDataOffset")), Size: atoi(first(g, "size"))}
			if v.Width == 0 {
				v.Width, v.Height = int(atoi(first(g, "width"))), int(atoi(first(g, "height")))
			}
			offs := blocks(first(g, "offsets"), "int")
			ts := blocks(first(g, "timestamps"), "dateTime")
			n := len(ts)
			if len(offs) < n {
				n = len(offs)
			}
			if n == 0 || gop.Size <= 0 {
				continue
			}
			for i := 0; i < n; i++ {
				o := atoi(offs[i])
				end := gop.Size
				if i+1 < len(offs) {
					end = atoi(offs[i+1])
				}
				if o < 0 || end > gop.Size || end <= o {
					continue
				}
				gop.Frames = append(gop.Frames, Frame{TimeMs: parseTime(ts[i]), Off: o, Len: end - o})
			}
			if len(gop.Frames) > 0 {
				v.Gops = append(v.Gops, gop)
				v.NFrames += len(gop.Frames)
			}
		}
	}
	if len(v.Gops) == 0 {
		return nil
	}
	sort.SliceStable(v.Gops, func(i, j int) bool { return v.Gops[i].Frames[0].TimeMs < v.Gops[j].Frames[0].TimeMs })
	v.StartMs = v.Gops[0].Frames[0].TimeMs
	last := v.Gops[len(v.Gops)-1]
	v.EndMs = last.Frames[len(last.Frames)-1].TimeMs
	return v
}

func (b *Backup) readGps(dir string) {
	for _, n := range b.segments(dir, ".xml") {
		x := b.text(dir + n + ".xml")
		for _, g := range blocks(x, "GOPDBB") {
			ts := blocks(first(g, "timestamps"), "dateTime")
			fr := blocks(g, "FrameDBB")
			for i := 0; i < len(ts) && i < len(fr); i++ {
				p := GpsPoint{TimeMs: parseTime(ts[i])}
				ok := false
				for _, it := range blocks(fr[i], "item") {
					k := strings.TrimSpace(first(first(it, "key"), "string"))
					val, err := strconv.ParseFloat(strings.TrimSpace(first(first(it, "value"), "string")), 64)
					if err != nil {
						continue
					}
					switch k {
					case "GPS_LA":
						p.Lat, ok = val, true
					case "GPS_LG":
						p.Lon = val
					case "GPS_AL":
						p.Alt = val
					case "GPS_CO":
						p.Course = val
					case "GPS_SP":
						p.Speed = val
					}
				}
				if !ok || (p.Lat == 0 && p.Lon == 0) {
					continue
				}
				// il registratore salva ogni punto due volte: si tiene l'ultimo
				if l := len(b.Gps); l > 0 && p.TimeMs-b.Gps[l-1].TimeMs < 500 {
					b.Gps[l-1] = p
				} else {
					b.Gps = append(b.Gps, p)
				}
			}
		}
	}
	sort.SliceStable(b.Gps, func(i, j int) bool { return b.Gps[i].TimeMs < b.Gps[j].TimeMs })
}

// ---------------------------------------------------------------- dati video

// decode toglie lo XOR dal GOP (in place).
func decode(p []byte) {
	if len(p) < 4 {
		return
	}
	k := [4]byte{p[0], p[1], p[2], p[3] ^ 1}
	for i := range p {
		p[i] ^= k[i&3]
	}
}

// GopData restituisce i byte H.264 Annex-B in chiaro di un GOP.
func (b *Backup) GopData(track, i int) ([]byte, *Gop, error) {
	if track < 0 || track >= len(b.Video) {
		return nil, nil, errors.New("traccia inesistente")
	}
	v := b.Video[track]
	if i < 0 || i >= len(v.Gops) {
		return nil, nil, errors.New("GOP inesistente")
	}
	g := &v.Gops[i]
	e := b.tar[v.Segs[g.Seg]]
	if g.Off+g.Size > e.size {
		return nil, nil, errors.New("GOP oltre la fine del segmento")
	}
	buf := make([]byte, g.Size)
	b.mu.Lock()
	_, err := b.f.ReadAt(buf, e.off+g.Off)
	b.mu.Unlock()
	if err != nil && err != io.EOF {
		return nil, nil, err
	}
	decode(buf)
	return buf, g, nil
}

// Codec restituisce la stringa codec WebCodecs (es. "avc1.42401E") ricavata dall'SPS.
func (b *Backup) Codec(track int) string {
	data, _, err := b.GopData(track, 0)
	if err != nil {
		return "avc1.42E01E"
	}
	for i := 0; i+7 < len(data) && i < 4096; i++ {
		if data[i] == 0 && data[i+1] == 0 && data[i+2] == 1 && data[i+3]&0x1f == 7 {
			return fmt.Sprintf("avc1.%02X%02X%02X", data[i+4], data[i+5], data[i+6])
		}
	}
	return "avc1.42E01E"
}

// FindGop restituisce l'indice del GOP che contiene l'istante t (ms).
func (v *VideoTrack) FindGop(t int64) int {
	i := sort.Search(len(v.Gops), func(i int) bool { return v.Gops[i].Frames[0].TimeMs > t })
	if i > 0 {
		i--
	}
	return i
}
