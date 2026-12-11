// dba2mp4 - Backup .dba (HERA / hydraip) -> MP4 originale + MP4 compresso + frame JPG
// Massimiliano Montaleone - https://github.com/Fast0n
//
// Uso:  dba2mp4.exe [opzioni] file1.dba [file2.dba ...]
//       (senza file: elabora tutti i .dba nella cartella dell'exe)
//
// Opzioni:
// Default: crea SOLO l'MP4 compresso accanto al .dba (<nome>.mp4), nessun file temporaneo.
//   --orig          crea anche l'MP4 originale senza ricodifica (<nome>_originale.mp4)
//   --frame         estrae anche tutti i frame JPG (cartella <nome>_frame)
//   --png           frame in PNG invece di JPG
//   --hw            usa l'encoder hardware se disponibile (NVIDIA / Intel / AMD)
//   --preset NOME   preset x264 (default: faster)
//   --crf N         qualità x264 (default: 30, più alto = più leggero)
//   --ffmpeg PATH   percorso di ffmpeg.exe
//
// Compilazione (MinGW-w64):  g++ -O3 -std=c++17 -municode -static -o dba2mp4.exe dba2mp4.cpp
// Compilazione (MSVC):       cl /O2 /std:c++17 /EHsc dba2mp4.cpp

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#include <filesystem>
#include <algorithm>
#include <cmath>

#ifdef _WIN32
  #define WIN32_LEAN_AND_MEAN
  #include <windows.h>
#else
  #include <sys/wait.h>
#endif

namespace fs = std::filesystem;
using std::string;
using std::vector;

// ---------------------------------------------------------------- utilità

static void logf(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt); vfprintf(stdout, fmt, ap); va_end(ap); fflush(stdout);
}

static FILE* apri(const fs::path& p, const char* mode) {
#ifdef _WIN32
    wchar_t wm[8]; for (int i = 0; i < 8; i++) { wm[i] = (wchar_t)mode[i]; if (!mode[i]) break; }
    return _wfopen(p.c_str(), wm);
#else
    return fopen(p.c_str(), mode);
#endif
}

static int seek64(FILE* f, int64_t off) {
#ifdef _WIN32
    return _fseeki64(f, off, SEEK_SET);
#else
    return fseeko(f, (off_t)off, SEEK_SET);
#endif
}

static fs::path da_utf8(const string& s) {
#ifdef _WIN32
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return fs::path(w);
#else
    return fs::path(s);
#endif
}

static string a_utf8(const fs::path& p) {
#ifdef _WIN32
    const std::wstring& w = p.native();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
#else
    return p.string();
#endif
}

static string nome_sicuro(string s) {
    for (char& c : s) if (strchr("\\/:*?\"<>|", c) || (unsigned char)c < 32) c = '_';
    while (!s.empty() && (s.back() == ' ' || s.back() == '.')) s.pop_back();
    while (!s.empty() && s.front() == ' ') s.erase(s.begin());
    return s.empty() ? "video" : s;
}

// Tutti i contenuti tra <tag ...> e </tag>
static vector<string> blocchi(const string& xml, const string& tag) {
    vector<string> out;
    string ap = "<" + tag, ch = "</" + tag + ">";
    size_t p = 0;
    while ((p = xml.find(ap, p)) != string::npos) {
        char nx = p + ap.size() < xml.size() ? xml[p + ap.size()] : 0;
        if (nx != '>' && nx != ' ') { p += ap.size(); continue; }
        size_t a = xml.find('>', p);
        if (a == string::npos) break;
        size_t b = xml.find(ch, a);
        if (b == string::npos) break;
        out.push_back(xml.substr(a + 1, b - a - 1));
        p = b + ch.size();
    }
    return out;
}

static string primo(const string& xml, const string& tag) {
    auto v = blocchi(xml, tag);
    return v.empty() ? string() : v[0];
}

// "2026-12-10T15:10:55.919Z" -> secondi (epoch)
static double ts_sec(const string& s) {
    int Y, M, D, h, m; double sec;
    if (sscanf(s.c_str(), "%d-%d-%dT%d:%d:%lf", &Y, &M, &D, &h, &m, &sec) != 6) return 0;
    Y -= M <= 2;
    int64_t era = (Y >= 0 ? Y : Y - 399) / 400;
    int64_t yoe = Y - era * 400;
    int64_t doy = (153 * (M + (M > 2 ? -3 : 9)) + 2) / 5 + D - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days = era * 146097 + doe - 719468;
    return days * 86400.0 + h * 3600.0 + m * 60.0 + sec;
}

// ---------------------------------------------------------------- lettura TAR

struct Voce { int64_t off, size; };

struct Tar {
    FILE* f = nullptr;
    std::map<string, Voce> voci;

    bool apri_tar(const fs::path& p) {
        f = apri(p, "rb");
        if (!f) return false;
        unsigned char h[512];
        int64_t pos = 0;
        string lungo;
        while (true) {
            if (seek64(f, pos) || fread(h, 1, 512, f) != 512) break;
            bool vuoto = true;
            for (int i = 0; i < 512; i++) if (h[i]) { vuoto = false; break; }
            if (vuoto) break;
            int64_t sz = 0;
            if (h[124] & 0x80) {                       // base-256
                for (int i = 125; i < 136; i++) sz = (sz << 8) | h[i];
            } else {
                for (int i = 124; i < 136 && h[i]; i++) if (h[i] >= '0' && h[i] <= '7') sz = sz * 8 + (h[i] - '0');
            }
            char tipo = (char)h[156];
            string nome((char*)h, strnlen((char*)h, 100));
            if (!memcmp(h + 257, "ustar", 5) && h[345]) {
                string pre((char*)h + 345, strnlen((char*)h + 345, 155));
                nome = pre + "/" + nome;
            }
            int64_t dati = pos + 512;
            if (tipo == 'L') {                         // nome lungo GNU
                lungo.assign((size_t)sz, 0);
                seek64(f, dati);
                if (fread(&lungo[0], 1, (size_t)sz, f) != (size_t)sz) break;
                lungo.resize(strnlen(lungo.c_str(), lungo.size()));
            } else {
                if (!lungo.empty()) { nome = lungo; lungo.clear(); }
                while (nome.rfind("./", 0) == 0) nome.erase(0, 2);
                if (tipo == '0' || tipo == 0) voci[nome] = { dati, sz };
            }
            pos = dati + ((sz + 511) / 512) * 512;
        }
        return !voci.empty();
    }

    bool esiste(const string& n) const { return voci.count(n) > 0; }

    bool leggi(const string& n, vector<unsigned char>& buf) {
        auto it = voci.find(n);
        if (it == voci.end()) return false;
        buf.resize((size_t)it->second.size);
        if (seek64(f, it->second.off)) return false;
        return fread(buf.data(), 1, buf.size(), f) == buf.size();
    }

    string testo(const string& n) {
        vector<unsigned char> b;
        if (!leggi(n, b)) return string();
        return string(b.begin(), b.end());
    }

    ~Tar() { if (f) fclose(f); }
};

// ---------------------------------------------------------------- decodifica

struct Gop { int64_t off, size; };
struct Segmento { string av; vector<Gop> gop; };

// XOR con chiave a 4 byte ricavata dall'inizio del GOP (in chiaro 00 00 00 01)
static void decodifica_gop(unsigned char* p, size_t n) {
    if (n < 4) return;
    unsigned char k[8] = { p[0], p[1], p[2], (unsigned char)(p[3] ^ 1), p[0], p[1], p[2], (unsigned char)(p[3] ^ 1) };
    uint64_t k8; memcpy(&k8, k, 8);
    size_t i = 0;
    for (; i + 8 <= n; i += 8) { uint64_t v; memcpy(&v, p + i, 8); v ^= k8; memcpy(p + i, &v, 8); }
    for (; i < n; i++) p[i] ^= k[i & 3];
}

// ---------------------------------------------------------------- processo ffmpeg con stdin in pipe

struct Processo {
#ifdef _WIN32
    HANDLE hIn = nullptr; PROCESS_INFORMATION pi{};
    bool avvia(const std::wstring& cmd) {
        SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, TRUE };
        HANDLE rd, wr;
        if (!CreatePipe(&rd, &wr, &sa, 1 << 20)) return false;
        SetHandleInformation(wr, HANDLE_FLAG_INHERIT, 0);
        STARTUPINFOW si{}; si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = rd;
        si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
        si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
        std::wstring c = cmd;
        BOOL ok = CreateProcessW(nullptr, &c[0], nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi);
        CloseHandle(rd);
        if (!ok) { CloseHandle(wr); return false; }
        hIn = wr; return true;
    }
    bool scrivi(const void* d, size_t n) {
        const char* p = (const char*)d;
        while (n) {
            DWORD w = 0, blk = (DWORD)std::min<size_t>(n, 1 << 24);
            if (!WriteFile(hIn, p, blk, &w, nullptr)) return false;
            p += w; n -= w;
        }
        return true;
    }
    int chiudi() {
        if (hIn) { CloseHandle(hIn); hIn = nullptr; }
        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD rc = 1; GetExitCodeProcess(pi.hProcess, &rc);
        CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
        return (int)rc;
    }
#else
    FILE* p = nullptr;
    bool avvia(const string& cmd) { p = popen(cmd.c_str(), "w"); return p != nullptr; }
    bool scrivi(const void* d, size_t n) { return fwrite(d, 1, n, p) == n; }
    int chiudi() { int rc = pclose(p); return WIFEXITED(rc) ? WEXITSTATUS(rc) : 1; }
#endif
};

#ifdef _WIN32
using cmdstr = std::wstring;
static cmdstr C(const string& s) { return da_utf8(s).native(); }
static cmdstr Q(const fs::path& p) { return L"\"" + p.native() + L"\""; }
#else
using cmdstr = string;
static cmdstr C(const string& s) { return s; }
static cmdstr Q(const fs::path& p) {
    string r = "'"; for (char c : p.string()) { if (c == '\'') r += "'\\''"; else r += c; } return r + "'";
}
#endif


#ifdef _WIN32
static cmdstr QS(string v) { v.erase(std::remove(v.begin(), v.end(), '"'), v.end()); return L"\"" + C(v) + L"\""; }
#else
static cmdstr QS(const string& v) { string r = "'"; for (char c : v) { if (c == '\'') r += "'\\''"; else r += c; } return r + "'"; }
#endif

// Esegue un comando senza output e ritorna il codice di uscita
static int esegui_muto(const cmdstr& cmd) {
#ifdef _WIN32
    STARTUPINFOW si{}; si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    SetHandleInformation(nul, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    si.hStdInput = si.hStdOutput = si.hStdError = nul;
    PROCESS_INFORMATION pi{};
    std::wstring c = cmd;
    if (!CreateProcessW(nullptr, &c[0], nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) { CloseHandle(nul); return -1; }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD rc = 1; GetExitCodeProcess(pi.hProcess, &rc);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread); CloseHandle(nul);
    return (int)rc;
#else
    int rc = system((cmd + " >/dev/null 2>&1").c_str());
    return WIFEXITED(rc) ? WEXITSTATUS(rc) : 1;
#endif
}


// ---------------------------------------------------------------- data/ora e GPS

static void civile(int64_t z, int& y, int& m, int& d) {     // giorni da 1970-01-01 -> data
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    int64_t doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int64_t mp = (5 * doy + 2) / 153;
    d = (int)(doy - (153 * mp + 2) / 5 + 1);
    m = (int)(mp < 10 ? mp + 3 : mp - 9);
    y = (int)(yoe + era * 400 + (m <= 2));
}

static int64_t giorni(int y, int m, int d) {
    char b[40]; snprintf(b, sizeof(b), "%04d-%02d-%02dT00:00:00Z", y, m, d);
    return (int64_t)(ts_sec(b) / 86400.0);
}

// Ora italiana (CET/CEST: ultima domenica di marzo / ottobre alle 01:00 UTC)
static double ora_italia(double t) {
    int y, m, d; civile((int64_t)std::floor(t / 86400.0), y, m, d);
    auto ultima_dom = [&](int mese) {
        int64_t g = giorni(y, mese, 31);
        int dow = (int)(((g % 7) + 7 + 4) % 7);              // 0 = domenica
        return (g - dow) * 86400.0 + 3600.0;
    };
    bool estate = t >= ultima_dom(3) && t < ultima_dom(10);
    return t + (estate ? 7200.0 : 3600.0);
}

static string fmt_data(double t, bool locale = true) {      // "10/12/2026 16:10:55"
    if (locale) t = ora_italia(t);
    int64_t s = (int64_t)std::floor(t);
    int y, m, d; civile(s / 86400 - (s % 86400 < 0), y, m, d);
    int64_t r = ((s % 86400) + 86400) % 86400;
    char b[40]; snprintf(b, sizeof(b), "%02d/%02d/%04d %02d:%02d:%02d", d, m, y, (int)(r / 3600), (int)(r / 60 % 60), (int)(r % 60));
    return b;
}

static string fmt_srt(double t) {                          // "HH:MM:SS,mmm"
    if (t < 0) t = 0;
    int64_t ms = (int64_t)std::llround(t * 1000.0);
    char b[32]; snprintf(b, sizeof(b), "%02lld:%02lld:%02lld,%03lld",
        (long long)(ms / 3600000), (long long)(ms / 60000 % 60), (long long)(ms / 1000 % 60), (long long)(ms % 1000));
    return b;
}

struct PuntoGps { double t = 0, la = 0, lg = 0, al = 0, co = 0, sp = 0; };

// Legge la traccia dati IBIS/GPS (un punto al secondo, i doppioni vengono uniti)
static vector<PuntoGps> leggi_gps(Tar& t, const string& root, const string& tdat) {
    vector<PuntoGps> out;
    size_t p = 0;
    while ((p = tdat.find("DataTrackDBB\"", p)) != string::npos) {
        size_t e = tdat.find("</TrackDBB>", p);
        string blk = tdat.substr(p, e == string::npos ? string::npos : e - p);
        p += 13;
        if (blk.find("GPS_LA") == string::npos) continue;
        string dir = root + primo(blk, "trackDirectory") + "/";
        for (auto& n : blocchi(t.testo(dir + "Sequences.xml"), "filename")) {
            for (auto& g : blocchi(t.testo(dir + n + ".xml"), "GOPDBB")) {
                auto ts = blocchi(g, "dateTime");
                auto fr = blocchi(g, "FrameDBB");
                for (size_t i = 0; i < ts.size() && i < fr.size(); i++) {
                    PuntoGps q; q.t = ts_sec(ts[i]);
                    bool ha = false;
                    for (auto& it : blocchi(fr[i], "item")) {
                        string k = primo(primo(it, "key"), "string");
                        double v = atof(primo(primo(it, "value"), "string").c_str());
                        if (k == "GPS_LA") { q.la = v; ha = true; }
                        else if (k == "GPS_LG") q.lg = v;
                        else if (k == "GPS_AL") q.al = v;
                        else if (k == "GPS_CO") q.co = v;
                        else if (k == "GPS_SP") q.sp = v;
                    }
                    if (!ha) continue;
                    if (!out.empty() && q.t - out.back().t < 0.5) out.back() = q;
                    else out.push_back(q);
                }
            }
        }
    }
    std::sort(out.begin(), out.end(), [](const PuntoGps& a, const PuntoGps& b) { return a.t < b.t; });
    return out;
}

// Sottotitoli: data/ora italiana + GPS, una riga al secondo, tempi relativi al primo frame video
static bool scrivi_srt(const fs::path& f, double t0, double t1, const vector<PuntoGps>& gps) {
    FILE* o = apri(f, "wb");
    if (!o) return false;
    int n = 0;
    if (!gps.empty()) {
        for (size_t i = 0; i < gps.size(); i++) {
            double a = gps[i].t, b = i + 1 < gps.size() ? gps[i + 1].t : a + 1.0;
            if (b < t0 || a > t1) continue;
            if (b - a > 5) b = a + 1.0;
            fprintf(o, "%d\r\n%s --> %s\r\n%s\r\n%.6f, %.6f  -  %.0f km/h\r\n\r\n", ++n,
                fmt_srt(a - t0).c_str(), fmt_srt(b - t0).c_str(), fmt_data(a).c_str(), gps[i].la, gps[i].lg, gps[i].sp);
        }
    } else {
        for (double a = std::floor(t0); a < t1; a += 1.0)
            fprintf(o, "%d\r\n%s --> %s\r\n%s\r\n\r\n", ++n, fmt_srt(a - t0).c_str(), fmt_srt(a + 1 - t0).c_str(), fmt_data(a).c_str());
    }
    fclose(o);
    return n > 0;
}

// ---------------------------------------------------------------- opzioni

struct Opzioni {
    bool frame = false, orig = false, comp = true, png = false, hw = false;
    string preset = "faster";
    int crf = 30;
    fs::path ffmpeg;
};

// Parametri dell'encoder per il video compresso (leggero, compatibile con dispositivi lenti)
static string encoder_comp(const Opzioni& o, const fs::path& ff) {
    if (o.hw) {
        struct { const char* nome; const char* args; } hw[] = {
            { "h264_nvenc", "-c:v h264_nvenc -preset p5 -rc vbr -cq %d -b:v 0 -profile:v main -level:v 3.0 -g 48 -bf 2" },
            { "h264_qsv",   "-c:v h264_qsv -global_quality %d -profile:v main -level:v 3.0 -g 48 -bf 2" },
            { "h264_amf",   "-c:v h264_amf -rc cqp -qp_i %d -qp_p %d -qp_b %d -profile:v main -level:v 3.0 -g 48" },
        };
        for (auto& e : hw) {
            cmdstr t = Q(ff) + C(string(" -hide_banner -loglevel error -f lavfi -i color=s=320x240:d=0.2 -c:v ") + e.nome + " -f null -");
            if (esegui_muto(t) == 0) {
                char b[256]; snprintf(b, sizeof(b), e.args, o.crf, o.crf, o.crf + 2);
                logf("      Encoder hardware: %s\n", e.nome);
                return string(b) + " -pix_fmt yuv420p";
            }
        }
        logf("      Nessun encoder hardware disponibile, uso x264.\n");
    }
    char b[256];
    snprintf(b, sizeof(b), "-c:v libx264 -preset %s -crf %d -profile:v main -level:v 3.0 -pix_fmt yuv420p "
                           "-x264-params ref=2:bframes=2:keyint=48:min-keyint=12", o.preset.c_str(), o.crf);
    return b;
}

// ---------------------------------------------------------------- elaborazione di un .dba

static bool elabora(const fs::path& dba, const Opzioni& o) {
    logf("\n=== %s ===\n", a_utf8(dba.filename()).c_str());
    Tar t;
    if (!t.apri_tar(dba)) { logf("ERRORE: archivio non leggibile.\n"); return false; }

    // Radice del backup = cartella che contiene Tracks.dat
    string root;
    for (auto& v : t.voci) {
        const string& n = v.first;
        if (n == "Tracks.dat" || (n.size() > 11 && n.compare(n.size() - 11, 11, "/Tracks.dat") == 0)) {
            root = n.substr(0, n.size() - 10); break;
        }
    }

    // Tracce video
    vector<std::pair<string, string>> tracce;   // (nome, cartella)
    string tdat = t.testo(root + "Tracks.dat");
    size_t p = 0;
    while ((p = tdat.find("VideoTrackDBB\"", p)) != string::npos) {
        size_t e = tdat.find("</TrackDBB>", p);
        string blk = tdat.substr(p, e == string::npos ? string::npos : e - p);
        string dir = primo(blk, "trackDirectory");
        if (!dir.empty()) tracce.push_back({ primo(blk, "trackName"), dir });
        p += 14;
    }
    if (tracce.empty()) {                         // ripiego: cartelle con file .av
        std::map<string, int> dirs;
        for (auto& v : t.voci)
            if (v.first.size() > 3 && v.first.compare(v.first.size() - 3, 3, ".av") == 0) {
                string rel = v.first.substr(root.size());
                size_t s = rel.find('/');
                if (s != string::npos) dirs[rel.substr(0, s)] = 1;
            }
        for (auto& d : dirs) tracce.push_back({ d.first, d.first });
    }
    if (tracce.empty()) { logf("ERRORE: nessuna traccia video.\n"); return false; }

    vector<PuntoGps> gps = leggi_gps(t, root, tdat);
    string creato = primo(t.testo(root + "BackupInfo.dbx"), "Creation");
    if (!gps.empty()) logf("Traccia GPS: %zu punti\n", gps.size());

    fs::path out = dba.parent_path();
    string base = a_utf8(dba.stem());
    std::error_code ec;

    bool tutto_ok = true;
    for (auto& tr : tracce) {
        string nt = nome_sicuro(tr.first);
        string dir = root + tr.second + "/";
        logf("\n--- Traccia: %s\n", tr.first.c_str());

        // Ordine dei segmenti
        vector<string> nomi = blocchi(t.testo(dir + "Sequences.xml"), "filename");
        if (nomi.empty())
            for (auto& v : t.voci)
                if (v.first.rfind(dir, 0) == 0 && v.first.size() > 3 && v.first.compare(v.first.size() - 3, 3, ".av") == 0) {
                    string b = v.first.substr(dir.size());
                    nomi.push_back(b.substr(0, b.size() - 3));
                }

        // Indice GOP + timestamp (solo XML: veloce)
        vector<Segmento> seg;
        int64_t nframe = 0, byte_tot = 0;
        string tprimo, tultimo;
        for (auto& n : nomi) {
            if (!t.esiste(dir + n + ".av") || !t.esiste(dir + n + ".xml")) continue;
            Segmento s; s.av = dir + n + ".av";
            for (auto& g : blocchi(t.testo(dir + n + ".xml"), "GOPDBB")) {
                Gop q{ atoll(primo(g, "avDataOffset").c_str()), atoll(primo(g, "size").c_str()) };
                s.gop.push_back(q); byte_tot += q.size;
                auto ts = blocchi(g, "dateTime");
                nframe += (int64_t)ts.size();
                if (!ts.empty()) { if (tprimo.empty()) tprimo = ts.front(); tultimo = ts.back(); }
            }
            seg.push_back(std::move(s));
        }
        if (seg.empty()) { logf("ERRORE: nessun segmento video.\n"); tutto_ok = false; continue; }

        double fps = 12.0;
        double dur = ts_sec(tultimo) - ts_sec(tprimo);
        if (nframe > 1 && dur > 0) fps = (nframe - 1) / dur;
        char fpsTxt[32]; snprintf(fpsTxt, sizeof(fpsTxt), "%.3f", fps);
        logf("      Segmenti: %zu  Frame: %lld  FPS: %s\n      Da %s a %s\n",
             seg.size(), (long long)nframe, fpsTxt, tprimo.c_str(), tultimo.c_str());

        // Comando ffmpeg unico: una sola decodifica, tre uscite
        // Una sola traccia: <nome dba>.mp4 ; piu' tracce: <nome dba> - <traccia>.mp4
        string pref = tracce.size() == 1 ? base : base + " - " + nt;
        fs::path mp4c = out / da_utf8(pref + ".mp4");
        fs::path mp4o = out / da_utf8(pref + "_originale.mp4");
        fs::path fdir = out / da_utf8(pref + "_frame");

        // Metadati MP4: data di ripresa, descrizione e posizione
        double t0 = ts_sec(tprimo), t1 = ts_sec(tultimo);
        fs::path srt = out / da_utf8(pref + ".tmp.srt");
        bool sub = scrivi_srt(srt, t0, t1, gps);
        cmdstr meta;
        {
            string titolo = tr.first + " - " + fmt_data(t0);
            char info[1024];
            snprintf(info, sizeof(info),
                "Registrazione dal %s al %s (ora italiana) - UTC %s / %s - %lld frame a %s fps - Backup %s creato %s",
                fmt_data(t0).c_str(), fmt_data(t1).c_str(), tprimo.c_str(), tultimo.c_str(),
                (long long)nframe, fpsTxt, a_utf8(dba.filename()).c_str(), creato.c_str());
            string desc = info;
            if (!gps.empty()) {
                char g[256];
                snprintf(g, sizeof(g), " - GPS inizio %.6f, %.6f - fine %.6f, %.6f",
                         gps.front().la, gps.front().lg, gps.back().la, gps.back().lg);
                desc += g;
            }
            char giorno[16]; { int y, m, d; civile((int64_t)std::floor(ora_italia(t0) / 86400.0), y, m, d); snprintf(giorno, sizeof(giorno), "%04d-%02d-%02d", y, m, d); }
            meta = C(" -metadata creation_time=") + QS(tprimo)
                 + C(" -metadata title=") + QS(titolo)
                 + C(" -metadata date=") + QS(giorno)
                 + C(" -metadata comment=") + QS(desc)
                 + C(" -metadata description=") + QS(desc)
                 + C(" -metadata:s:v:0 creation_time=") + QS(tprimo);
            if (!gps.empty()) {
                char loc[64]; snprintf(loc, sizeof(loc), "%+010.6f%+011.6f/", gps.front().la, gps.front().lg);
                meta += C(" -metadata location=") + QS(loc) + C(" -metadata location-eng=") + QS(loc);
            }
            if (sub) meta += C(" -c:s mov_text -metadata:s:s:0 language=ita -metadata:s:s:0 handler_name=") + QS("Data, ora e GPS")
                           + C(" -disposition:s:0 0");
        }
        cmdstr mapsub = sub ? C(" -map 1:s") : cmdstr();

        cmdstr cmd = Q(o.ffmpeg) + C(string(" -hide_banner -loglevel error -stats -fflags +genpts -f h264 -r ") + fpsTxt + " -i pipe:0");
        if (sub) cmd += C(" -i ") + Q(srt);
        if (o.orig) cmd += C(" -map 0:v") + mapsub + C(" -c:v copy") + meta + C(" -movflags +faststart -y ") + Q(mp4o);
        if (o.comp) cmd += C(" -map 0:v") + mapsub + C(" " + encoder_comp(o, o.ffmpeg)) + meta + C(" -an -movflags +faststart -y ") + Q(mp4c);
        if (o.frame) {
            fs::create_directories(fdir, ec);
            if (o.png) cmd += C(" -map 0:v -y ") + Q(fdir / "frame_%06d.png");
            else       cmd += C(" -map 0:v -q:v 2 -y ") + Q(fdir / "frame_%06d.jpg");
        }
        if (!o.orig && !o.comp && !o.frame) { logf("Niente da fare.\n"); continue; }

        Processo pr;
        if (!pr.avvia(cmd)) { fs::remove(srt, ec); logf("ERRORE: impossibile avviare ffmpeg.\n"); return false; }

        // Decodifica e invio in streaming
        vector<unsigned char> buf;
        bool ok = true;
        for (size_t i = 0; i < seg.size() && ok; i++) {
            if (!t.leggi(seg[i].av, buf)) { logf("\nATTENZIONE: segmento %s illeggibile, saltato.\n", seg[i].av.c_str()); continue; }
            for (auto& g : seg[i].gop) {
                if (g.off < 0 || g.off >= (int64_t)buf.size()) continue;
                size_t n = (size_t)std::min<int64_t>(g.size, (int64_t)buf.size() - g.off);
                decodifica_gop(buf.data() + g.off, n);
                if (!pr.scrivi(buf.data() + g.off, n)) { ok = false; break; }
            }
        }
        int rc = pr.chiudi();
        fs::remove(srt, ec);
        logf("\n");
        if (!ok || rc != 0) {
            logf("ERRORE: ffmpeg ha terminato con codice %d.\n", rc);
            // pulizia degli output incompleti
            if (o.comp) fs::remove(mp4c, ec);
            if (o.orig) fs::remove(mp4o, ec);
            if (o.frame) fs::remove_all(fdir, ec);
            tutto_ok = false; continue;
        }

        if (o.orig)  logf("      OK -> %s\n", a_utf8(mp4o).c_str());
        if (o.comp)  logf("      OK -> %s\n", a_utf8(mp4c).c_str());
        if (o.frame) logf("      OK -> %s\n", a_utf8(fdir).c_str());
    }
    return tutto_ok;
}

// ---------------------------------------------------------------- main

static fs::path cartella_exe(const char* argv0) {
#ifdef _WIN32
    (void)argv0;
    wchar_t b[MAX_PATH * 4]; DWORD n = GetModuleFileNameW(nullptr, b, MAX_PATH * 4);
    return fs::path(std::wstring(b, n)).parent_path();
#else
    std::error_code ec; auto p = fs::canonical("/proc/self/exe", ec);
    return ec ? fs::absolute(argv0).parent_path() : p.parent_path();
#endif
}

static fs::path trova_ffmpeg(const fs::path& dir) {
#ifdef _WIN32
    if (fs::exists(dir / "ffmpeg.exe")) return dir / "ffmpeg.exe";
    wchar_t b[MAX_PATH * 4];
    DWORD n = SearchPathW(nullptr, L"ffmpeg.exe", nullptr, MAX_PATH * 4, b, nullptr);
    if (n) return fs::path(std::wstring(b, n));
#else
    if (fs::exists(dir / "ffmpeg")) return dir / "ffmpeg";
    for (const char* c : { "/opt/homebrew/bin/ffmpeg", "/usr/local/bin/ffmpeg", "/usr/bin/ffmpeg" }) if (fs::exists(c)) return c;
#endif
    return fs::path();
}

static int programma(vector<string> args, const char* argv0) {
    Opzioni o;
    vector<fs::path> file;
    fs::path dir = cartella_exe(argv0);

    for (size_t i = 0; i < args.size(); i++) {
        const string& a = args[i];
        if (a == "--frame") o.frame = true;
        else if (a == "--orig") o.orig = true;
        else if (a == "--png") o.png = true;
        else if (a == "--hw") o.hw = true;
        else if (a == "--preset" && i + 1 < args.size()) o.preset = args[++i];
        else if (a == "--crf" && i + 1 < args.size()) o.crf = atoi(args[++i].c_str());
        else if (a == "--ffmpeg" && i + 1 < args.size()) o.ffmpeg = da_utf8(args[++i]);
        else if (a == "-h" || a == "--help") {
            logf("Uso: dba2mp4 [--orig] [--frame] [--png] [--hw] [--preset faster] [--crf 30] [--ffmpeg path] file.dba ...\n");
            return 0;
        }
        else file.push_back(da_utf8(a));
    }

    if (o.ffmpeg.empty()) o.ffmpeg = trova_ffmpeg(dir);
    if (o.ffmpeg.empty()) { logf("ERRORE: ffmpeg non trovato. Mettilo nel PATH o copia ffmpeg.exe accanto a dba2mp4.exe.\n"); return 2; }

    if (file.empty()) {
        std::error_code ec;
        for (auto& e : fs::directory_iterator(dir, ec)) {
            string ext = a_utf8(e.path().extension());
            std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
            if (e.is_regular_file() && ext == ".dba") file.push_back(e.path());
        }
        std::sort(file.begin(), file.end());
    }
    if (file.empty()) { logf("Nessun file .dba: trascinalo su dba2mp4.exe o mettilo nella stessa cartella.\n"); return 1; }

    int err = 0;
    for (auto& f : file) if (!elabora(fs::absolute(f), o)) err++;
    logf(err ? "\nCompletato con %d errori.\n" : "\nCompletato.\n", err);
    return err ? 1 : 0;
}

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    vector<string> args;
    for (int i = 1; i < argc; i++) args.push_back(a_utf8(fs::path(argv[i])));
    int rc = programma(args, "");
    DWORD pl[4];
    if (GetConsoleProcessList(pl, 4) <= 1) {     // avviato con doppio clic / trascinamento
        logf("\nPremi Invio per chiudere...");
        getchar();
    }
    return rc;
}
#else
int main(int argc, char** argv) {
    vector<string> args(argv + 1, argv + argc);
    return programma(args, argv[0]);
}
#endif
