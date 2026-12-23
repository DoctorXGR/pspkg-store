// pspkg console service (pspkgd)
//
// Everything runs on the console: catalogue + covers from the pspkg catalogue
// (bundled catalog.jsonl), and the pspkg download chain driven with the in-app
// PS5 browser dialog plus browser-memory capture (Orbit Store / BlackBox
// style):
//
//   1. download page  -> dialog -> Turnstile passes -> capture the
//                        download.php?game_id=&edition_id=&link_id= links
//   2. download.php   -> plain HTTP with the browser's cookies + CSRF token
//                        (wait out the page's 5 s countdown, POST resolve)
//   3. link-vault.org -> dialog -> capture the mirror host pages
//   4. host page      -> filekeeper: plain HTTP; buzzheavier: plain HTTP with
//                        the dialog's cookies (hx-get -> HX-Redirect);
//                        vikingfile/datanodes/akirabox/gofile: dialog ->
//                        capture the generated direct URL (16-byte probe)
//                        (mirrors are tried in order until one resolves)
//   5. download the file to /data/pspkgstore/downloads with Range resume
//   6. install handoff: .pkg directly, archives (.7z/.rar/.zip) unpacked with
//                        libarchive first -> PS5Upload installer daemon
//                        (ps5upload-installer.elf on :9115, sent through the
//                        console ELF loader on :9021 when it is not running)
//
// Also: POST /api/catalog/refresh re-reads the pspkg games-list pages on the
// console (dialog clears Cloudflare, then libcurl with the browser's cookies),
// repairs slug-ish titles and adds new games to catalog.jsonl.
//
// Talks to the SDL app over loopback on port 34280.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "svc.h"
#include "vendor/cjson/cJSON.h"
#include "ca.h"
#include <curl/curl.h>
#include <archive.h>
#include <archive_entry.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>

#define SVC_VERSION "0.5.0"
#define PSPKG_BASE "https://pspkg.com"
#define INSTALLER_ELF_APP "/app0/installer.elf"
#define INSTALLER_ELF_1 "/data/homebrew/PPSA99423/installer.elf"
#define INSTALLER_ELF_2 DATA_ROOT "/installer.elf"
#define EXTRACT_DIR DATA_ROOT "/extract"
#define INSTALLER_PORT 9115
#define LOADER_PORT 9021
/* gofile.io web client constants (what the site's own JS sends) */
#define GOFILE_WEB_TOKEN "8ae53bfd1b4c4812d7448a658027828cbde74bce298288504b26b06d262582e7"
#define UA_DEFAULT "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/140.0.0.0 Safari/537.36"
#define ACCEPT_HDR "Accept: text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8"
#define ACCEPT_LANG_HDR "Accept-Language: en-US,en;q=0.9"
#define MAX_GAMES 12000

/* ------------------------------------------------------------------ util */

static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;
#define LOG_ROTATE_BYTES (2LL * 1024 * 1024)

long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void slog(const char* fmt, ...) {
    char msg[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&g_log_lock);
    {
        struct stat lst;
        if (stat(LOG_FILE, &lst) == 0 && (long long)lst.st_size >= LOG_ROTATE_BYTES) rename(LOG_FILE, LOG_FILE ".1");
    }
    FILE* f = fopen(LOG_FILE, "a");
    if (f) {
        time_t t = time(NULL);
        struct tm* tm = localtime(&t);
        if (tm) fprintf(f, "[%02d:%02d:%02d] ", tm->tm_hour, tm->tm_min, tm->tm_sec);
        fprintf(f, "%s\n", msg);
        fclose(f);
    }
    pthread_mutex_unlock(&g_log_lock);
}

void mkdir_p(const char* path) {
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            mkdir(tmp, 0777);
            *p = '/';
        }
    }
    mkdir(tmp, 0777);
}

int ends_ci(const char* s, const char* suf) {
    if (!s || !suf) return 0;
    size_t ls = strlen(s), lf = strlen(suf);
    if (ls < lf) return 0;
    return strcasecmp(s + ls - lf, suf) == 0;
}

int contains_ci(const char* hay, const char* needle) {
    if (!hay || !needle) return 0;
    size_t nl = strlen(needle);
    if (!nl) return 1;
    for (const char* p = hay; *p; p++)
        if (!strncasecmp(p, needle, nl)) return 1;
    return 0;
}

static int is_hex(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
static int hexv(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return c - 'A' + 10;
}

void url_decode(const char* in, char* out, size_t cap) {
    size_t n = 0;
    for (const char* p = in ? in : ""; *p && n + 1 < cap; p++) {
        if (*p == '%' && is_hex(p[1]) && is_hex(p[2])) {
            out[n++] = (char)(hexv(p[1]) * 16 + hexv(p[2]));
            p += 2;
        } else if (*p == '+') {
            out[n++] = ' ';
        } else {
            out[n++] = *p;
        }
    }
    out[n] = 0;
}

void url_encode(const char* in, char* out, size_t cap) {
    size_t n = 0;
    for (const unsigned char* p = (const unsigned char*)(in ? in : ""); *p && n + 4 < cap; p++) {
        unsigned char c = *p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
            c == '.' || c == '~')
            out[n++] = (char)c;
        else
            n += (size_t)snprintf(out + n, cap - n, "%%%02X", c);
    }
    out[n] = 0;
}

void safe_filename(const char* in, char* out, size_t cap) {
    const char* base = in ? in : "";
    const char* s1 = strrchr(base, '/');
    if (s1) base = s1 + 1;
    const char* s2 = strrchr(base, '\\');
    if (s2) base = s2 + 1;
    size_t n = 0;
    for (const unsigned char* p = (const unsigned char*)base; *p && n + 1 < cap && n < 200; p++) {
        unsigned char c = *p;
        if (c < 32 || c == '<' || c == '>' || c == ':' || c == '"' || c == '/' || c == '\\' || c == '|' || c == '?' ||
            c == '*')
            c = '_';
        out[n++] = (char)c;
    }
    out[n] = 0;
    while (n > 0 && (out[n - 1] == ' ' || out[n - 1] == '.')) out[--n] = 0;
    if (!out[0]) snprintf(out, cap, "file.bin");
}

void json_escape(const char* in, char* out, size_t cap) {
    size_t n = 0;
    for (const unsigned char* p = (const unsigned char*)(in ? in : ""); *p && n + 8 < cap; p++) {
        unsigned char c = *p;
        if (c == '"' || c == '\\') { out[n++] = '\\'; out[n++] = (char)c; }
        else if (c == '\n') { out[n++] = '\\'; out[n++] = 'n'; }
        else if (c == '\r') { out[n++] = '\\'; out[n++] = 'r'; }
        else if (c == '\t') { out[n++] = '\\'; out[n++] = 't'; }
        else if (c < 0x20) n += (size_t)snprintf(out + n, cap - n, "\\u%04x", c);
        else out[n++] = (char)c;
    }
    out[n] = 0;
}

/* ------------------------------------------------------------------ http client (libcurl) */

typedef struct {
    char* data;
    size_t len;
    size_t cap;
    size_t max;
} membuf_t;

static size_t mem_write(char* d, size_t a, size_t b, void* u) {
    membuf_t* m = (membuf_t*)u;
    size_t n = a * b;
    if (m->len + n + 1 > m->max) return 0;
    if (m->len + n + 1 > m->cap) {
        size_t nc = m->cap ? m->cap * 2 : 16384;
        while (nc < m->len + n + 1) nc *= 2;
        if (nc > m->max) nc = m->max;
        char* nd = realloc(m->data, nc);
        if (!nd) return 0;
        m->data = nd;
        m->cap = nc;
    }
    memcpy(m->data + m->len, d, n);
    m->len += n;
    m->data[m->len] = 0;
    return n;
}

static void membuf_init(membuf_t* m, size_t max) {
    memset(m, 0, sizeof *m);
    m->max = max ? max : 4 * 1024 * 1024;
    m->cap = 8192;
    m->data = malloc(m->cap);
    if (m->data) m->data[0] = 0;
}

static void membuf_reset(membuf_t* m) {
    m->len = 0;
    if (m->data) m->data[0] = 0;
}

static const char* browser_ua_or_default(void) {
    const char* ua = capture_browser_ua();
    return ua && ua[0] ? ua : UA_DEFAULT;
}

static void curl_common(CURL* c, int timeout) {
    struct curl_blob blob = {(void*)orbit_ca_pem, orbit_ca_pem_len, CURL_BLOB_COPY};
    curl_easy_setopt(c, CURLOPT_CAINFO_BLOB, &blob);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(c, CURLOPT_USERAGENT, browser_ua_or_default());
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, (long)timeout);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 6L);
}

static CURL* curl_new(void) { return curl_easy_init(); }
static void curl_dispose(CURL* c) {
    if (c) curl_easy_cleanup(c);
}

/* ---- DNS-over-HTTPS pinning ----
   The console's resolver does not resolve some hosts (pspkg.com / img.pspkg.com
   included - the ISP DNS answers nothing for them). When getaddrinfo fails we
   ask a DoH endpoint for the real A records and pin libcurl to them with
   CURLOPT_RESOLVE; certificate verification stays on. */
static int dl_url_host(const char* url, char* out, size_t cap) {
    out[0] = 0;
    const char* p = strstr(url, "://");
    if (!p) return 0;
    p += 3;
    size_t n = 0;
    while (p[n] && p[n] != '/' && p[n] != ':' && p[n] != '?' && p[n] != '#' && n + 1 < cap) {
        out[n] = p[n];
        n++;
    }
    out[n] = 0;
    return n > 0;
}

static int doh_lookup_a(const char* host, char ips[][48], int max_ips) {
    static const char* const eps[] = {
        "https://cloudflare-dns.com/dns-query?name=%s&type=A",
        "https://dns.google/resolve?name=%s&type=A",
        "https://1.1.1.1/dns-query?name=%s&type=A",
        NULL};
    int found = 0;
    for (int e = 0; eps[e] && found == 0; e++) {
        char url[400];
        snprintf(url, sizeof url, eps[e], host);
        CURL* c = curl_new();
        if (!c) break;
        curl_common(c, 10);
        curl_easy_setopt(c, CURLOPT_URL, url);
        struct curl_slist* hdr = NULL;
        hdr = curl_slist_append(hdr, "Accept: application/dns-json");
        curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
        membuf_t m;
        membuf_init(&m, 65536);
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, mem_write);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, &m);
        CURLcode rc = curl_easy_perform(c);
        long st = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &st);
        curl_slist_free_all(hdr);
        curl_dispose(c);
        slog("doh: %s for %s -> rc=%d (%s) st=%ld found=%d", eps[e][8] == '1' ? "1.1.1.1" : (strstr(eps[e], "google") ? "google" : "cloudflare"), host,
             (int)rc, curl_easy_strerror(rc), st, found);
        if (rc == CURLE_OK && st == 200 && m.data) {
            cJSON* root = cJSON_Parse(m.data);
            if (root) {
                cJSON* ans = cJSON_GetObjectItem(root, "Answer");
                if (cJSON_IsArray(ans)) {
                    cJSON* it = NULL;
                    cJSON_ArrayForEach(it, ans) {
                        cJSON* type = cJSON_GetObjectItem(it, "type");
                        cJSON* data = cJSON_GetObjectItem(it, "data");
                        if (!type || !cJSON_IsNumber(type) || type->valueint != 1) continue;
                        if (!data || !cJSON_IsString(data) || !data->valuestring) continue;
                        struct in_addr a;
                        if (inet_pton(AF_INET, data->valuestring, &a) != 1) continue;
                        int dup = 0;
                        for (int k = 0; k < found; k++)
                            if (!strcmp(ips[k], data->valuestring)) dup = 1;
                        if (!dup && found < max_ips) snprintf(ips[found++], 48, "%s", data->valuestring);
                    }
                }
                cJSON_Delete(root);
            }
        }
        free(m.data);
    }
    return found;
}

struct curl_slist* pkg_doh_pin(const char* url, int* out_n) {
    if (out_n) *out_n = 0;
    char host[128] = {0};
    if (!dl_url_host(url, host, sizeof host)) return NULL;
    char ips[8][48];
    int n = doh_lookup_a(host, ips, 8);
    if (n <= 0) return NULL;
    int port = !strncasecmp(url, "https://", 8) ? 443 : 80;
    struct curl_slist* list = NULL;
    for (int i = 0; i < n; i++) {
        char rule[200];
        snprintf(rule, sizeof rule, "%s:%d:%s", host, port, ips[i]);
        list = curl_slist_append(list, rule);
    }
    if (out_n) *out_n = n;
    return list;
}

/* ------------------------------------------------------------------ catalogue */

typedef struct {
    int editionId;
    char label[156];
    char tid[12];
    char fmt[12];
    char ver[24];
    char region[12];
} edition_t;

typedef struct {
    int uid, id, ps4;
    char slug[96];
    char title[200];
    char cover[300];
    char date[16];
    long long ts;
    char fmt[16];
    char tid[12];
    char size[20];
    char hosts[48]; /* supported host labels known for this game: akirabox,datanodes,vikingfile */
    char dev[80], pub[80], genres[120];
    double rating;
    int downloads;
    char desc[720];
    int nopts;
    edition_t opts[12];
} game_t;

static game_t* g_games;
static int g_ngames;
static char* g_cat_raw; /* the loaded file, for query parsing */

static const char* const CAT_GENRES[] = {"Action", "Adventure", "Shooter", "Simulation", "Sports",
                                         "Role-playing (RPG)", "RPG", "Puzzle", "Racing", "Strategy",
                                         "Horror", "Fighting", "Compilation", "Special edition", NULL};

static void load_catalog(void) {
    if (!g_games) g_games = calloc(MAX_GAMES, sizeof(game_t));
    if (!g_games) { slog("catalogue: out of memory"); return; }
    const char* paths[3] = {CATALOG_FILE, APP0_CATALOG, HOMEBREW_CATALOG};
    const char* path = NULL;
    FILE* f = NULL;
    for (int i = 0; i < 3 && !f; i++) {
        path = paths[i];
        f = fopen(path, "r");
    }
    if (!f) {
        slog("catalogue: no catalog.jsonl in " CATALOG_FILE ", " APP0_CATALOG " or " HOMEBREW_CATALOG);
        return;
    }
    static char line[8192];
    while (fgets(line, sizeof line, f) && g_ngames < MAX_GAMES) {
        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (n < 10) continue;
        cJSON* o = cJSON_Parse(line);
        if (!o) continue;
        cJSON* it = cJSON_GetObjectItem(o, "id");
        cJSON* jt = cJSON_GetObjectItem(o, "t");
        if (!cJSON_IsNumber(it) || !cJSON_IsString(jt) || !jt->valuestring[0]) { cJSON_Delete(o); continue; }
        game_t* g = &g_games[g_ngames];
        memset(g, 0, sizeof *g);
        g->id = it->valueint;
        cJSON* jp = cJSON_GetObjectItem(o, "p");
        g->ps4 = cJSON_IsNumber(jp) ? jp->valueint : 0;
        g->uid = g->ps4 ? 10000000 + g->id : g->id;
        cJSON* x;
        if ((x = cJSON_GetObjectItem(o, "s")) && cJSON_IsString(x)) snprintf(g->slug, sizeof g->slug, "%s", x->valuestring);
        snprintf(g->title, sizeof g->title, "%s", jt->valuestring);
        if ((x = cJSON_GetObjectItem(o, "c")) && cJSON_IsString(x)) snprintf(g->cover, sizeof g->cover, "%s", x->valuestring);
        if ((x = cJSON_GetObjectItem(o, "d")) && cJSON_IsString(x)) snprintf(g->date, sizeof g->date, "%.10s", x->valuestring);
        if ((x = cJSON_GetObjectItem(o, "ts")) && cJSON_IsNumber(x)) g->ts = (long long)x->valuedouble;
        if ((x = cJSON_GetObjectItem(o, "f")) && cJSON_IsString(x)) snprintf(g->fmt, sizeof g->fmt, "%s", x->valuestring);
        if ((x = cJSON_GetObjectItem(o, "tid")) && cJSON_IsString(x)) snprintf(g->tid, sizeof g->tid, "%s", x->valuestring);
        if ((x = cJSON_GetObjectItem(o, "sz")) && cJSON_IsString(x)) snprintf(g->size, sizeof g->size, "%s", x->valuestring);
        if ((x = cJSON_GetObjectItem(o, "h")) && cJSON_IsString(x)) snprintf(g->hosts, sizeof g->hosts, "%s", x->valuestring);
        if ((x = cJSON_GetObjectItem(o, "dev")) && cJSON_IsString(x)) snprintf(g->dev, sizeof g->dev, "%s", x->valuestring);
        if ((x = cJSON_GetObjectItem(o, "pub")) && cJSON_IsString(x)) snprintf(g->pub, sizeof g->pub, "%s", x->valuestring);
        if ((x = cJSON_GetObjectItem(o, "g")) && cJSON_IsString(x)) snprintf(g->genres, sizeof g->genres, "%s", x->valuestring);
        if ((x = cJSON_GetObjectItem(o, "r")) && cJSON_IsNumber(x)) g->rating = x->valuedouble;
        if ((x = cJSON_GetObjectItem(o, "dl")) && cJSON_IsNumber(x)) g->downloads = x->valueint;
        if ((x = cJSON_GetObjectItem(o, "desc")) && cJSON_IsString(x)) snprintf(g->desc, sizeof g->desc, "%s", x->valuestring);
        cJSON* es = cJSON_GetObjectItem(o, "e");
        if (cJSON_IsArray(es)) {
            cJSON* e = NULL;
            cJSON_ArrayForEach(e, es) {
                if (g->nopts >= 12) break;
                edition_t* ed = &g->opts[g->nopts];
                memset(ed, 0, sizeof *ed);
                cJSON* k;
                if ((k = cJSON_GetObjectItem(e, "i")) && cJSON_IsNumber(k)) ed->editionId = k->valueint;
                if ((k = cJSON_GetObjectItem(e, "l")) && cJSON_IsString(k)) snprintf(ed->label, sizeof ed->label, "%s", k->valuestring);
                if ((k = cJSON_GetObjectItem(e, "tid")) && cJSON_IsString(k)) snprintf(ed->tid, sizeof ed->tid, "%s", k->valuestring);
                if ((k = cJSON_GetObjectItem(e, "f")) && cJSON_IsString(k)) snprintf(ed->fmt, sizeof ed->fmt, "%s", k->valuestring);
                if ((k = cJSON_GetObjectItem(e, "v")) && cJSON_IsString(k)) snprintf(ed->ver, sizeof ed->ver, "%s", k->valuestring);
                if ((k = cJSON_GetObjectItem(e, "r")) && cJSON_IsString(k)) snprintf(ed->region, sizeof ed->region, "%s", k->valuestring);
                g->nopts++;
            }
        }
        g_ngames++;
        cJSON_Delete(o);
    }
    fclose(f);
    slog("catalogue: loaded %d games from %s", g_ngames, path);
}

static game_t* find_uid(int uid) {
    if (!g_games) return NULL;
    for (int i = 0; i < g_ngames; i++)
        if (g_games[i].uid == uid) return &g_games[i];
    return NULL;
}

/* ------------------------------------------------------------------ jobs */

enum { JS_NONE = 0, JS_BROWSER = 1, JS_DOWNLOADING = 3, JS_EXTRACTING = 4, JS_DONE = 5, JS_FAILED = 6, JS_CANCELLED = 7,
       JS_PAUSED = 8, JS_INSTALLING = 9 };

typedef struct {
    int used;
    int id;
    int wp_id;
    char title[200];
    char option_url[2400];
    char edition[24];   /* wanted edition id (from the option's filename) */
    char host[40];
    char mirror[40];    /* mirror host label once the direct link is resolved */
    char fmt[24];       /* game format from the catalogue (FPKG / PKG / ...) */
    char kind[12];
    char browser_url[1200];
    int browser_nonce;
    char direct_url[2048];
    char expected_filename[260];
    volatile int state;
    volatile int dialog_opened;
    volatile long long got;
    volatile long long total;
    volatile int cancel;
    volatile int paused;
    char message[256];
    char error[256];
    char saved_name[260];
    long long started_ms;
    pthread_t thread;
    int thread_started;
    int thread_running;
} job_t;

#define MAX_JOBS 12
static job_t g_jobs[MAX_JOBS];
static pthread_mutex_t g_jobs_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_job_seq = 0;
static pthread_mutex_t g_pipeline_lock = PTHREAD_MUTEX_INITIALIZER;
/* catalogue refresh state (read by /api/status) + lock guarding g_games */
static volatile int g_crawl_running = 0, g_crawl_page = 0, g_crawl_pages = 0, g_crawl_total = 0, g_crawl_job_id = 0;
static char g_crawl_err[200] = "";
static pthread_mutex_t g_cat_lock = PTHREAD_MUTEX_INITIALIZER;

static job_t* job_by_id_locked(int id) {
    for (int i = 0; i < MAX_JOBS; i++)
        if (g_jobs[i].used && g_jobs[i].id == id) return &g_jobs[i];
    return NULL;
}

static void job_set_message(job_t* j, const char* msg) {
    pthread_mutex_lock(&g_jobs_lock);
    snprintf(j->message, sizeof j->message, "%s", msg);
    pthread_mutex_unlock(&g_jobs_lock);
}

static void job_enter_downloading_locked(job_t* j) {
    if (j->paused) {
        j->state = JS_PAUSED;
        snprintf(j->message, sizeof j->message, "Paused");
    } else {
        j->state = JS_DOWNLOADING;
        snprintf(j->message, sizeof j->message, "Downloading...");
    }
}

static void job_wait_if_paused(job_t* j) {
    if (!j->paused || j->cancel) return;
    pthread_mutex_lock(&g_jobs_lock);
    if (j->state == JS_DOWNLOADING) {
        j->state = JS_PAUSED;
        snprintf(j->message, sizeof j->message, "Paused");
    }
    pthread_mutex_unlock(&g_jobs_lock);
    while (j->paused && !j->cancel) usleep(120000);
    if (!j->cancel) {
        pthread_mutex_lock(&g_jobs_lock);
        if (j->state == JS_PAUSED) {
            j->state = JS_DOWNLOADING;
            snprintf(j->message, sizeof j->message, "Downloading...");
        }
        pthread_mutex_unlock(&g_jobs_lock);
    }
}

static void job_fail(job_t* j, const char* err) {
    pthread_mutex_lock(&g_jobs_lock);
    snprintf(j->error, sizeof j->error, "%s", err ? err : "failed");
    j->state = j->cancel ? JS_CANCELLED : JS_FAILED;
    snprintf(j->message, sizeof j->message, "%s", j->cancel ? "Cancelled" : "Failed");
    j->browser_url[0] = 0;
    pthread_mutex_unlock(&g_jobs_lock);
    slog("job %d: failed: %s", j->id, err ? err : "");
}

/* A browser stage: the app opens the WebBrowserDialog on browser_url whenever
   browser_nonce changes and the job state is "browser". */
static void job_browser_stage(job_t* j, const char* url, const char* msg) {
    pthread_mutex_lock(&g_jobs_lock);
    j->state = JS_BROWSER;
    snprintf(j->browser_url, sizeof j->browser_url, "%s", url ? url : "");
    j->browser_nonce++;
    snprintf(j->message, sizeof j->message, "%s", msg ? msg : "Waiting for the browser...");
    j->dialog_opened = 0;
    pthread_mutex_unlock(&g_jobs_lock);
    slog("job %d: browser stage #%d %s", j->id, j->browser_nonce, url ? url : "");
}

/* Between browser stages: not "browser" any more, so the app closes the dialog;
   the worker keeps the job alive. */
static void job_phase(job_t* j, const char* msg) {
    pthread_mutex_lock(&g_jobs_lock);
    if (j->state == JS_BROWSER || j->state == JS_NONE) {
        j->state = JS_NONE;
        j->browser_url[0] = 0;
    }
    snprintf(j->message, sizeof j->message, "%s", msg ? msg : "");
    pthread_mutex_unlock(&g_jobs_lock);
}

/* ------------------------------------------------------------------ download (libcurl, resume) */

typedef struct {
    int fd;
    job_t* job;
    long long base;
    long long written;
    long long total;
    int truncate_on_200;
    int restarted;
    int write_errno;
    long long range_start;
    int range_start_known;
    int range_mismatch;
    char disposition[512];
    char ctype[128];
    long status;
} dl_t;

static size_t dl_header(char* data, size_t size, size_t n, void* ud) {
    dl_t* d = (dl_t*)ud;
    size_t len = size * n;
    char line[1024];
    size_t take = len < sizeof line - 1 ? len : sizeof line - 1;
    memcpy(line, data, take);
    line[take] = 0;
    if (!strncmp(line, "HTTP/", 5)) {
        char* sp = strchr(line, ' ');
        d->status = sp ? atol(sp + 1) : 0;
        if (d->status == 200 && d->base > 0 && !d->restarted) d->truncate_on_200 = 1;
        return len;
    }
    char* colon = strchr(line, ':');
    if (colon) {
        *colon = 0;
        char* val = colon + 1;
        while (*val == ' ' || *val == '\t') val++;
        char* end = val + strlen(val);
        while (end > val && (end[-1] == '\r' || end[-1] == '\n' || end[-1] == ' ' || end[-1] == '\t')) *--end = 0;
        if (!strcasecmp(line, "Content-Disposition")) snprintf(d->disposition, sizeof d->disposition, "%s", val);
        else if (!strcasecmp(line, "Content-Type")) snprintf(d->ctype, sizeof d->ctype, "%s", val);
        else if (!strcasecmp(line, "Content-Range")) {
            const char* slash = strrchr(val, '/');
            if (slash && slash[1] && slash[1] != '*') {
                long long t = atoll(slash + 1);
                if (t > 0) { d->total = t; d->job->total = t; }
            }
            if (!strncasecmp(val, "bytes ", 6)) {
                long long rs = atoll(val + 6);
                if (rs >= 0) { d->range_start = rs; d->range_start_known = 1; }
            }
        } else if (!strcasecmp(line, "Content-Length")) {
            long long cl = atoll(val);
            if (d->status == 200 && cl > 0 && d->total <= 0) { d->total = cl; d->job->total = cl; }
        }
    }
    return len;
}

static size_t dl_write(char* data, size_t size, size_t n, void* ud) {
    dl_t* d = (dl_t*)ud;
    size_t len = size * n;
    if (d->job->cancel || d->job->paused) return 0;
    if (d->status != 200 && d->status != 206) return len;
    if (d->status == 206 && d->range_start_known && d->range_start != d->base) {
        d->range_mismatch = 1;
        return len;
    }
    if (d->truncate_on_200 && !d->restarted) {
        lseek(d->fd, 0, SEEK_SET);
        if (ftruncate(d->fd, 0) != 0) return 0;
        d->restarted = 1;
        d->base = 0;
        d->written = 0;
        d->job->got = 0;
    }
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(d->fd, data + off, len - off);
        if (w <= 0) {
            if (errno == EINTR) continue;
            d->write_errno = errno ? errno : EIO;
            return 0;
        }
        off += (size_t)w;
    }
    d->written += (long long)len;
    d->job->got = d->base + d->written;
    return len;
}

static int dl_progress_cb(void* ud, curl_off_t dt, curl_off_t dn, curl_off_t ut, curl_off_t un) {
    (void)dt; (void)dn; (void)ut; (void)un;
    dl_t* d = (dl_t*)ud;
    return (d->job->cancel || d->job->paused) ? 1 : 0;
}

/* Sniff a finished download: block pages / JSON / HTML are not game files. */
static int dl_file_ok(const char* path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    unsigned char b[512];
    ssize_t n = read(fd, b, sizeof b);
    close(fd);
    if (n <= 0) return 0;
    if (n >= 4 && (!memcmp(b, "Rar!", 4) || !memcmp(b, "\x7f""PKG", 4))) return 1;
    if (n >= 4 && b[0] == 'P' && b[1] == 'K' && (b[2] == 3 || b[2] == 5 || b[2] == 7)) return 1;
    if (n >= 6 && !memcmp(b, "7z\xBC\xAF\x27\x1C", 6)) return 1;
    size_t i = 0;
    if (n >= 3 && b[0] == 0xEF && b[1] == 0xBB && b[2] == 0xBF) i = 3;
    while (i < (size_t)n && (b[i] == ' ' || b[i] == '\t' || b[i] == '\r' || b[i] == '\n')) i++;
    if (i < (size_t)n) {
        unsigned char c = b[i];
        if (c == '<' || c == '{' || c == '[') return 0;
        int printable = 1;
        for (size_t k = i; k < (size_t)n && k < i + 64; k++) {
            if (b[k] != '\r' && b[k] != '\n' && b[k] != '\t' && (b[k] < 0x20 || b[k] > 0x7E)) { printable = 0; break; }
        }
        if (printable && (size_t)n - i >= 8) return 0;
    }
    return 1;
}

static void url_basename(const char* url, char* out, size_t cap) {
    out[0] = 0;
    if (!url) return;
    const char* q = strchr(url, '?');
    const char* e = q ? q : url + strlen(url);
    const char* seg = e;
    while (seg > url && seg[-1] != '/') seg--;
    size_t sl = (size_t)(e - seg);
    if (sl == 0 || sl >= cap) return;
    memcpy(out, seg, sl);
    out[sl] = 0;
    url_decode(out, out, cap);
}

/* Downloads url into DL_DIR/<name>; on success fills out_name and returns 0. */
static int download_to_file(job_t* j, const char* url, const char* referer, const char* fallback_name,
                            char* out_name, size_t out_cap, char* err, size_t errcap) {
    char part[600];
    snprintf(part, sizeof part, DL_DIR "/job%d.part", j->id);
    int attempt = 0;
    int doh_tried = 0;
    while (attempt < 5) {
        if (j->cancel) { snprintf(err, errcap, "cancelled"); return -1; }
        if (j->paused) {
            job_wait_if_paused(j);
            if (j->cancel) { snprintf(err, errcap, "cancelled"); return -1; }
            continue;
        }
        struct stat st;
        long long have = (stat(part, &st) == 0) ? (long long)st.st_size : 0;
        if (have > 0 && !dl_file_ok(part)) {
            slog("job %d: discarded invalid partial file (%lld bytes)", j->id, have);
            unlink(part);
            have = 0;
        }
        if (have > 0 && j->total > 0 && have > j->total) { unlink(part); have = 0; }
        if (have > 0 && j->total > 0 && have == j->total) break;
        int fd = open(part, have > 0 ? O_WRONLY | O_APPEND : O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd < 0) { snprintf(err, errcap, "cannot write download file"); return -1; }
        dl_t d;
        memset(&d, 0, sizeof d);
        d.fd = fd;
        d.job = j;
        d.base = have;
        d.total = j->total > 0 ? j->total : -1;
        j->got = have;
        CURL* c = curl_new();
        if (!c) { close(fd); snprintf(err, errcap, "curl init failed"); return -1; }
        curl_common(c, 0);
        curl_easy_setopt(c, CURLOPT_TIMEOUT, 0L);
        curl_easy_setopt(c, CURLOPT_URL, url);
        curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, dl_header);
        curl_easy_setopt(c, CURLOPT_HEADERDATA, &d);
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, dl_write);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, &d);
        curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, dl_progress_cb);
        curl_easy_setopt(c, CURLOPT_XFERINFODATA, &d);
        curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1024L);
        curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 60L);
        char curl_err[CURL_ERROR_SIZE];
        curl_err[0] = 0;
        curl_easy_setopt(c, CURLOPT_ERRORBUFFER, curl_err);
        struct curl_slist* headers = NULL;
        char hdr[1500];
        snprintf(hdr, sizeof hdr, "Referer: %s", (referer && *referer) ? referer : (PSPKG_BASE "/"));
        headers = curl_slist_append(headers, hdr);
        headers = curl_slist_append(headers, "Accept: */*");
        headers = curl_slist_append(headers, ACCEPT_LANG_HDR);
        curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
        if (have > 0) {
            char rng[64];
            snprintf(rng, sizeof rng, "%lld-", have);
            curl_easy_setopt(c, CURLOPT_RANGE, rng);
        }
        cookies_apply_browser(c, url);
        struct curl_slist* pin = doh_tried ? pkg_doh_pin(url, NULL) : NULL;
        if (pin) curl_easy_setopt(c, CURLOPT_RESOLVE, pin);
        CURLcode rc = curl_easy_perform(c);
        if (pin) curl_slist_free_all(pin);
        long status = d.status;
        curl_slist_free_all(headers);
        curl_dispose(c);
        close(fd);
        if (j->cancel) { unlink(part); snprintf(err, errcap, "cancelled"); return -1; }
        if (j->paused) {
            slog("job %d: paused at %lld bytes", j->id, j->got);
            job_wait_if_paused(j);
            continue;
        }
        if (d.write_errno == ENOSPC || d.write_errno == EDQUOT) {
            snprintf(err, errcap, "not enough free space on the console - download stopped");
            return -1;
        }
        if (d.range_mismatch) {
            slog("job %d: Range %lld- answered with a different start - restarting", j->id, d.base);
            unlink(part);
            attempt++;
            usleep(500000);
            continue;
        }
        if (rc == CURLE_OK && (status == 200 || status == 206 || status == 416)) {
            long long size = (stat(part, &st) == 0) ? (long long)st.st_size : 0;
            long long expect = d.total > 0 ? d.total : 0;
            if (status == 416 && expect > 0 && size >= expect) { /* complete */ }
            else if (expect > 0 && size != expect) {
                snprintf(err, errcap, "size mismatch (%lld / %lld)", size, expect);
                usleep(600000);
                attempt++;
                continue;
            }
            if (d.total > 0) j->total = d.total;
            j->got = size ? size : j->got;
            int ct_page = 0;
            if (status != 416 && d.ctype[0]) {
                ct_page = contains_ci(d.ctype, "text/html") || contains_ci(d.ctype, "application/xhtml") ||
                          contains_ci(d.ctype, "text/xml") || contains_ci(d.ctype, "application/json") ||
                          contains_ci(d.ctype, "text/plain");
            }
            if (ct_page || !dl_file_ok(part)) {
                slog("job %d: server sent a non-file response (type=%s size=%lld url=%.120s)", j->id,
                     d.ctype[0] ? d.ctype : "?", size, url);
                unlink(part);
                snprintf(err, errcap, "the download host sent a web page instead of the game file");
                attempt++;
                usleep(600000);
                continue;
            }
            char name[260] = {0};
            if (d.disposition[0]) {
                const char* fn = strcasestr(d.disposition, "filename=");
                if (fn) {
                    fn += 9;
                    if (*fn == '"') {
                        fn++;
                        const char* q = strchr(fn, '"');
                        size_t nn = q ? (size_t)(q - fn) : strlen(fn);
                        if (nn >= sizeof name) nn = sizeof name - 1;
                        memcpy(name, fn, nn);
                        name[nn] = 0;
                    } else {
                        size_t nn = strcspn(fn, "; ");
                        if (nn >= sizeof name) nn = sizeof name - 1;
                        memcpy(name, fn, nn);
                        name[nn] = 0;
                    }
                }
            }
            if (!name[0]) url_basename(url, name, sizeof name);
            if (!name[0]) snprintf(name, sizeof name, "%s", fallback_name && fallback_name[0] ? fallback_name : "download.bin");
            char safe[260];
            safe_filename(name, safe, sizeof safe);
            snprintf(out_name, out_cap, "%s", safe);
            char final_path[620];
            snprintf(final_path, sizeof final_path, DL_DIR "/%s", safe);
            if (rename(part, final_path) != 0) {
                snprintf(err, errcap, "cannot move download into place (%d)", errno);
                return -1;
            }
            return 0;
        }
        if (!doh_tried && rc == CURLE_COULDNT_RESOLVE_HOST) {
            slog("job %d: console DNS failed for the download host - retrying pinned to DoH addresses", j->id);
            doh_tried = 1;
            usleep(200000);
            continue;
        }
        slog("job %d: download attempt %d failed rc=%d (%s) status=%ld err=%s url=%.140s", j->id, attempt + 1, (int)rc,
             curl_easy_strerror(rc), status, curl_err[0] ? curl_err : "-", url);
        snprintf(err, errcap, "download failed: %s (HTTP %ld)%s%s", curl_easy_strerror(rc), status,
                 curl_err[0] ? " - " : "", curl_err[0] ? curl_err : "");
        if (status == 401 || status == 403 || status == 404 || status == 410) break;
        attempt++;
        usleep(700000);
    }
    unlink(part);
    return -1;
}

/* ------------------------------------------------------------------ pspkg chain helpers */

/* GET url with the browser's cookies into a membuf. Returns transport rc. */
static CURLcode http_get_mem(const char* url, const char* referer, membuf_t* m, long* status, int timeout,
                             const char* xhdr1, const char* xhdr2, const char* xhdr3, char* eff, size_t effcap,
                             char* ebuf, size_t ebufcap) {
    CURL* c = curl_new();
    if (!c) return CURLE_FAILED_INIT;
    curl_common(c, timeout);
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, mem_write);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, m);
    curl_easy_setopt(c, CURLOPT_ERRORBUFFER, ebuf);
    struct curl_slist* hdr = NULL;
    if (referer && *referer) {
        char h[1500];
        snprintf(h, sizeof h, "Referer: %s", referer);
        hdr = curl_slist_append(hdr, h);
    }
    if (xhdr1) hdr = curl_slist_append(hdr, xhdr1);
    if (xhdr2) hdr = curl_slist_append(hdr, xhdr2);
    if (xhdr3) hdr = curl_slist_append(hdr, xhdr3);
    if (hdr) curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
    cookies_apply_browser(c, url);
    CURLcode rc = CURLE_OK;
    for (int iter = 0; iter < 2; iter++) {
        if (iter) {
            m->len = 0;
            if (m->data) m->data[0] = 0;
        }
        struct curl_slist* pin = iter ? pkg_doh_pin(url, NULL) : NULL;
        if (pin) curl_easy_setopt(c, CURLOPT_RESOLVE, pin);
        rc = curl_easy_perform(c);
        if (pin) {
            curl_easy_setopt(c, CURLOPT_RESOLVE, NULL);
            curl_slist_free_all(pin);
        }
        if (rc == CURLE_COULDNT_RESOLVE_HOST && iter == 0) {
            slog("doh: console DNS failed for %.100s - retrying pinned to DoH addresses", url);
            continue;
        }
        break;
    }
    long st = 0;
    char* ef = NULL;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &st);
    curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &ef);
    if (eff && effcap) snprintf(eff, effcap, "%s", ef ? ef : "");
    if (status) *status = st;
    if (hdr) curl_slist_free_all(hdr);
    curl_dispose(c);
    return rc;
}

/* POST a urlencoded body with the browser's cookies. */
static CURLcode http_post_form(const char* url, const char* referer, const char* body, membuf_t* m, long* status,
                               int timeout, char* eff, size_t effcap, char* ebuf, size_t ebufcap) {
    CURL* c = curl_new();
    if (!c) return CURLE_FAILED_INIT;
    curl_common(c, timeout);
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_POST, 1L);
    curl_easy_setopt(c, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)strlen(body));
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, mem_write);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, m);
    curl_easy_setopt(c, CURLOPT_ERRORBUFFER, ebuf);
    struct curl_slist* hdr = NULL;
    hdr = curl_slist_append(hdr, "Content-Type: application/x-www-form-urlencoded");
    hdr = curl_slist_append(hdr, "Accept: */*");
    hdr = curl_slist_append(hdr, "Origin: https://pspkg.com");
    char h[1500];
    snprintf(h, sizeof h, "Referer: %s", referer && *referer ? referer : url);
    hdr = curl_slist_append(hdr, h);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
    cookies_apply_browser(c, url);
    CURLcode rc = CURLE_OK;
    for (int iter = 0; iter < 2; iter++) {
        if (iter) {
            m->len = 0;
            if (m->data) m->data[0] = 0;
        }
        struct curl_slist* pin = iter ? pkg_doh_pin(url, NULL) : NULL;
        if (pin) curl_easy_setopt(c, CURLOPT_RESOLVE, pin);
        rc = curl_easy_perform(c);
        if (pin) {
            curl_easy_setopt(c, CURLOPT_RESOLVE, NULL);
            curl_slist_free_all(pin);
        }
        if (rc == CURLE_COULDNT_RESOLVE_HOST && iter == 0) {
            slog("doh: console DNS failed for %.100s - retrying pinned to DoH addresses", url);
            continue;
        }
        break;
    }
    long st = 0;
    char* ef = NULL;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &st);
    curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &ef);
    if (eff && effcap) snprintf(eff, effcap, "%s", ef ? ef : "");
    if (status) *status = st;
    curl_slist_free_all(hdr);
    curl_dispose(c);
    return rc;
}

/* download.php?game_id=&edition_id=&link_id= -> link-vault URL. Plain HTTP with
   the browser session's cookies: GET the page, read its CSRF token, wait out the
   page's 5 s countdown, POST dl_action=resolve. */
static int resolve_download_php(const char* url, volatile int* cancel, char* vault_out, size_t cap, char* err,
                                size_t errcap) {
    vault_out[0] = 0;
    for (int round = 0; round < 2; round++) {
        if (cancel && *cancel) { snprintf(err, errcap, "cancelled"); return -1; }
        membuf_t m;
        membuf_init(&m, 2 * 1024 * 1024);
        if (!m.data) { snprintf(err, errcap, "out of memory"); return -1; }
        long st = 0;
        char eff[1600] = {0};
        char ebuf[CURL_ERROR_SIZE] = {0};
        long long t0 = now_ms();
        CURLcode rc = http_get_mem(url, "https://pspkg.com/", &m, &st, 25, ACCEPT_HDR, ACCEPT_LANG_HDR, NULL, eff,
                                   sizeof eff, ebuf, sizeof ebuf);
        slog("download.php: GET rc=%d st=%ld eff=%.120s len=%zu", (int)rc, st, eff, m.len);
        if (rc != CURLE_OK || st != 200 || !strstr(eff, "download.php")) {
            slog("download.php: not served properly (rc=%d %s st=%ld eff=%.120s)", (int)rc, ebuf, st, eff);
            free(m.data);
            if (rc == CURLE_OK && st == 200 && !strstr(eff, "download.php")) {
                /* pspkg bounced the link back to the download page: the
                   verification that produced this link went stale. The job
                   re-opens the page and captures fresh links. */
                snprintf(err, errcap, "pspkg sent the link back to the download page (verification went stale)");
                return -2;
            }
            snprintf(err, errcap, "pspkg did not serve download.php (HTTP %ld)%s", st,
                     (st == 403 || st == 503) ? " - the browser session was not accepted" : "");
            return -1;
        }
        char csrf[160] = "";
        {
            char* p = strstr(m.data, "CSRF_TOKEN");
            if (p) {
                char* q = strchr(p, '"');
                if (q) {
                    char* e = strchr(q + 1, '"');
                    if (e && (size_t)(e - q - 1) < sizeof csrf) {
                        memcpy(csrf, q + 1, (size_t)(e - q - 1));
                        csrf[e - q - 1] = 0;
                    }
                }
            }
        }
        free(m.data);
        if (!csrf[0]) {
            snprintf(err, errcap, "download.php page has no CSRF token (Cloudflare challenge?)");
            return -1;
        }
        /* wait out the page's countdown (5 s) with a safety margin */
        while (now_ms() - t0 < 7600) {
            if (cancel && *cancel) { snprintf(err, errcap, "cancelled"); return -1; }
            usleep(150000);
        }
        memset(&m, 0, sizeof m);
        membuf_init(&m, 256 * 1024);
        char body[400];
        snprintf(body, sizeof body, "csrf=%s&dl_action=resolve", csrf);
        eff[0] = 0;
        rc = http_post_form(url, url, body, &m, &st, 30, eff, sizeof eff, ebuf, sizeof ebuf);
        slog("download.php: POST resolve rc=%d st=%ld len=%zu body=%.200s", (int)rc, st, m.len, m.data ? m.data : "");
        int ok = 0;
        if (rc == CURLE_OK && st == 200 && m.data) {
            cJSON* r = cJSON_Parse(m.data);
            if (r) {
                cJSON* s = cJSON_GetObjectItem(r, "success");
                cJSON* u = cJSON_GetObjectItem(r, "url");
                if (cJSON_IsTrue(s) && cJSON_IsString(u) && u->valuestring) {
                    snprintf(vault_out, cap, "%s", u->valuestring);
                    ok = 1;
                }
                cJSON_Delete(r);
            }
        }
        free(m.data);
        if (ok && vault_out[0]) {
            slog("download.php: resolved -> %s", vault_out);
            return 0;
        }
        /* a 403 here is usually the countdown/verification race: wait, GET again */
        if (round == 0) {
            usleep(1500000);
            continue;
        }
        snprintf(err, errcap, "pspkg refused the link resolve (HTTP %ld)", st);
        return -1;
    }
    return -1;
}

/* find attribute `name` in an HTML tag string (matches data-<name> too) */
static int attr_get(const char* tag, const char* name, char* out, size_t cap) {
    out[0] = 0;
    size_t nl = strlen(name);
    const char* p = tag;
    while ((p = strcasestr(p, name))) {
        int prev_ok = (p == tag) || !(isalnum((unsigned char)p[-1]) && p[-1] != '-') || p[-1] == '-';
        if (prev_ok) {
            const char* q = p + nl;
            while (*q == ' ') q++;
            if (*q == '=') {
                q++;
                while (*q == ' ' || *q == '\t') q++;
                char quote = 0;
                if (*q == '"' || *q == '\'') { quote = *q; q++; }
                size_t n = 0;
                while (*q && n + 1 < cap) {
                    if (quote) { if (*q == quote) break; }
                    else if (*q == ' ' || *q == '>' || *q == '\t' || *q == '\r' || *q == '\n' || *q == '/') break;
                    out[n++] = *q++;
                }
                out[n] = 0;
                return 1;
            }
        }
        p += nl;
    }
    return 0;
}

/* FileKeeper free flow (server-side, no browser): share link -> manual
   redirect chain (Set-Cookie replayed by the same curl handle) -> countdown
   page -> wait out the countdown -> POST op=download2&down_direct=1 -> the
   302 Location is the signed edge URL. Same flow as the PC store's hosts.mjs. */

typedef struct {
    long status;
    char loc[1600];
    char cookies[1200]; /* relevant Set-Cookie pairs seen in this response */
} fk_hdr_t;

static size_t fk_header_cb(char* data, size_t size, size_t n, void* ud) {
    fk_hdr_t* h = (fk_hdr_t*)ud;
    size_t len = size * n;
    char line[1700];
    size_t take = len < sizeof line - 1 ? len : sizeof line - 1;
    memcpy(line, data, take);
    line[take] = 0;
    if (!strncmp(line, "HTTP/", 5)) {
        char* sp = strchr(line, ' ');
        h->status = sp ? atol(sp + 1) : 0;
        h->loc[0] = 0;
        h->cookies[0] = 0;
    } else if (!strncasecmp(line, "Location:", 9)) {
        char* v = line + 9;
        while (*v == ' ' || *v == '\t') v++;
        char* e = v + strlen(v);
        while (e > v && (e[-1] == '\r' || e[-1] == '\n' || e[-1] == ' ')) *--e = 0;
        snprintf(h->loc, sizeof h->loc, "%s", v);
    } else if (!strncasecmp(line, "Set-Cookie:", 11)) {
        char* cr = strpbrk(line + 11, "\r\n");
        if (cr) *cr = 0;
        slog("filekeeper: set-cookie %.140s", line + 11);
        char* v = line + 11;
        while (*v == ' ') v++;
        char* semi = strchr(v, ';');
        if (semi) *semi = 0;
        /* the file_code cookie FileKeeper sets expires "in the past" for curl's
           cookie engine (clock skew), so keep the pairs ourselves and replay
           them explicitly as a Cookie header (the PC resolver does the same) */
        if (!strncasecmp(v, "file_code=", 10) || !strncasecmp(v, "session=", 8) ||
            !strncasecmp(v, "cf_clearance=", 13) || !strncasecmp(v, "__cf_bm=", 8)) {
            if (strlen(h->cookies) + strlen(v) + 3 < sizeof h->cookies) {
                if (h->cookies[0]) strcat(h->cookies, "; ");
                strcat(h->cookies, v);
            }
        }
    }
    return len;
}

/* merge "name=value; name=value" pairs into the FK cookie jar (replace by name) */
static void cookie_merge(char* jar, size_t cap, const char* add) {
    if (!add || !*add) return;
    char tmp[1200];
    snprintf(tmp, sizeof tmp, "%s", add);
    char* save = NULL;
    for (char* tok = strtok_r(tmp, ";", &save); tok; tok = strtok_r(NULL, ";", &save)) {
        while (*tok == ' ') tok++;
        char* eq = strchr(tok, '=');
        if (!eq) continue;
        size_t nlen = (size_t)(eq - tok);
        if (nlen == 0 || nlen > 60) continue;
        char nv[1100];
        snprintf(nv, sizeof nv, "%s", tok);
        char out[1800];
        out[0] = 0;
        char* rest = jar;
        while (*rest) {
            char* semi = strchr(rest, ';');
            size_t len = semi ? (size_t)(semi - rest) : strlen(rest);
            while (len > 0 && *rest == ' ') { rest++; len--; }
            int is_same = (len > nlen && !strncmp(rest, tok, nlen) && rest[nlen] == '=');
            if (!is_same && len > 0) {
                if (out[0]) strncat(out, "; ", sizeof out - strlen(out) - 1);
                size_t cp = len < 700 ? len : 700;
                strncat(out, rest, cp);
            }
            if (!semi) break;
            rest = semi + 1;
        }
        if (out[0]) strncat(out, "; ", sizeof out - strlen(out) - 1);
        strncat(out, nv, sizeof out - strlen(out) - 1);
        snprintf(jar, cap, "%s", out);
    }
}

static void url_join(const char* base, const char* loc, char* out, size_t cap) {
    out[0] = 0;
    if (!loc || !*loc) return;
    if (!strncasecmp(loc, "http://", 7) || !strncasecmp(loc, "https://", 8)) {
        snprintf(out, cap, "%s", loc);
        return;
    }
    const char* p = strstr(base, "://");
    if (!p) {
        snprintf(out, cap, "%s", loc);
        return;
    }
    p += 3;
    const char* slash = strchr(p, '/');
    size_t hostlen = slash ? (size_t)(slash - base) : strlen(base);
    if (hostlen >= cap - 2) hostlen = cap - 2;
    memcpy(out, base, hostlen);
    out[hostlen] = 0;
    if (loc[0] == '/') {
        snprintf(out + hostlen, cap - hostlen, "%s", loc);
    } else {
        char* last = strrchr(out, '/');
        if (last && (size_t)(last - out) >= hostlen) {
            last[1] = 0;
            snprintf(last + 1, cap - (size_t)(last + 1 - out), "%s", loc);
        } else {
            snprintf(out + hostlen, cap - hostlen, "/%s", loc);
        }
    }
}

static int fk_perform(CURL* c, const char* url, const char* referer, const char* cookie, const char* post_body,
                      membuf_t* m, fk_hdr_t* h) {
    membuf_reset(m);
    memset(h, 0, sizeof *h);
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, h);
    struct curl_slist* hdr = NULL;
    if (cookie && *cookie) {
        char cb[1900];
        snprintf(cb, sizeof cb, "Cookie: %s", cookie);
        hdr = curl_slist_append(hdr, cb);
    }
    if (referer && *referer) {
        char hb[1500];
        snprintf(hb, sizeof hb, "Referer: %s", referer);
        hdr = curl_slist_append(hdr, hb);
    }
    hdr = curl_slist_append(hdr, "Accept: text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8");
    hdr = curl_slist_append(hdr, "Origin: https://filekeeper.net");
    if (post_body) {
        hdr = curl_slist_append(hdr, "Content-Type: application/x-www-form-urlencoded");
        curl_easy_setopt(c, CURLOPT_POST, 1L);
        curl_easy_setopt(c, CURLOPT_POSTFIELDS, post_body);
        curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)strlen(post_body));
    } else {
        curl_easy_setopt(c, CURLOPT_HTTPGET, 1L);
    }
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
    CURLcode rc = curl_easy_perform(c);
    curl_slist_free_all(hdr);
    return rc == CURLE_OK ? 0 : (int)rc;
}

static int resolve_filekeeper(const char* share_url, volatile int* cancel, char* out_url, size_t outcap, char* err,
                              size_t errcap) {
    out_url[0] = 0;
    CURL* c = curl_new();
    if (!c) { snprintf(err, errcap, "curl init failed"); return -1; }
    curl_common(c, 30);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, fk_header_cb);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, mem_write);
    char ebuf[CURL_ERROR_SIZE] = {0};
    curl_easy_setopt(c, CURLOPT_ERRORBUFFER, ebuf);
    membuf_t m;
    membuf_init(&m, 1024 * 1024);
    if (!m.data) { curl_dispose(c); snprintf(err, errcap, "out of memory"); return -1; }
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &m);

    char cur[2200];
    snprintf(cur, sizeof cur, "%s", share_url);
    char page_url[2200] = "";
    char jar[1800] = "";
    fk_hdr_t h;
    memset(&h, 0, sizeof h);
    int got_page = 0;
    for (int hop = 0; hop < 9; hop++) {
        if (cancel && *cancel) { free(m.data); curl_dispose(c); snprintf(err, errcap, "cancelled"); return -1; }
        int rc = fk_perform(c, cur, NULL, jar, NULL, &m, &h);
        cookie_merge(jar, sizeof jar, h.cookies);
        slog("filekeeper: hop %d GET %.170s -> rc=%d st=%ld loc=%.150s len=%zu jar=%.80s", hop, cur, rc, h.status,
             h.loc, m.len, jar);
        if (rc != 0) {
            slog("filekeeper: hop transport error (%s)", ebuf[0] ? ebuf : curl_easy_strerror((CURLcode)rc));
            break;
        }
        if ((h.status == 301 || h.status == 302 || h.status == 303 || h.status == 307 || h.status == 308) && h.loc[0]) {
            char next[2200];
            url_join(cur, h.loc, next, sizeof next);
            snprintf(cur, sizeof cur, "%s", next);
            continue;
        }
        if (h.status == 200) {
            snprintf(page_url, sizeof page_url, "%s", cur);
            got_page = 1;
        }
        break;
    }
    if (!got_page || !m.data || !strstr(m.data, "download-countdown")) {
        if (m.data && m.len > 100) {
            char snip[200];
            size_t o = 0;
            for (size_t i = 0; i < m.len && o < 150; i++) {
                unsigned char ch = (unsigned char)m.data[i];
                if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
                if (ch < 0x20 || ch >= 0x7f) ch = '?';
                snip[o++] = (char)ch;
            }
            snip[o] = 0;
            slog("filekeeper: page snippet: %.150s", snip);
        }
        free(m.data);
        curl_dispose(c);
        snprintf(err, errcap, "filekeeper: the download page was not served (HTTP %ld)", h.status);
        return -1;
    }
    char* tag = strstr(m.data, "download-countdown");
    while (tag > m.data && tag[-1] != '<') tag--;
    char* tage = strchr(tag, '>');
    size_t taglen = tage ? (size_t)(tage - tag) : 400;
    if (taglen > 1200) taglen = 1200;
    char tagbuf[1300];
    memcpy(tagbuf, tag, taglen);
    tagbuf[taglen] = 0;
    membuf_reset(&m);

    char attr_code[256] = "", attr_rand[256] = "", attr_ref[900] = "", attr_method[128] = "", attr_cap[32] = "";
    char attr_cd[32] = "";
    int wait_s = 5;
    attr_get(tagbuf, "code", attr_code, sizeof attr_code);
    attr_get(tagbuf, "rand", attr_rand, sizeof attr_rand);
    attr_get(tagbuf, "referer", attr_ref, sizeof attr_ref);
    attr_get(tagbuf, "method", attr_method, sizeof attr_method);
    attr_get(tagbuf, "countdown", attr_cd, sizeof attr_cd);
    attr_get(tagbuf, "has-captcha", attr_cap, sizeof attr_cap);
    if (attr_cd[0]) wait_s = atoi(attr_cd);
    if (attr_method[0] == 0) snprintf(attr_method, sizeof attr_method, "Free download");
    slog("filekeeper: countdown page ok code=%s captcha=%s wait=%d", attr_code, attr_cap[0] ? attr_cap : "no", wait_s);
    if (!attr_code[0]) { free(m.data); curl_dispose(c); snprintf(err, errcap, "filekeeper: download page has no file code"); return -1; }
    if (contains_ci(attr_cap, "true")) { free(m.data); curl_dispose(c); snprintf(err, errcap, "filekeeper: the link wants a captcha"); return -1; }
    if (wait_s < 0) wait_s = 0;
    if (wait_s > 30) wait_s = 30;
    for (int i = 0; i < wait_s; i++) {
        if (cancel && *cancel) { free(m.data); curl_dispose(c); snprintf(err, errcap, "cancelled"); return -1; }
        usleep(1000000);
    }
    usleep(400000);
    char ec[256], er[256], ef[900], em[128];
    url_encode(attr_code, ec, sizeof ec);
    url_encode(attr_rand, er, sizeof er);
    url_encode(attr_ref[0] ? attr_ref : share_url, ef, sizeof ef);
    url_encode(attr_method, em, sizeof em);
    char form[1800];
    snprintf(form, sizeof form, "op=download2&id=%s&rand=%s&referer=%s&method_free=%s&down_direct=1", ec, er, ef, em);
    int found = 0;
    for (int mode = 0; mode < 2 && !found; mode++) {
        if (mode == 0) {
            /* the PC store does a GET on the countdown URL + form query first */
            char u2[2800];
            snprintf(u2, sizeof u2, "%s%s%s", page_url, strchr(page_url, '?') ? "&" : "?", form);
            int rc2 = fk_perform(c, u2, page_url, jar, NULL, &m, &h);
            cookie_merge(jar, sizeof jar, h.cookies);
            slog("filekeeper: download2 GET rc=%d st=%ld loc=%.160s", rc2, h.status, h.loc);
        } else {
            int rc2 = fk_perform(c, page_url, page_url, jar, form, &m, &h);
            cookie_merge(jar, sizeof jar, h.cookies);
            slog("filekeeper: download2 POST rc=%d st=%ld loc=%.160s", rc2, h.status, h.loc);
        }
        if ((h.status == 301 || h.status == 302 || h.status == 303 || h.status == 307 || h.status == 308) && h.loc[0]) {
            url_join(page_url, h.loc, out_url, outcap);
            found = out_url[0] != 0;
        }
        if (!found && m.data && m.len > 200) {
            char* p = strstr(m.data, "http");
            while (p) {
                char cand[1200];
                size_t nn = 0;
                while (p[nn] && nn + 1 < sizeof cand && p[nn] != '"' && p[nn] != '\'' && p[nn] != ' ' && p[nn] != '<' &&
                       p[nn] != '>' && p[nn] != '\\')
                    { cand[nn] = p[nn]; nn++; }
                cand[nn] = 0;
                if (ends_ci(cand, ".rar") || ends_ci(cand, ".zip") || ends_ci(cand, ".7z") || ends_ci(cand, ".pkg") ||
                    strstr(cand, ".rar?") || strstr(cand, ".zip?") || strstr(cand, ".7z?") || strstr(cand, ".pkg?")) {
                    snprintf(out_url, outcap, "%s", cand);
                    found = 1;
                    break;
                }
                p = strstr(p + 4, "http");
            }
        }
    }
    free(m.data);
    curl_dispose(c);
    if (found && out_url[0]) {
        slog("filekeeper: resolved -> %s", out_url);
        return 0;
    }
    snprintf(err, errcap, "filekeeper refused the download");
    return -1;
}

/* ------------------------------------------------------------------ buzzheavier
   The page (after Cloudflare) carries htmx attributes:
     hx-get="/<id>/download?t=<token>"
   Requesting that URL with "HX-Request: true" answers 204 with the signed CDN
   URL in the HX-Redirect header. Works server-side once the dialog has passed
   the challenge: the session cookies are read from the browser cookie DB. */

typedef struct {
    long status;
    char loc[1700];
} bx_hdr_t;

static size_t bx_header_cb(char* data, size_t size, size_t n, void* ud) {
    bx_hdr_t* h = (bx_hdr_t*)ud;
    size_t len = size * n;
    char line[1800];
    size_t take = len < sizeof line - 1 ? len : sizeof line - 1;
    memcpy(line, data, take);
    line[take] = 0;
    if (!strncmp(line, "HTTP/", 5)) {
        char* sp = strchr(line, ' ');
        h->status = sp ? atol(sp + 1) : 0;
        h->loc[0] = 0;
    } else if (!strncasecmp(line, "HX-Redirect:", 12) || !strncasecmp(line, "Location:", 9)) {
        char* v = line + (!strncasecmp(line, "HX-Redirect:", 12) ? 12 : 9);
        while (*v == ' ' || *v == '\t') v++;
        char* e = v + strlen(v);
        while (e > v && (e[-1] == '\r' || e[-1] == '\n' || e[-1] == ' ')) *--e = 0;
        if (*v) snprintf(h->loc, sizeof h->loc, "%s", v);
    }
    return len;
}

static int resolve_buzzheavier(const char* share_url, volatile int* cancel, char* out_url, size_t outcap, char* err,
                               size_t errcap) {
    out_url[0] = 0;
    membuf_t m;
    membuf_init(&m, 2 * 1024 * 1024);
    if (!m.data) { snprintf(err, errcap, "out of memory"); return -1; }
    long st = 0;
    char eff[1600] = {0}, eb[CURL_ERROR_SIZE] = {0};
    CURLcode rc = http_get_mem(share_url, "https://buzzheavier.com/", &m, &st, 25, ACCEPT_HDR, ACCEPT_LANG_HDR, NULL, eff,
                               sizeof eff, eb, sizeof eb);
    if (rc != CURLE_OK || st != 200 || !m.data) {
        slog("buzzheavier: page not served rc=%d st=%ld", (int)rc, st);
        free(m.data);
        snprintf(err, errcap, "buzzheavier page was not served (HTTP %ld)", st);
        return -1;
    }
    char hx[1500] = "";
    int found = 0;
    const char* p = m.data;
    while ((p = strstr(p, "hx-get=\""))) {
        const char* q = p + 8;
        const char* e = strchr(q, '"');
        if (!e) break;
        if ((size_t)(e - q) < sizeof hx && strstr(q, "/download") && strstr(q, "/download") < e) {
            size_t n = (size_t)(e - q);
            memcpy(hx, q, n);
            hx[n] = 0;
            found = 1;
            break;
        }
        p += 8;
    }
    free(m.data);
    if (!found) { snprintf(err, errcap, "buzzheavier page has no download button (challenge?)"); return -1; }
    /* &amp; in the attribute */
    char hx2[1500];
    {
        size_t o = 0;
        for (const char* s = hx; *s && o + 1 < sizeof hx2;) {
            if (!strncmp(s, "&amp;", 5)) { hx2[o++] = '&'; s += 5; }
            else hx2[o++] = *s++;
        }
        hx2[o] = 0;
    }
    char full[1700];
    url_join(share_url, hx2, full, sizeof full);
    if (cancel && *cancel) { snprintf(err, errcap, "cancelled"); return -1; }
    CURL* c = curl_new();
    if (!c) { snprintf(err, errcap, "curl init failed"); return -1; }
    curl_common(c, 25);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 0L);
    bx_hdr_t h;
    memset(&h, 0, sizeof h);
    curl_easy_setopt(c, CURLOPT_URL, full);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, bx_header_cb);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, &h);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, mem_write);
    membuf_t body;
    membuf_init(&body, 65536);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &body);
    struct curl_slist* hdr = NULL;
    hdr = curl_slist_append(hdr, "HX-Request: true");
    hdr = curl_slist_append(hdr, ACCEPT_HDR);
    hdr = curl_slist_append(hdr, ACCEPT_LANG_HDR);
    char ref[1500];
    snprintf(ref, sizeof ref, "Referer: %s", share_url);
    hdr = curl_slist_append(hdr, ref);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
    cookies_apply_browser(c, full);
    rc = curl_easy_perform(c);
    long st2 = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &st2);
    curl_slist_free_all(hdr);
    curl_dispose(c);
    free(body.data);
    slog("buzzheavier: hx-get rc=%d st=%ld hxredirect=%.160s", (int)rc, st2, h.loc);
    if (rc == CURLE_OK && h.loc[0] && (!strncasecmp(h.loc, "http://", 7) || !strncasecmp(h.loc, "https://", 8))) {
        url_join(full, h.loc, out_url, outcap);
        return 0;
    }
    snprintf(err, errcap, "buzzheavier did not return a download location (HTTP %ld)", st2);
    return -1;
}

/* ------------------------------------------------------------------ gofile
   gofile.io/d/<code> is a folder; the web client creates a guest account
   (accountToken cookie) and GETs https://api.gofile.io/contents/<code> with
   X-Website-Token + Authorization to get each file's direct `link`. Once the
   dialog has loaded the page, the token is in the browser cookie DB. */

static int json_child_link(const char* json, const char* want_name, char* out, size_t cap) {
    cJSON* root = cJSON_Parse(json);
    if (!root) return -1;
    cJSON* data = cJSON_GetObjectItem(root, "data");
    cJSON* children = data ? cJSON_GetObjectItem(data, "children") : NULL;
    char fallback[1200] = "";
    int ok = -1;
    if (cJSON_IsObject(children)) {
        cJSON* ch = NULL;
        cJSON_ArrayForEach(ch, children) {
            cJSON* jt = cJSON_GetObjectItem(ch, "type");
            cJSON* jl = cJSON_GetObjectItem(ch, "link");
            cJSON* jn = cJSON_GetObjectItem(ch, "name");
            if (!cJSON_IsString(jl) || !jl->valuestring || !jl->valuestring[0]) continue;
            if (cJSON_IsString(jt) && jt->valuestring && strcmp(jt->valuestring, "file") != 0) continue;
            const char* nm = (cJSON_IsString(jn) && jn->valuestring) ? jn->valuestring : "";
            if (!fallback[0]) snprintf(fallback, sizeof fallback, "%s", jl->valuestring);
            if (want_name && *want_name && nm[0] && !strcasecmp(nm, want_name)) {
                snprintf(out, cap, "%s", jl->valuestring);
                ok = 0;
                break;
            }
        }
    }
    if (ok != 0 && fallback[0]) { snprintf(out, cap, "%s", fallback); ok = 0; }
    cJSON_Delete(root);
    return ok;
}

static int resolve_gofile(const char* share_url, volatile int* cancel, char* out_url, size_t outcap, char* err,
                          size_t errcap) {
    out_url[0] = 0;
    char code[80] = "";
    {
        const char* p = strstr(share_url, "/d/");
        if (!p) p = strstr(share_url, "gofile.io/");
        if (p) {
            p = strchr(p, '/');
            if (p) {
                p++;
                size_t n = 0;
                while (p[n] && p[n] != '/' && p[n] != '?' && p[n] != '#' && n + 1 < sizeof code) { code[n] = p[n]; n++; }
                code[n] = 0;
            }
        }
    }
    if (!code[0]) { snprintf(err, errcap, "gofile: no folder code in the link"); return -1; }
    char tok[128] = "";
    if (!cookies_get_value("gofile.io", "accountToken", tok, sizeof tok)) {
        snprintf(err, errcap, "gofile: the browser has no accountToken yet");
        return -1;
    }
    char url[400];
    snprintf(url, sizeof url, "https://api.gofile.io/contents/%s?page=1&pageSize=100&sortField=name&sortDirection=1", code);
    for (int attempt = 0; attempt < 2; attempt++) {
        if (cancel && *cancel) { snprintf(err, errcap, "cancelled"); return -1; }
        char auth[200];
        snprintf(auth, sizeof auth, "Authorization: Bearer %s", tok);
        char bl[40];
        snprintf(bl, sizeof bl, "X-BL: %s", "el");
        membuf_t m;
        membuf_init(&m, 1024 * 1024);
        long st = 0;
        char eff[800] = {0}, eb[CURL_ERROR_SIZE] = {0};
        CURLcode rc = http_get_mem(url, "https://gofile.io/", &m, &st, 25, auth, "X-Website-Token: " GOFILE_WEB_TOKEN, bl, eff,
                                   sizeof eff, eb, sizeof eb);
        slog("gofile: contents rc=%d st=%ld len=%zu", (int)rc, st, m.len);
        if (rc == CURLE_OK && st == 200 && m.data) {
            int r = json_child_link(m.data, NULL, out_url, outcap);
            free(m.data);
            if (r == 0 && out_url[0]) return 0;
            snprintf(err, errcap, "gofile: no downloadable file in the folder");
            return -1;
        }
        /* 429 right after the page created the account: back off once */
        if (st == 429 && attempt == 0) {
            free(m.data);
            for (int i = 0; i < 30; i++) { if (cancel && *cancel) break; usleep(1000000); }
            continue;
        }
        free(m.data);
        snprintf(err, errcap, "gofile API refused (HTTP %ld)", st);
        return -1;
    }
    return -1;
}

/* ------------------------------------------------------------------ installer
   PS5Upload's on-console installer daemon (ps5upload-installer.elf) listens on
   TCP :9115 and speaks one JSON request + one JSON reply line per connection:
     {"op":"hello"} → {"ok":true,"version":"1.6.5","fw":"13","state":"ready",...}
     {"op":"install","path":"/data/.../x.pkg","name_hint":"...","card_name":"...","wait_s":N}
        → {"ok":true,"job":"<id>","via":"loopback"}  (after Sony prepared the install)
     {"op":"job","job":"<id>"} → {"ok":true,"phase":"serving|done|failed",...}
   With a `path` the daemon serves the file to Sony's installer over its own
   127.0.0.1 HTTP listener and reports bytes_served/total while Sony pulls it.
   When :9115 is silent the bundled ELF is sent to the console ELF loader
   (:9021) first — that is exactly what PS5Upload's engine does. */

static int tcp_exchange(int port, const char* line, char* reply, size_t cap, int timeout_ms) {
    if (reply && cap) reply[0] = 0;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -2;
    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((unsigned short)port);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr*)&sa, sizeof sa) != 0) { close(fd); return -1; }
    size_t len = strlen(line), off = 0;
    while (off < len) {
        ssize_t w = send(fd, line + off, len - off, 0);
        if (w <= 0) { close(fd); return -3; }
        off += (size_t)w;
    }
    size_t got = 0;
    while (got + 1 < cap) {
        ssize_t n = recv(fd, reply + got, cap - 1 - got, 0);
        if (n <= 0) break;
        got += (size_t)n;
        reply[got] = 0;
        if (memchr(reply, '\n', got)) break;
    }
    close(fd);
    if (!got) return -4;
    char* nl = strchr(reply, '\n');
    if (nl) *nl = 0;
    char* cr = strchr(reply, '\r');
    if (cr) *cr = 0;
    return 0;
}

/* 0 = ready, 1 = running but not ready, -1 = no daemon / bad answer */
static int installer_hello(char* ver, size_t vcap, char* state, size_t scap, unsigned* init_rc) {
    char reply[768] = "";
    if (tcp_exchange(INSTALLER_PORT, "{\"op\":\"hello\"}\n", reply, sizeof reply, 4000) != 0) return -1;
    cJSON* r = cJSON_Parse(reply);
    if (!r) return -1;
    int ok = cJSON_IsTrue(cJSON_GetObjectItem(r, "ok"));
    char vbuf[32] = "", sbuf[32] = "";
    cJSON* jv = cJSON_GetObjectItem(r, "version");
    cJSON* js2 = cJSON_GetObjectItem(r, "state");
    if (cJSON_IsString(jv) && jv->valuestring) snprintf(vbuf, sizeof vbuf, "%s", jv->valuestring);
    if (cJSON_IsString(js2) && js2->valuestring) snprintf(sbuf, sizeof sbuf, "%s", js2->valuestring);
    cJSON* jrc = cJSON_GetObjectItem(r, "init_rc");
    if (init_rc) *init_rc = (cJSON_IsNumber(jrc) && jrc) ? (unsigned)jrc->valuedouble : 0;
    cJSON_Delete(r);
    if (ver && vcap) snprintf(ver, vcap, "%s", vbuf);
    if (state && scap) snprintf(state, scap, "%s", sbuf);
    if (!ok) return -1;
    return strcmp(sbuf, "ready") == 0 ? 0 : 1;
}

static int send_elf_file(const char* path, int port, char* err, size_t errcap) {
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size < 1000) { snprintf(err, errcap, "missing %s", path); return -1; }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { snprintf(err, errcap, "socket failed (%d)", errno); return -1; }
    struct timeval tv = {8, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((unsigned short)port);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr*)&sa, sizeof sa) != 0) { close(fd); snprintf(err, errcap, "nothing on :%d", port); return -1; }
    FILE* f = fopen(path, "rb");
    if (!f) { close(fd); snprintf(err, errcap, "cannot open %s", path); return -1; }
    char* buf = malloc(65536);
    if (!buf) { fclose(f); close(fd); snprintf(err, errcap, "out of memory"); return -1; }
    size_t n;
    int bad = 0;
    while ((n = fread(buf, 1, 65536, f)) > 0) {
        size_t o = 0;
        while (o < n) {
            ssize_t w = send(fd, buf + o, n - o, 0);
            if (w <= 0) { bad = 1; break; }
            o += (size_t)w;
        }
        if (bad) break;
    }
    free(buf);
    fclose(f);
    if (bad) { close(fd); snprintf(err, errcap, "ELF loader stopped taking the payload"); return -1; }
    shutdown(fd, SHUT_WR);
    char tmp[128];
    while (recv(fd, tmp, sizeof tmp, 0) > 0) {
    }
    close(fd);
    return 0;
}

static int installer_ensure(char* err, size_t errcap) {
    char ver[32] = "", state[32] = "";
    unsigned init_rc = 0;
    int h = installer_hello(ver, sizeof ver, state, sizeof state, &init_rc);
    if (h == 0) return 0;
    if (h == 1) {
        snprintf(err, errcap, "installer daemon is running but not ready (state %s, init 0x%08x)",
                 state[0] ? state : "?", init_rc);
        return -1;
    }
    const char* paths[3] = {INSTALLER_ELF_APP, INSTALLER_ELF_1, INSTALLER_ELF_2};
    char last[200] = "";
    int sent = 0;
    for (int i = 0; i < 3 && !sent; i++) {
        char e[200] = "";
        if (send_elf_file(paths[i], LOADER_PORT, e, sizeof e) == 0) {
            sent = 1;
            slog("installer: sent %s to the ELF loader", paths[i]);
        } else {
            snprintf(last, sizeof last, "%s", e);
        }
    }
    if (!sent) {
        snprintf(err, errcap, "no installer daemon and the ELF loader rejected the bundled one (%s)",
                 last[0] ? last : "no ELF loader on :9021");
        return -1;
    }
    for (int i = 0; i < 60; i++) {
        usleep(1000000);
        h = installer_hello(ver, sizeof ver, state, sizeof state, &init_rc);
        if (h == 0) {
            slog("installer: daemon %s ready", ver[0] ? ver : "?");
            return 0;
        }
        if (h == 1) {
            snprintf(err, errcap, "installer daemon did not initialise (state %s, init 0x%08x)",
                     state[0] ? state : "?", init_rc);
            return -1;
        }
    }
    snprintf(err, errcap, "installer daemon was sent but :%d never came up", INSTALLER_PORT);
    return -1;
}

/* ------------------------------------------------------------------ install handoff */

typedef struct {
    char path[760];
    long long size;
} pkg_path_t;

static int is_archive_name(const char* s) {
    return ends_ci(s, ".7z") || ends_ci(s, ".rar") || ends_ci(s, ".zip") || ends_ci(s, ".tar") ||
           ends_ci(s, ".tar.gz") || ends_ci(s, ".tgz") || ends_ci(s, ".gz") || ends_ci(s, ".xz") || ends_ci(s, ".001");
}

/* Build dest_dir + relative entry path; refuses "..", absolute paths, weird bytes. */
static int safe_rel_path(const char* in, char* out, size_t cap) {
    char tmp[1024];
    size_t o = 0;
    for (const char* p = in; *p && o + 1 < sizeof tmp; p++) tmp[o++] = (*p == '\\') ? '/' : *p;
    tmp[o] = 0;
    size_t w = 0;
    const char* s = tmp;
    while (*s) {
        while (*s == '/') s++;
        if (!*s) break;
        const char* e = strchr(s, '/');
        size_t L = e ? (size_t)(e - s) : strlen(s);
        if (L == 2 && s[0] == '.' && s[1] == '.') return -1;
        if (!(L == 1 && s[0] == '.')) {
            if (L > 240) return -1;
            if (w && w + 1 < cap) out[w++] = '/';
            if (w + L >= cap) return -1;
            memcpy(out + w, s, L);
            w += L;
        }
        s += L;
        if (*s == '/') s++;
    }
    out[w] = 0;
    return w > 0 ? 0 : -1;
}

/* Unpack a 7z / rar / zip / tar archive into dest_dir; collect .pkg files. */
static int extract_archive(job_t* j, const char* archive_path, const char* dest_dir, pkg_path_t* pkgs, int maxpkgs,
                           int* npkgs, char* err, size_t errcap) {
    struct stat st;
    if (stat(archive_path, &st) != 0) { snprintf(err, errcap, "the archive is missing"); return -1; }
    struct archive* a = archive_read_new();
    if (!a) { snprintf(err, errcap, "out of memory"); return -1; }
    archive_read_support_filter_all(a);
    archive_read_support_format_all(a);
    if (archive_read_open_filename(a, archive_path, 262144) != ARCHIVE_OK) {
        snprintf(err, errcap, "cannot read the archive (%s)", archive_error_string(a) ? archive_error_string(a) : "unknown format");
        archive_read_free(a);
        return -1;
    }
    char* buf = malloc(131072);
    if (!buf) { archive_read_free(a); snprintf(err, errcap, "out of memory"); return -1; }
    int rc = 0, nent = 0;
    struct archive_entry* entry;
    while (archive_read_next_header(a, &entry) == ARCHIVE_OK) {
        if (j->cancel) { snprintf(err, errcap, "cancelled"); rc = -1; break; }
        const char* ep = archive_entry_pathname(entry);
        if (!ep || !*ep) continue;
        char rel[760];
        if (safe_rel_path(ep, rel, sizeof rel) != 0) {
            slog("extract: skipped unsafe entry %.120s", ep);
            continue;
        }
        char dest[1200];
        snprintf(dest, sizeof dest, "%s/%s", dest_dir, rel);
        mode_t ft = archive_entry_filetype(entry);
        if (ft == AE_IFDIR) { mkdir_p(dest); continue; }
        if (ft != AE_IFREG) continue;
        {
            char dir[1200];
            snprintf(dir, sizeof dir, "%s", dest);
            char* sl = strrchr(dir, '/');
            if (sl) { *sl = 0; mkdir_p(dir); }
        }
        int fd = open(dest, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd < 0) {
            snprintf(err, errcap, "cannot write %s (errno %d)", rel, errno);
            rc = -1;
            break;
        }
        long long written = 0;
        int werr = 0;
        ssize_t n = 0;
        while ((n = archive_read_data(a, buf, 131072)) > 0) {
            size_t o = 0;
            while (o < (size_t)n) {
                ssize_t w = write(fd, buf + o, (size_t)n - o);
                if (w <= 0) { werr = errno ? errno : EIO; break; }
                o += (size_t)w;
            }
            written += (long long)n;
            if (werr) break;
        }
        close(fd);
        if (werr) {
            snprintf(err, errcap, (werr == ENOSPC || werr == EDQUOT) ? "not enough free space to unpack the archive"
                                                                      : "write error unpacking %s",
                     rel);
            rc = -1;
            break;
        }
        if (n < 0) {
            snprintf(err, errcap, "archive error: %s", archive_error_string(a) ? archive_error_string(a) : "corrupt data");
            rc = -1;
            break;
        }
        nent++;
        if (ends_ci(dest, ".pkg") && *npkgs < maxpkgs) {
            snprintf(pkgs[*npkgs].path, sizeof pkgs[0].path, "%s", dest);
            pkgs[*npkgs].size = written;
            (*npkgs)++;
        }
        long long prog = (long long)archive_filter_bytes(a, -1);
        if (prog > 0) j->got = prog;
        if (j->total <= 0) j->total = (long long)st.st_size;
    }
    archive_read_close(a);
    archive_read_free(a);
    free(buf);
    slog("extract: %d entries, %d pkg(s) from %s", nent, *npkgs, archive_path);
    return rc;
}

/* Send one .pkg to the installer daemon and follow it until Sony has pulled
   every byte (or the daemon reports a failure). */
static int installer_install_pkg(job_t* j, const char* pkg_path, const char* title, char* err, size_t errcap) {
    char jerr[240] = "";
    if (installer_ensure(jerr, sizeof jerr) != 0) { snprintf(err, errcap, "%s", jerr); return -1; }
    struct stat st;
    long long sz = (stat(pkg_path, &st) == 0) ? (long long)st.st_size : 0;
    long long wait_s = 900 + (sz / (1024LL * 1024 * 1024)) * 20;
    if (wait_s > 4 * 3600 - 60) wait_s = 4 * 3600 - 60;
    char etitle[600], epath[1600];
    json_escape((title && *title) ? title : "pspkg", etitle, sizeof etitle);
    json_escape(pkg_path, epath, sizeof epath);
    char req[2400];
    snprintf(req, sizeof req,
             "{\"op\":\"install\",\"path\":\"%s\",\"name_hint\":\"%s\",\"card_name\":\"%s\",\"wait_s\":%lld}\n", epath,
             etitle, etitle, wait_s);
    pthread_mutex_lock(&g_jobs_lock);
    j->state = JS_INSTALLING;
    snprintf(j->message, sizeof j->message, "Preparing the install on the PS5...");
    j->got = 0;
    j->total = sz;
    pthread_mutex_unlock(&g_jobs_lock);
    slog("install: %s (%lld bytes, wait_s %lld)", pkg_path, sz, wait_s);
    char reply[1024] = "";
    int trc = tcp_exchange(INSTALLER_PORT, req, reply, sizeof reply, (int)((wait_s + 300) * 1000));
    if (trc != 0) {
        snprintf(err, errcap, "the installer daemon did not answer the install call (%d)", trc);
        return -1;
    }
    cJSON* r = cJSON_Parse(reply);
    if (!r) { snprintf(err, errcap, "bad installer reply"); return -1; }
    int ok = cJSON_IsTrue(cJSON_GetObjectItem(r, "ok"));
    char jobid[80] = "", es[96] = "", hint[200] = "";
    cJSON* jj = cJSON_GetObjectItem(r, "job");
    if (cJSON_IsString(jj) && jj->valuestring) snprintf(jobid, sizeof jobid, "%s", jj->valuestring);
    cJSON* je = cJSON_GetObjectItem(r, "error");
    if (cJSON_IsString(je) && je->valuestring) snprintf(es, sizeof es, "%s", je->valuestring);
    cJSON* jc = cJSON_GetObjectItem(r, "code");
    unsigned code = cJSON_IsNumber(jc) ? (unsigned)jc->valuedouble : 0;
    cJSON* jh = cJSON_GetObjectItem(r, "hint");
    if (cJSON_IsString(jh) && jh->valuestring) snprintf(hint, sizeof hint, "%s", jh->valuestring);
    cJSON_Delete(r);
    if (!ok) {
        if (es[0]) snprintf(err, errcap, "install refused (%s)", es);
        else if (code) snprintf(err, errcap, "the PS5 refused the install (0x%08x%s%s)", code, hint[0] ? " - " : "", hint);
        else snprintf(err, errcap, "install refused");
        slog("install: refused: %s", err);
        return -1;
    }
    slog("install: accepted, daemon job %s", jobid);
    pthread_mutex_lock(&g_jobs_lock);
    snprintf(j->message, sizeof j->message, "Installing on the PS5...");
    pthread_mutex_unlock(&g_jobs_lock);
    for (;;) {
        if (j->cancel) { snprintf(err, errcap, "cancelled"); return -1; }
        usleep(1000000);
        char q[160];
        snprintf(q, sizeof q, "{\"op\":\"job\",\"job\":\"%s\"}\n", jobid);
        char jr[512] = "";
        if (tcp_exchange(INSTALLER_PORT, q, jr, sizeof jr, 5000) != 0) continue;
        cJSON* o = cJSON_Parse(jr);
        if (!o) continue;
        int jok = cJSON_IsTrue(cJSON_GetObjectItem(o, "ok"));
        char phase[24] = "";
        cJSON* jp = cJSON_GetObjectItem(o, "phase");
        if (cJSON_IsString(jp) && jp->valuestring) snprintf(phase, sizeof phase, "%s", jp->valuestring);
        double bs = 0, tot = 0;
        cJSON* jb = cJSON_GetObjectItem(o, "bytes_served");
        if (cJSON_IsNumber(jb)) bs = jb->valuedouble;
        cJSON* jt = cJSON_GetObjectItem(o, "total");
        if (cJSON_IsNumber(jt)) tot = jt->valuedouble;
        cJSON* pc = cJSON_GetObjectItem(o, "code");
        unsigned pcode = cJSON_IsNumber(pc) ? (unsigned)pc->valuedouble : 0;
        cJSON_Delete(o);
        if (jok && !strcmp(phase, "serving")) {
            pthread_mutex_lock(&g_jobs_lock);
            if (tot > 0) {
                j->got = bs;
                j->total = tot;
                snprintf(j->message, sizeof j->message, "Installing on the PS5...");
            }
            pthread_mutex_unlock(&g_jobs_lock);
            if (tot > 0 && bs >= tot) return 0;
        } else if (jok && !strcmp(phase, "done")) {
            return 0;
        } else if (jok && !strcmp(phase, "failed")) {
            snprintf(err, errcap, "the PS5 install failed (0x%08x)", pcode);
            return -1;
        }
        /* "accepted" / "unknown_job" while Sony prepares: keep waiting */
    }
}

/* Full handoff for a file in DL_DIR: bare .pkg -> install; archive -> unpack
   first. Installs the biggest .pkg first (base game before add-ons) and
   removes files once they are no longer needed. */
static int job_install_file(job_t* j, const char* saved, char* err, size_t errcap) {
    char path[760];
    snprintf(path, sizeof path, DL_DIR "/%s", saved);
    pkg_path_t* pkgs = calloc(8, sizeof(pkg_path_t));
    if (!pkgs) { snprintf(err, errcap, "out of memory"); return -1; }
    int npkgs = 0, rc = 0, extracted = 0;
    if (ends_ci(saved, ".pkg")) {
        snprintf(pkgs[0].path, sizeof pkgs[0].path, "%s", path);
        struct stat st;
        pkgs[0].size = (stat(path, &st) == 0) ? (long long)st.st_size : 0;
        npkgs = 1;
    } else if (is_archive_name(saved)) {
        char dest[700];
        snprintf(dest, sizeof dest, EXTRACT_DIR "/job%d", j->id);
        mkdir_p(DATA_ROOT);
        mkdir_p(EXTRACT_DIR);
        mkdir_p(dest);
        pthread_mutex_lock(&g_jobs_lock);
        j->state = JS_EXTRACTING;
        snprintf(j->message, sizeof j->message, "Unpacking %s...", saved);
        j->got = 0;
        {
            struct stat st;
            j->total = (stat(path, &st) == 0) ? (long long)st.st_size : 0;
        }
        pthread_mutex_unlock(&g_jobs_lock);
        slog("job %d: unpacking %s -> %s", j->id, saved, dest);
        int erc = extract_archive(j, path, dest, pkgs, 8, &npkgs, err, errcap);
        if (erc != 0) { free(pkgs); return -1; }
        if (npkgs == 0) {
            snprintf(err, errcap, "the archive contains no .pkg file");
            free(pkgs);
            return -1;
        }
        extracted = 1;
        /* expanded: the archive is no longer needed; win the space back */
        if (unlink(path) == 0) slog("job %d: removed the archive %s", j->id, saved);
    } else {
        snprintf(err, errcap, "the file is neither a .pkg nor an archive");
        free(pkgs);
        return -1;
    }
    (void)extracted;
    for (int a = 0; a < npkgs; a++)
        for (int b = a + 1; b < npkgs; b++)
            if (pkgs[b].size > pkgs[a].size) { pkg_path_t t = pkgs[a]; pkgs[a] = pkgs[b]; pkgs[b] = t; }
    for (int i = 0; i < npkgs && rc == 0; i++) {
        slog("job %d: installing %s (%lld bytes)", j->id, pkgs[i].path, pkgs[i].size);
        char ierr[260] = "";
        if (installer_install_pkg(j, pkgs[i].path, j->title, ierr, sizeof ierr) != 0) {
            snprintf(err, errcap, "%s", ierr[0] ? ierr : "install failed");
            rc = -1;
            break;
        }
        /* installed: the pkg copy on disk is no longer needed */
        if (unlink(pkgs[i].path) == 0) slog("job %d: removed %s after install", j->id, pkgs[i].path);
    }
    free(pkgs);
    return rc;
}

/* ------------------------------------------------------------------ host policy
   This store only keeps AkiraBox, DataNodes and Vikingfile. 1fichier, Mocha,
   FileKeeper, Gofile, Buzzheavier, Yandex and every other host are removed:
   their download.php links are skipped before a download is attempted and
   they never appear in the mirror list. */

static int host_is_akirabox(const char* url) { return contains_ci(url, "akirabox."); }
static int host_is_datanodes(const char* url) { return contains_ci(url, "datanodes."); }
static int host_is_vikingfile(const char* url) {
    return contains_ci(url, "vikingfile.") || contains_ci(url, "vik1ngf1le.");
}

static const char* mirror_host_label(const char* url) {
    if (host_is_akirabox(url)) return "akirabox";
    if (host_is_datanodes(url)) return "datanodes";
    if (host_is_vikingfile(url)) return "vikingfile";
    return "";
}

static const char* host_pretty(const char* label) {
    if (!strcmp(label, "akirabox")) return "AkiraBox";
    if (!strcmp(label, "datanodes")) return "DataNodes";
    if (!strcmp(label, "vikingfile")) return "Vikingfile";
    return (label && label[0]) ? label : "host";
}

/* Preference order when a page offers several of the kept hosts.
   AkiraBox first (it has been the most reliable), DataNodes second,
   Vikingfile last (its OVH S3 edge rate-limits shared IPs with 503). */
static int mirror_rank(const char* url) {
    if (host_is_akirabox(url)) return 30;
    if (host_is_datanodes(url)) return 20;
    if (host_is_vikingfile(url)) return 10;
    return 0;
}

static int is_vault_url(const char* url) { return contains_ci(url, "link-vault."); }

static void hosts_add_token(char* csv, size_t cap, const char* tok) {
    if (!tok || !*tok || !cap) return;
    if (strstr(csv, tok)) return;
    size_t n = strlen(csv);
    if (n && n + 1 < cap) csv[n++] = ',';
    size_t tl = strlen(tok);
    if (n + tl + 1 > cap) tl = cap - n - 1;
    if ((int)tl <= 0) return;
    memcpy(csv + n, tok, tl);
    csv[n + tl] = 0;
}

static void hosts_add_list(char* csv, size_t cap, const char* list) {
    if (!list || !*list) return;
    char tmp[64];
    snprintf(tmp, sizeof tmp, "%s", list);
    for (char* sv = NULL, *tk = strtok_r(tmp, ",", &sv); tk; tk = strtok_r(NULL, ",", &sv))
        hosts_add_token(csv, cap, tk);
}

static int save_catalog_file(void);

/* Merge newly discovered host labels into the game's catalogue entry and
   persist it once (the app reads them back from /api/game + /api/catalog). */
static void catalog_note_hosts(int uid, const char* csv) {
    if (!csv || !*csv) return;
    if (uid <= 0 || uid == 900000) return;
    int changed = 0;
    pthread_mutex_lock(&g_cat_lock);
    game_t* g = find_uid(uid);
    if (g) {
        char merged[48];
        snprintf(merged, sizeof merged, "%s", g->hosts);
        hosts_add_list(merged, sizeof merged, csv);
        if (strcmp(merged, g->hosts) != 0) {
            snprintf(g->hosts, sizeof g->hosts, "%s", merged);
            changed = 1;
            slog("catalog: game %d hosts -> %s", uid, g->hosts);
        }
    }
    if (changed) save_catalog_file();
    pthread_mutex_unlock(&g_cat_lock);
}

/* pspkg download-page button labels: "Viki" (Vikingfile), "Akira"/"AKR"
   (AkiraBox), "Data" (DataNodes), "MultiHost" (link-vault list), and the
   hosts that are not kept: "OneFile"/"Download" (1fichier), "Mocha", "FileK",
   "Filk", "Sharer", "Rootz", "LetsU", "DataV", "Yandex". */
static int label_first_token(const char* s, char* out, size_t cap) {
    out[0] = 0;
    if (!s) return 0;
    while (*s == ' ' || *s == '\t' || *s == '"' || *s == '\'') s++;
    size_t n = 0;
    while (*s && *s != ' ' && *s != '\t' && *s != '"' && *s != '\'' && *s != ',' && *s != '}' && n + 1 < cap)
        out[n++] = *s++;
    out[n] = 0;
    return n > 0;
}

enum { LK_BAD = 0, LK_VIKI = 25, LK_UNKNOWN = 40, LK_MULTI = 42, LK_DATA = 46, LK_AKIRA = 50 };

static int link_label_rank(const char* host) {
    char tok[48];
    if (!label_first_token(host, tok, sizeof tok)) return LK_UNKNOWN;
    if (!strcasecmp(tok, "akira") || !strcasecmp(tok, "akr")) return LK_AKIRA;
    if (!strcasecmp(tok, "data")) return LK_DATA;
    if (!strcasecmp(tok, "viki")) return LK_VIKI;
    if (!strcasecmp(tok, "multihost")) return LK_MULTI;
    if (!strcasecmp(tok, "onefile") || !strcasecmp(tok, "mocha") || !strcasecmp(tok, "filek") ||
        !strcasecmp(tok, "filk") || !strcasecmp(tok, "sharer") || !strcasecmp(tok, "rootz") ||
        !strcasecmp(tok, "letsu") || !strcasecmp(tok, "datav") || !strcasecmp(tok, "yandex"))
        return LK_BAD;
    return LK_UNKNOWN;
}

static void link_label_hosts(const char* host, char* csv, size_t cap) {
    char tok[48];
    if (!label_first_token(host, tok, sizeof tok)) return;
    if (!strcasecmp(tok, "akira") || !strcasecmp(tok, "akr")) hosts_add_token(csv, cap, "akirabox");
    else if (!strcasecmp(tok, "data")) hosts_add_token(csv, cap, "datanodes");
    else if (!strcasecmp(tok, "viki")) hosts_add_token(csv, cap, "vikingfile");
}

/* ------------------------------------------------------------------ job pipeline */

static void job_expect(const job_t* j, char* out, size_t cap) {
    /* expected filename hint comes from the job only when it looks like a file */
    snprintf(out, cap, "%s", j->expected_filename);
}

typedef struct {
    int ed;
    int link_id;
    int rank;
} cand_t;

/* Order the captured download.php links of the wanted edition: kept hosts
   first (AkiraBox > DataNodes > unknown/MultiHost > Vikingfile), smallest
   link_id (Game group first) inside the same rank. Links whose button text
   names a host we do not keep (1fichier / OneFile, Mocha, FileK, ...) are
   dropped. Returns how many candidates were kept. */
static int build_candidates(const pkg_link_t* links, int nlinks, int want_ed, cand_t* out, int max) {
    int n = 0;
    for (int i = 0; i < nlinks && n < max; i++) {
        if (want_ed && links[i].edition_id != want_ed) continue;
        int r = link_label_rank(links[i].host);
        if (r == LK_BAD) continue;
        out[n].ed = i;
        out[n].link_id = links[i].link_id;
        out[n].rank = r;
        n++;
    }
    if (n == 0 && !want_ed) {
        for (int i = 0; i < nlinks && n < max; i++) {
            int r = link_label_rank(links[i].host);
            if (r == LK_BAD) continue;
            out[n].ed = i;
            out[n].link_id = links[i].link_id;
            out[n].rank = r;
            n++;
        }
    }
    for (int a = 0; a < n; a++) {
        for (int b = a + 1; b < n; b++) {
            int better = (out[b].rank > out[a].rank) ||
                         (out[b].rank == out[a].rank && out[b].link_id < out[a].link_id);
            if (better) { cand_t t = out[a]; out[a] = out[b]; out[b] = t; }
        }
    }
    return n;
}

static int mirror_tried(char (*tried)[1024], int ntried, const char* url) {
    for (int i = 0; i < ntried; i++)
        if (!strcmp(tried[i], url)) return 1;
    return 0;
}

/* Wait for the app to close the previous dialog page before opening the next. */
static void job_dialog_gap(job_t* j, const char* msg) {
    job_phase(j, msg);
    usleep(900000);
}

/* All big per-job buffers live on the heap: worker threads on the console have
   a tiny default stack (a few KB of locals here killed the thread). */
typedef struct {
    pkg_link_t links[PKG_MAX_LINKS];
    char mirrors[24][1024];
    char targets[24][1024];
    char tried[24][1024];
    cand_t cand[PKG_MAX_LINKS];
    char vault[2048];
    char mirror[1024];
    char rerr[300];
    char last_err[300];
    char phost[160];
    char exp[260];
    char fname[260];
    char saved[260];
    char saved_name[260];
    char err[300];
    char ierr[300];
    char hcsv[64];
    capture_req_t req;
} job_scratch_t;

static void* job_thread_main(void* arg) {
    job_t* j = (job_t*)arg;
    int job_id = j->id;
    slog("job %d start: wp=%d kind=%s url=%.140s edition=%s", job_id, j->wp_id, j->kind, j->option_url, j->edition);

    pthread_mutex_lock(&g_pipeline_lock);
    if (j->cancel) { job_fail(j, "cancelled"); pthread_mutex_unlock(&g_pipeline_lock); return NULL; }

    if (!contains_ci(j->option_url, "pspkg.com") && strcmp(j->kind, "test") != 0) {
        job_fail(j, "unsupported link for the pspkg store");
        pthread_mutex_unlock(&g_pipeline_lock);
        return NULL;
    }

    job_scratch_t* sc = calloc(1, sizeof *sc);
    if (!sc) {
        job_fail(j, "out of memory");
        pthread_mutex_unlock(&g_pipeline_lock);
        return NULL;
    }
    pkg_link_t* links = sc->links;

    /* ---- 1. pspkg download page: capture the download.php links ---- */
    job_browser_stage(j, j->option_url, "Opening the pspkg page - waiting for verification...");
    int nlinks = 0;
    int crc = capture_pspkg_links(j->option_url, &j->cancel, 100, links, PKG_MAX_LINKS, &nlinks);
    if ((crc != 0 || nlinks == 0) && !j->cancel) {
        /* Turnstile is flaky: give the page one fresh try before failing the job */
        slog("job %d: no download links captured - retrying the pspkg page once", job_id);
        job_dialog_gap(j, "Retrying the pspkg verification...");
        job_browser_stage(j, j->option_url, "Opening the pspkg page - waiting for verification...");
        for (int w = 0; w < 60 && !j->cancel && !j->dialog_opened; w++) usleep(100000);
        usleep(800000);
        crc = capture_pspkg_links(j->option_url, &j->cancel, 100, links, PKG_MAX_LINKS, &nlinks);
    }
    if (j->cancel) { free(sc); job_fail(j, "cancelled"); pthread_mutex_unlock(&g_pipeline_lock); return NULL; }
    if (crc != 0 || nlinks == 0) {
        free(sc);
        job_fail(j, "the pspkg page did not reveal its download links (verification did not pass)");
        pthread_mutex_unlock(&g_pipeline_lock);
        return NULL;
    }
    job_phase(j, "Download link found - resolving...");
    usleep(800000);

    int want_ed = (j->edition[0]) ? atoi(j->edition) : 0;
    cand_t* cand = sc->cand;
    int ncand = build_candidates(links, nlinks, want_ed, cand, PKG_MAX_LINKS);
    {
        /* record every kept host the page's buttons advertise, for the game badges */
        sc->hcsv[0] = 0;
        for (int i = 0; i < nlinks; i++) link_label_hosts(links[i].host, sc->hcsv, sizeof sc->hcsv);
        catalog_note_hosts(j->wp_id, sc->hcsv);
    }
    if (ncand == 0) {
        free(sc);
        job_fail(j, "this game's links are only on removed hosts (1fichier / other) - nothing to download");
        pthread_mutex_unlock(&g_pipeline_lock);
        return NULL;
    }
    slog("job %d: %d candidate link(s) for edition=%s", job_id, ncand, j->edition[0] ? j->edition : "any");

    int ntried = 0;
    int succeeded = 0;
    int refreshed = 0;
    sc->saved_name[0] = 0;
    sc->last_err[0] = 0;

    for (int ci = 0; ci < ncand && !succeeded && !j->cancel; ci++) {
        int link_id = cand[ci].link_id;
        const char* lurl = links[cand[ci].ed].url;
        slog("job %d: candidate %d/%d link id=%d ed=%d host=\"%s\" group=%s url=%s", job_id, ci + 1, ncand, link_id,
             links[cand[ci].ed].edition_id, links[cand[ci].ed].host, links[cand[ci].ed].group, lurl);
        job_phase(j, ci == 0 ? "Download link found - resolving..." : "Trying the next link...");
        usleep(400000);

        /* ---- 2. download.php -> vault / host page ---- */
        sc->vault[0] = 0;
        sc->rerr[0] = 0;
        int rrc = resolve_download_php(lurl, &j->cancel, sc->vault, sizeof sc->vault, sc->rerr, sizeof sc->rerr);
        if (rrc == -2 && !refreshed && !j->cancel) {
            /* the verification behind these links went stale (pspkg bounced
               download.php back to the download page): re-open the page once
               and capture fresh links, then resolve this same link id. */
            refreshed = 1;
            slog("job %d: link tokens went stale - refreshing the pspkg download page", job_id);
            job_dialog_gap(j, "Refreshing the pspkg verification...");
            job_browser_stage(j, j->option_url, "Refreshing the pspkg page - waiting for verification...");
            for (int w = 0; w < 60 && !j->cancel && !j->dialog_opened; w++) usleep(100000);
            usleep(800000);
            int nl2 = 0;
            int crc2 = capture_pspkg_links(j->option_url, &j->cancel, 100, links, PKG_MAX_LINKS, &nl2);
            if (crc2 == 0 && nl2 > 0) {
                nlinks = nl2;
                ncand = build_candidates(links, nlinks, want_ed, cand, PKG_MAX_LINKS);
                int at = -1;
                for (int i = 0; i < ncand; i++)
                    if (cand[i].link_id == link_id) { at = i; break; }
                ci = at > 0 ? at - 1 : -1; /* the for-increment re-enters at `at` (or restarts) */
                continue;
            }
            if (j->cancel) break;
            snprintf(sc->last_err, sizeof sc->last_err, "pspkg verification could not be refreshed");
            continue;
        }
        if (rrc != 0) {
            slog("job %d: link id=%d resolve failed: %s", job_id, link_id, sc->rerr[0] ? sc->rerr : "error");
            snprintf(sc->last_err, sizeof sc->last_err, "%s", sc->rerr[0] ? sc->rerr : "could not resolve the download link");
            if (j->cancel) break;
            continue;
        }
        if (j->cancel) break;

        /* ---- 3. classify where download.php landed ---- */
        int nt = 0;
        const char* vlabel = mirror_host_label(sc->vault);
        if (vlabel[0]) {
            snprintf(sc->targets[0], 1024, "%s", sc->vault);
            nt = 1;
            catalog_note_hosts(j->wp_id, vlabel);
            slog("job %d: link id=%d resolved to host page [%s] %s", job_id, link_id, host_pretty(vlabel), sc->vault);
        } else if (is_vault_url(sc->vault)) {
            /* link-vault mirror list: capture it, keep only the 3 supported hosts */
            int nmirrors = 0;
            job_phase(j, "Opening the mirror list...");
            usleep(700000);
            job_browser_stage(j, sc->vault, "Loading the mirror list - waiting for verification...");
            for (int w = 0; w < 40 && !j->cancel && !j->dialog_opened; w++) usleep(100000);
            usleep(500000);
            crc = capture_vault_mirrors(sc->vault, &j->cancel, 120, sc->mirrors, 24, &nmirrors);
            if (j->cancel) break;
            if (crc != 0 || nmirrors == 0) {
                slog("job %d: link id=%d vault mirrors not captured", job_id, link_id);
                snprintf(sc->last_err, sizeof sc->last_err, "the mirror list did not load on the link-vault page");
                continue;
            }
            job_phase(j, "Mirror list captured - selecting the host...");
            usleep(700000);
            int order[24], norder = 0;
            for (int i = 0; i < nmirrors && i < 24; i++) order[norder++] = i;
            for (int a = 0; a < norder; a++)
                for (int b = a + 1; b < norder; b++)
                    if (mirror_rank(sc->mirrors[order[b]]) > mirror_rank(sc->mirrors[order[a]])) {
                        int t = order[a]; order[a] = order[b]; order[b] = t;
                    }
            sc->hcsv[0] = 0;
            for (int oi = 0; oi < norder; oi++) {
                const char* ml = mirror_host_label(sc->mirrors[order[oi]]);
                if (!ml[0]) continue;
                hosts_add_token(sc->hcsv, sizeof sc->hcsv, ml);
                if (mirror_tried(sc->tried, ntried, sc->mirrors[order[oi]])) continue;
                if (nt < 16) snprintf(sc->targets[nt++], 1024, "%s", sc->mirrors[order[oi]]);
            }
            catalog_note_hosts(j->wp_id, sc->hcsv);
            slog("job %d: link id=%d mirror list -> %d kept host page(s) %s", job_id, link_id, nt, sc->hcsv);
            if (nt == 0) {
                snprintf(sc->last_err, sizeof sc->last_err,
                         "the mirror list has no AkiraBox / DataNodes / Vikingfile host");
                slog("job %d: %s", job_id, sc->last_err);
                continue;
            }
        } else {
            /* 1fichier, Mocha, FileKeeper, Yandex, Filecrypt ... : removed */
            char vhost[128] = "";
            {
                const char* p = strstr(sc->vault, "://");
                if (p) {
                    p += 3;
                    size_t z = 0;
                    while (p[z] && p[z] != '/' && p[z] != ':' && p[z] != '?' && z + 1 < sizeof vhost) { vhost[z] = p[z]; z++; }
                    vhost[z] = 0;
                }
            }
            if (contains_ci(sc->vault, "filecrypt.")) {
                slog("job %d: link id=%d is a Filecrypt captcha container (%s) - skipping", job_id, link_id, sc->vault);
                snprintf(sc->last_err, sizeof sc->last_err, "the links are Filecrypt captcha containers the console cannot open");
            } else {
                slog("job %d: link id=%d lands on removed/unsupported host [%s] %s - skipping", job_id, link_id,
                     vhost[0] ? vhost : "?", sc->vault);
                snprintf(sc->last_err, sizeof sc->last_err, "this link goes to %s - only AkiraBox, DataNodes and Vikingfile are kept",
                         vhost[0] ? vhost : "an unsupported host");
            }
            continue;
        }

        /* ---- 4. try each kept host page: capture direct URL, download, fall back on failure ---- */
        for (int ti = 0; ti < nt && !succeeded && !j->cancel; ti++) {
            snprintf(sc->mirror, sizeof sc->mirror, "%s", sc->targets[ti]);
            if (mirror_tried(sc->tried, ntried, sc->mirror)) continue;
            if (ntried < 24) snprintf(sc->tried[ntried++], 1024, "%s", sc->mirror);
            const char* mlabel = mirror_host_label(sc->mirror);
            const char* pretty = host_pretty(mlabel);
            slog("job %d: trying host [%s] %s", job_id, pretty, sc->mirror);

            const char* stage_msg = "Complete verification on the host page - the link is captured automatically...";
            if (!strcmp(mlabel, "akirabox")) stage_msg = "Loading the AkiraBox page - waiting for the download link...";
            else if (!strcmp(mlabel, "datanodes")) stage_msg = "Loading the DataNodes page - waiting for verification...";
            else if (!strcmp(mlabel, "vikingfile")) stage_msg = "Loading the Vikingfile page - waiting for verification...";
            job_browser_stage(j, sc->mirror, stage_msg);
            if (j->cancel) break;
            for (int w = 0; w < 40 && !j->cancel && !j->dialog_opened; w++) usleep(100000);
            usleep(500000);

            sc->phost[0] = 0;
            {
                const char* p = strstr(sc->mirror, "://");
                if (p) {
                    p += 3;
                    size_t z = 0;
                    while (p[z] && p[z] != '/' && p[z] != ':' && z + 1 < sizeof sc->phost) { sc->phost[z] = p[z]; z++; }
                    sc->phost[z] = 0;
                }
            }
            capture_req_t* rp = &sc->req;
            memset(rp, 0, sizeof *rp);
            rp->page_url = sc->mirror;
            job_expect(j, sc->exp, sizeof sc->exp);
            rp->expected_filename = sc->exp[0] ? sc->exp : NULL;
            rp->provider_host = sc->phost[0] ? sc->phost : NULL;
            rp->cancel = &j->cancel;
            rp->timeout_sec = 120;
            int frc = capture_find_url(rp);
            if (j->cancel) break;
            if (frc != 0 || !rp->out_url[0]) {
                snprintf(sc->last_err, sizeof sc->last_err, "no download link appeared on the %s page", pretty);
                slog("job %d: host [%s] failed: %s", job_id, pretty, sc->last_err);
                job_dialog_gap(j, "Trying the next host...");
                continue;
            }
            snprintf(sc->fname, sizeof sc->fname, "%s", rp->out_filename);
            long long fsize = rp->out_size;
            slog("job %d: host [%s] direct link ready (%s, %lld bytes)", job_id, pretty,
                 sc->fname[0] ? sc->fname : "unnamed", fsize);
            job_phase(j, "Starting the download...");

            pthread_mutex_lock(&g_jobs_lock);
            snprintf(j->direct_url, sizeof j->direct_url, "%s", rp->out_url);
            snprintf(j->mirror, sizeof j->mirror, "%s", pretty);
            if (sc->fname[0]) snprintf(j->expected_filename, sizeof j->expected_filename, "%s", sc->fname);
            if (fsize > 0) j->total = fsize; else j->total = 0;
            j->got = 0;
            j->browser_url[0] = 0;
            job_enter_downloading_locked(j);
            pthread_mutex_unlock(&g_jobs_lock);

            sc->saved[0] = 0;
            sc->err[0] = 0;
            int drc = download_to_file(j, rp->out_url, sc->mirror, sc->fname[0] ? sc->fname : NULL,
                                       sc->saved, sizeof sc->saved, sc->err, sizeof sc->err);
            if (j->cancel) break;
            if (drc == 0) {
                snprintf(sc->saved_name, sizeof sc->saved_name, "%s", sc->saved);
                succeeded = 1;
                break;
            }
            slog("job %d: download from [%s] failed: %s - trying the next host", job_id, pretty,
                 sc->err[0] ? sc->err : "download failed");
            snprintf(sc->last_err, sizeof sc->last_err, "%s: %s", pretty, sc->err[0] ? sc->err : "download failed");
            pthread_mutex_lock(&g_jobs_lock);
            j->total = 0;
            j->got = 0;
            pthread_mutex_unlock(&g_jobs_lock);
            job_dialog_gap(j, "Trying the next host...");
        }
        if (succeeded) break;
        if (!j->cancel && ci + 1 < ncand) {
            slog("job %d: link id=%d gave no working host - trying the next candidate", job_id, link_id);
            job_dialog_gap(j, "Trying the next link...");
        }
    }

    if (j->cancel) { free(sc); job_fail(j, "cancelled"); pthread_mutex_unlock(&g_pipeline_lock); return NULL; }
    if (!succeeded) {
        job_fail(j, sc->last_err[0] ? sc->last_err : "no AkiraBox / DataNodes / Vikingfile link worked for this game");
        free(sc);
        pthread_mutex_unlock(&g_pipeline_lock);
        return NULL;
    }

    char saved_name[120];
    snprintf(saved_name, sizeof saved_name, "%s", sc->saved_name);
    free(sc);
    sc = NULL;

    pthread_mutex_lock(&g_jobs_lock);
    snprintf(j->saved_name, sizeof j->saved_name, "%s", saved_name);
    snprintf(j->message, sizeof j->message, "Downloaded - preparing the install...");
    pthread_mutex_unlock(&g_jobs_lock);
    slog("job %d: downloaded (%s) - starting install handoff", job_id, saved_name);

    /* ---- 5. install handoff: unpack archives, hand the .pkg to the installer ---- */
    char ierr[300] = "";
    if (job_install_file(j, saved_name, ierr, sizeof ierr) != 0) {
        job_fail(j, j->cancel ? "cancelled" : (ierr[0] ? ierr : "install failed"));
        pthread_mutex_unlock(&g_pipeline_lock);
        return NULL;
    }
    if (j->cancel) { job_fail(j, "cancelled"); pthread_mutex_unlock(&g_pipeline_lock); return NULL; }
    pthread_mutex_lock(&g_jobs_lock);
    j->state = JS_DONE;
    j->got = j->total > 0 ? j->total : j->got;
    snprintf(j->message, sizeof j->message, "Installed - %s", j->title[0] ? j->title : saved_name);
    pthread_mutex_unlock(&g_jobs_lock);
    slog("job %d: installed (%s)", job_id, saved_name);
    pthread_mutex_unlock(&g_pipeline_lock);
    return NULL;
}


/* Install-only job: re-run the handoff for a file that is still in DL_DIR. */
static void job_install_only_main(job_t* j) {
    char path[760];
    snprintf(path, sizeof path, DL_DIR "/%s", j->saved_name);
    struct stat st;
    if (!j->saved_name[0] || stat(path, &st) != 0) {
        job_fail(j, "the downloaded file is no longer in " DL_DIR);
        return;
    }
    char err[300] = "";
    if (job_install_file(j, j->saved_name, err, sizeof err) != 0) {
        job_fail(j, j->cancel ? "cancelled" : (err[0] ? err : "install failed"));
        return;
    }
    if (j->cancel) { job_fail(j, "cancelled"); return; }
    pthread_mutex_lock(&g_jobs_lock);
    j->state = JS_DONE;
    j->got = j->total > 0 ? j->total : j->got;
    snprintf(j->message, sizeof j->message, "Installed - %s", j->title[0] ? j->title : j->saved_name);
    pthread_mutex_unlock(&g_jobs_lock);
}

static void job_crawl_main(job_t* j);

static void* job_thread(void* arg) {
    job_t* j = (job_t*)arg;
    if (!strcmp(j->kind, "install")) job_install_only_main(j);
    else if (!strcmp(j->kind, "crawl")) job_crawl_main(j);
    else job_thread_main(j);
    pthread_mutex_lock(&g_jobs_lock);
    j->thread_running = 0;
    pthread_mutex_unlock(&g_jobs_lock);
    return NULL;
}

/* Create a job that (re)installs a file already in DL_DIR. */
static int create_install_job(const char* name, const char* title, char* err, size_t errcap) {
    if (!name || !*name) { snprintf(err, errcap, "missing file name"); return -1; }
    pthread_mutex_lock(&g_jobs_lock);
    for (int i = 0; i < MAX_JOBS; i++) {
        int s = g_jobs[i].state;
        if (!g_jobs[i].used || !g_jobs[i].thread_running) continue;
        if (!strcmp(g_jobs[i].kind, "install") && !strcmp(g_jobs[i].saved_name, name)) {
            int id = g_jobs[i].id;
            pthread_mutex_unlock(&g_jobs_lock);
            return id;
        }
    }
    job_t* slot = NULL;
    for (int i = 0; i < MAX_JOBS; i++) {
        int s = g_jobs[i].state;
        if (g_jobs[i].used && !g_jobs[i].thread_running &&
            (s == JS_DONE || s == JS_FAILED || s == JS_CANCELLED)) { slot = &g_jobs[i]; break; }
    }
    if (!slot) {
        for (int i = 0; i < MAX_JOBS; i++)
            if (!g_jobs[i].used) { slot = &g_jobs[i]; break; }
    }
    if (!slot) { pthread_mutex_unlock(&g_jobs_lock); snprintf(err, errcap, "too many active jobs"); return -1; }
    memset(slot, 0, sizeof *slot);
    slot->used = 1;
    slot->thread_running = 1;
    slot->id = ++g_job_seq;
    slot->wp_id = 0;
    snprintf(slot->title, sizeof slot->title, "%s", title ? title : "");
    snprintf(slot->kind, sizeof slot->kind, "install");
    snprintf(slot->saved_name, sizeof slot->saved_name, "%s", name);
    slot->started_ms = now_ms();
    slot->state = JS_NONE;
    snprintf(slot->message, sizeof slot->message, "Queued");
    int id = slot->id;
    if (pthread_create(&slot->thread, NULL, job_thread, slot) != 0) {
        slot->used = 0;
        slot->thread_running = 0;
        pthread_mutex_unlock(&g_jobs_lock);
        snprintf(err, errcap, "could not start install thread");
        return -1;
    }
    pthread_detach(slot->thread);
    pthread_mutex_unlock(&g_jobs_lock);
    return id;
}

static int create_job(int wp_id, const char* title, const char* url, const char* host, const char* kind,
                      const char* expected_filename, const char* fmt, char* err, size_t errcap) {
    if (!url || !*url) { snprintf(err, errcap, "missing url"); return -1; }
    pthread_mutex_lock(&g_jobs_lock);
    /* the exact same option already downloading: return the running job */
    for (int i = 0; i < MAX_JOBS; i++) {
        if (!g_jobs[i].used) continue;
        int s = g_jobs[i].state;
        if (s == JS_DONE || s == JS_FAILED || s == JS_CANCELLED) continue;
        if (!strcmp(g_jobs[i].option_url, url)) {
            int id = g_jobs[i].id;
            pthread_mutex_unlock(&g_jobs_lock);
            return id;
        }
    }
    job_t* slot = NULL;
    for (int i = 0; i < MAX_JOBS; i++) {
        int s = g_jobs[i].state;
        if (g_jobs[i].used && !g_jobs[i].thread_running &&
            (s == JS_DONE || s == JS_FAILED || s == JS_CANCELLED)) { slot = &g_jobs[i]; break; }
    }
    if (!slot) {
        for (int i = 0; i < MAX_JOBS; i++)
            if (!g_jobs[i].used) { slot = &g_jobs[i]; break; }
    }
    if (!slot) { pthread_mutex_unlock(&g_jobs_lock); snprintf(err, errcap, "too many active downloads"); return -1; }
    memset(slot, 0, sizeof *slot);
    slot->used = 1;
    slot->thread_running = 1;
    slot->id = ++g_job_seq;
    slot->wp_id = wp_id;
    snprintf(slot->title, sizeof slot->title, "%s", title ? title : "");
    snprintf(slot->option_url, sizeof slot->option_url, "%s", url);
    snprintf(slot->host, sizeof slot->host, "%s", host ? host : "");
    snprintf(slot->fmt, sizeof slot->fmt, "%s", fmt && *fmt ? fmt : "");
    snprintf(slot->kind, sizeof slot->kind, "%s", kind && *kind ? kind : "game");
    /* filename carries the chosen edition id when it is numeric (the app
       sends option.filename through) */
    if (expected_filename && *expected_filename) {
        int allnum = 1;
        for (const char* p = expected_filename; *p; p++)
            if (*p < '0' || *p > '9') { allnum = 0; break; }
        if (allnum && strlen(expected_filename) < sizeof slot->edition)
            snprintf(slot->edition, sizeof slot->edition, "%s", expected_filename);
        else {
            safe_filename(expected_filename, slot->expected_filename, sizeof slot->expected_filename);
            if (!strchr(slot->expected_filename, '.')) slot->expected_filename[0] = 0;
        }
    }
    slot->started_ms = now_ms();
    slot->state = JS_NONE;
    snprintf(slot->message, sizeof slot->message, "Queued");
    int id = slot->id;
    if (pthread_create(&slot->thread, NULL, job_thread, slot) != 0) {
        slot->used = 0;
        slot->thread_running = 0;
        pthread_mutex_unlock(&g_jobs_lock);
        snprintf(err, errcap, "could not start download thread");
        return -1;
    }
    slot->thread_started = 1;
    pthread_detach(slot->thread);
    pthread_mutex_unlock(&g_jobs_lock);
    return id;
}

static cJSON* job_json_locked(job_t* j) {
    cJSON* o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "id", j->id);
    cJSON_AddNumberToObject(o, "wpId", j->wp_id);
    cJSON_AddStringToObject(o, "title", j->title);
    cJSON_AddStringToObject(o, "kind", j->kind);
    cJSON_AddStringToObject(o, "host", j->mirror[0] ? j->mirror : j->host);
    cJSON_AddStringToObject(o, "sourceHost", j->host);
    cJSON_AddStringToObject(o, "mirror", j->mirror);
    cJSON_AddStringToObject(o, "fmt", j->fmt);
    cJSON_AddStringToObject(o, "edition", j->edition);
    cJSON_AddStringToObject(o, "optionUrl", j->option_url);
    cJSON_AddStringToObject(o, "directUrl", j->direct_url);
    cJSON_AddStringToObject(o, "expectedFilename", j->expected_filename);
    const char* st = "idle";
    int code = j->state;
    if (code == JS_BROWSER) st = "browser";
    else if (code == JS_DOWNLOADING) st = "downloading";
    else if (code == JS_EXTRACTING) st = "extracting";
    else if (code == JS_DONE) st = "done";
    else if (code == JS_FAILED) st = "failed";
    else if (code == JS_CANCELLED) st = "cancelled";
    else if (code == JS_PAUSED) st = "paused";
    else if (code == JS_INSTALLING) st = "installing";
    cJSON_AddStringToObject(o, "state", st);
    cJSON_AddBoolToObject(o, "paused", j->paused != 0);
    cJSON_AddStringToObject(o, "browserUrl", j->browser_url);
    cJSON_AddNumberToObject(o, "browserNonce", j->browser_nonce);
    cJSON_AddStringToObject(o, "message", j->message);
    cJSON_AddStringToObject(o, "error", j->error);
    cJSON_AddNumberToObject(o, "got", (double)j->got);
    cJSON_AddNumberToObject(o, "total", (double)j->total);
    cJSON_AddStringToObject(o, "savedName", j->saved_name);
    cJSON_AddBoolToObject(o, "dialogOpened", j->dialog_opened != 0);
    cJSON_AddNumberToObject(o, "elapsedMs", (double)(now_ms() - j->started_ms));
    return o;
}

/* ------------------------------------------------------------------ catalogue refresh (on console)
   pspkg.com sits behind Cloudflare, so plain HTTP does not get its pages on
   the console. The refresh therefore reads the games-list pages the same way
   the download chain reads everything else: the app opens the list page in the
   in-app browser dialog, WebKit passes the challenge, and the list rows
   (<a href="/ps5/slug-123.html"> … <span class="gl-t">Real Name</span> …) are
   captured from the renderer's memory (capture_games_list in capture.c).
   Both lists are merged into the in-memory catalogue — slug-ish titles are
   repaired from the list names and new games are appended — then
   catalog.jsonl is rewritten. New games have no cover/editions until their
   pages are visited: their download page is still revealed by the normal
   download flow when picked. */

/* Write g_games to catalog.jsonl (caller holds g_cat_lock). */
static int save_catalog_file(void) {
    char tmp[400];
    snprintf(tmp, sizeof tmp, CATALOG_FILE ".tmp");
    FILE* f = fopen(tmp, "w");
    if (!f) {
        slog("catalog: cannot write " CATALOG_FILE " (errno %d)", errno);
        return -1;
    }
    char* esc = malloc(8192);
    if (!esc) { fclose(f); return -1; }
    for (int i = 0; i < g_ngames; i++) {
        const game_t* g = &g_games[i];
        fprintf(f, "{\"id\":%d,\"p\":%d,\"s\":\"", g->id, g->ps4 ? 1 : 0);
        json_escape(g->slug, esc, 4096); fputs(esc, f);
        fputs("\",\"t\":\"", f);
        json_escape(g->title, esc, 4096); fputs(esc, f);
        fputs("\",\"c\":\"", f);
        json_escape(g->cover, esc, 4096); fputs(esc, f);
        fputs("\",\"d\":\"", f);
        json_escape(g->date, esc, 4096); fputs(esc, f);
        fprintf(f, "\",\"ts\":%lld,\"f\":\"", g->ts);
        json_escape(g->fmt, esc, 4096); fputs(esc, f);
        fputs("\",\"tid\":\"", f);
        json_escape(g->tid, esc, 4096); fputs(esc, f);
        fputs("\",\"sz\":\"", f);
        json_escape(g->size, esc, 4096); fputs(esc, f);
        fputs("\",\"dev\":\"", f);
        json_escape(g->dev, esc, 4096); fputs(esc, f);
        fputs("\",\"pub\":\"", f);
        json_escape(g->pub, esc, 4096); fputs(esc, f);
        fputs("\",\"g\":\"", f);
        json_escape(g->genres, esc, 4096); fputs(esc, f);
        fprintf(f, "\",\"r\":%.2f,\"dl\":%d,\"h\":\"", g->rating, g->downloads);
        json_escape(g->hosts, esc, 4096); fputs(esc, f);
        fputs("\",\"desc\":\"", f);
        json_escape(g->desc, esc, 8192); fputs(esc, f);
        fputs("\",\"e\":[", f);
        for (int k = 0; k < g->nopts; k++) {
            const edition_t* e = &g->opts[k];
            fprintf(f, "%s{\"i\":%d,\"l\":\"", k ? "," : "", e->editionId);
            json_escape(e->label, esc, 4096); fputs(esc, f);
            fputs("\",\"tid\":\"", f);
            json_escape(e->tid, esc, 4096); fputs(esc, f);
            fputs("\",\"f\":\"", f);
            json_escape(e->fmt, esc, 4096); fputs(esc, f);
            fputs("\",\"v\":\"", f);
            json_escape(e->ver, esc, 4096); fputs(esc, f);
            fputs("\",\"r\":\"", f);
            json_escape(e->region, esc, 4096); fputs(esc, f);
            fputs("\"}", f);
        }
        fputs("]}\n", f);
    }
    free(esc);
    fclose(f);
    if (rename(tmp, CATALOG_FILE) != 0) {
        slog("catalog: rename %s failed (errno %d)", tmp, errno);
        return -1;
    }
    return 0;
}

static int crawl_compare_rows(const void* a, const void* b) {
    const pkg_list_row_t* ra = (const pkg_list_row_t*)a;
    const pkg_list_row_t* rb = (const pkg_list_row_t*)b;
    return ra->id - rb->id;
}

static int crawl_wait_opened(job_t* j, int seconds) {
    for (int i = 0; i < seconds * 5 && !j->cancel; i++) {
        if (j->dialog_opened) return 1;
        usleep(200000);
    }
    return j->dialog_opened != 0;
}

static void job_crawl_main(job_t* j) {
    g_crawl_running = 1;
    g_crawl_page = 0;
    g_crawl_pages = 2;
    g_crawl_total = g_ngames;
    g_crawl_err[0] = 0;
    pkg_list_row_t* rows5 = calloc(9000, sizeof(pkg_list_row_t));
    pkg_list_row_t* rows4 = calloc(9000, sizeof(pkg_list_row_t));
    int n5 = 0, n4 = 0;
    int added = 0, renamed = 0;
    char err[220] = "";
    if (!rows5 || !rows4) { snprintf(err, sizeof err, "out of memory"); goto done; }
    /* A refresh must also work when the catalogue was empty at boot (no
       catalog.jsonl anywhere): load_catalog then returned before allocating
       g_games, so the merge below would write through a NULL pointer. */
    pthread_mutex_lock(&g_cat_lock);
    if (!g_games) g_games = calloc(MAX_GAMES, sizeof(game_t));
    int have_games = g_games != NULL;
    pthread_mutex_unlock(&g_cat_lock);
    if (!have_games) { snprintf(err, sizeof err, "out of memory"); goto done; }

    /* 1. PS5 list in the browser dialog -> captured from renderer memory */
    job_browser_stage(j, "https://pspkg.com/ps5/ps5-games-list", "Connecting to pspkg.com - waiting for verification...");
    if (!crawl_wait_opened(j, 30)) slog("crawl: PS5 dialog not reported opened - capturing anyway");
    usleep(1200000);
    if (capture_games_list("https://pspkg.com/ps5/ps5-games-list", &j->cancel, 55, 0, rows5, 9000, &n5) != 0 || n5 < 50) {
        if (j->cancel) { snprintf(err, sizeof err, "cancelled"); goto done; }
        snprintf(err, sizeof err, "the pspkg PS5 games list could not be read from the browser (%d rows)", n5);
        goto done;
    }
    g_crawl_page = 1;
    job_phase(j, "PS5 list read - reading the PS4 list...");
    usleep(1000000);

    /* 2. PS4 list */
    if (j->cancel) { snprintf(err, sizeof err, "cancelled"); goto done; }
    job_browser_stage(j, "https://pspkg.com/ps4/ps4-games-list", "Reading the PS4 games list - waiting for verification...");
    if (!crawl_wait_opened(j, 30)) slog("crawl: PS4 dialog not reported opened - capturing anyway");
    usleep(1200000);
    if (capture_games_list("https://pspkg.com/ps4/ps4-games-list", &j->cancel, 55, 1, rows4, 9000, &n4) != 0 || n4 < 50) {
        if (j->cancel) { snprintf(err, sizeof err, "cancelled"); goto done; }
        /* keep the PS5 list: at least that half is refreshed */
        if (n4 > 0 && n4 < 50) n4 = 0;
        snprintf(g_crawl_err, sizeof g_crawl_err, "the PS4 games list could not be read from the browser (%d rows)", n4);
        n4 = 0;
    }
    g_crawl_page = 2;
    job_phase(j, "Updating the catalogue...");
    usleep(700000);

    /* 3. merge: repair slug-ish titles, append new games */
    pthread_mutex_lock(&g_cat_lock);
    for (int pi = 0; pi < 2; pi++) {
        pkg_list_row_t* rows = pi ? rows4 : rows5;
        int n = pi ? n4 : n5;
        if (n <= 0) continue;
        qsort(rows, (size_t)n, sizeof(pkg_list_row_t), crawl_compare_rows);
        for (int k = 0; k < n; k++) {
            int uid = pi ? 10000000 + rows[k].id : rows[k].id;
            game_t* g = find_uid(uid);
            if (g) {
                int gib = !g->title[0] || !strcasecmp(g->title, g->slug);
                if (gib && rows[k].name[0]) {
                    snprintf(g->title, sizeof g->title, "%s", rows[k].name);
                    renamed++;
                }
                if (rows[k].slug[0] && strcmp(g->slug, rows[k].slug) != 0)
                    snprintf(g->slug, sizeof g->slug, "%s", rows[k].slug);
            } else if (g_ngames < MAX_GAMES) {
                g = &g_games[g_ngames++];
                memset(g, 0, sizeof *g);
                g->id = rows[k].id;
                g->ps4 = pi;
                g->uid = uid;
                snprintf(g->slug, sizeof g->slug, "%s", rows[k].slug);
                if (rows[k].name[0]) snprintf(g->title, sizeof g->title, "%s", rows[k].name);
                else {
                    snprintf(g->title, sizeof g->title, "%s", rows[k].slug);
                    for (int c = 0; g->title[c]; c++) {
                        if (g->title[c] == '-' || g->title[c] == '_') g->title[c] = ' ';
                        else if (c == 0 || g->title[c - 1] == ' ') g->title[c] = (char)toupper((unsigned char)g->title[c]);
                    }
                }
                added++;
            }
        }
    }
    g_crawl_total = g_ngames;
    pthread_mutex_unlock(&g_cat_lock);
    slog("crawl: merged - %d new, %d titles repaired (total %d)", added, renamed, g_ngames);

    /* 4. persist */
    pthread_mutex_lock(&g_cat_lock);
    if (save_catalog_file() != 0) {
        snprintf(err, sizeof err, "catalogue updated in memory but could not save " CATALOG_FILE);
    }
    pthread_mutex_unlock(&g_cat_lock);

done:
    if (j->cancel) {
        snprintf(err, sizeof err, "cancelled");
    } else if (!err[0]) {
        pthread_mutex_lock(&g_jobs_lock);
        snprintf(j->message, sizeof j->message, "Catalogue refreshed - %d games (%d new)", g_ngames, added);
        pthread_mutex_unlock(&g_jobs_lock);
    }
    free(rows5);
    free(rows4);
    g_crawl_running = 0;
    if (err[0]) {
        snprintf(g_crawl_err, sizeof g_crawl_err, "%s", err);
        job_fail(j, err);
    } else {
        pthread_mutex_lock(&g_jobs_lock);
        j->state = JS_DONE;
        pthread_mutex_unlock(&g_jobs_lock);
    }
}

/* ------------------------------------------------------------------ http api helpers */

static void send_all_fd(int fd, const char* buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, buf + off, len - off, 0);
        if (n <= 0) break;
        off += (size_t)n;
    }
}

static void respond(int fd, int status, const char* ctype, const char* body, size_t len) {
    char head[400];
    int hl = snprintf(head, sizeof head,
                      "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: close\r\n"
                      "Cache-Control: no-store\r\n\r\n",
                      status, status == 200 ? "OK" : (status == 404 ? "Not Found" : "Error"), ctype, len);
    send_all_fd(fd, head, (size_t)hl);
    if (len && body) send_all_fd(fd, body, len);
}

static void respond_json(int fd, int status, cJSON* root) {
    char* s = cJSON_PrintUnformatted(root);
    respond(fd, status, "application/json", s ? s : "{}", s ? strlen(s) : 2);
    free(s);
}

static void respond_err(int fd, int status, const char* msg) {
    cJSON* o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "error", msg ? msg : "error");
    respond_json(fd, status, o);
    cJSON_Delete(o);
}

static const char* js(cJSON* o, const char* k) {
    cJSON* v = cJSON_GetObjectItem(o, k);
    return (v && cJSON_IsString(v) && v->valuestring) ? v->valuestring : "";
}
static int ji(cJSON* o, const char* k, int def) {
    cJSON* v = cJSON_GetObjectItem(o, k);
    return (v && cJSON_IsNumber(v)) ? v->valueint : def;
}

static char* query_param(const char* query, const char* key, char* out, size_t cap) {
    out[0] = 0;
    if (!query) return out;
    size_t kl = strlen(key);
    const char* p = query;
    while (p && *p) {
        if (!strncmp(p, key, kl) && p[kl] == '=') {
            const char* v = p + kl + 1;
            const char* e = strchr(v, '&');
            size_t n = e ? (size_t)(e - v) : strlen(v);
            if (n >= cap) n = cap - 1;
            memcpy(out, v, n);
            out[n] = 0;
            char dec[1024];
            url_decode(out, dec, sizeof dec);
            snprintf(out, cap, "%s", dec);
            return out;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return out;
}

static void get_space(long long* freeb, long long* totalb) {
    *freeb = 0;
    *totalb = 0;
    struct statvfs s;
    if (statvfs(DATA_ROOT, &s) == 0) {
        *totalb = (long long)s.f_blocks * (long long)s.f_frsize;
        *freeb = (long long)s.f_bavail * (long long)s.f_frsize;
    }
}

static int cat_match(const game_t* g, int cat) {
    if (cat == 1) return !g->ps4;
    if (cat == 2) return g->ps4;
    if (cat >= 100) {
        int idx = cat - 100;
        int i = 0;
        for (const char* const* n = CAT_GENRES; *n; n++, i++)
            if (i == idx) return contains_ci(g->genres, *n);
        return 0;
    }
    return 1;
}

static int q_match(const game_t* g, const char* q) {
    if (!q || !*q) return 1;
    /* every word must appear (case-insensitive) in title / dev / pub / genres / tid / slug */
    char hay[600];
    snprintf(hay, sizeof hay, "%s %s %s %s %s %s", g->title, g->dev, g->pub, g->genres, g->tid, g->slug);
    char words[256];
    snprintf(words, sizeof words, "%s", q);
    char* save = NULL;
    for (char* w = strtok_r(words, " ", &save); w; w = strtok_r(NULL, " ", &save)) {
        if (!contains_ci(hay, w)) return 0;
    }
    return 1;
}

typedef struct { const game_t* g; } gptr_t;
static int cmp_games_az(const void* a, const void* b) {
    const game_t* ga = ((const gptr_t*)a)->g;
    const game_t* gb = ((const gptr_t*)b)->g;
    int r = strcasecmp(ga->title, gb->title);
    if (r) return r;
    return ga->uid - gb->uid;
}
static int cmp_games_za(const void* a, const void* b) { return -cmp_games_az(a, b); }
static int cmp_games_new(const void* a, const void* b) {
    const game_t* ga = ((const gptr_t*)a)->g;
    const game_t* gb = ((const gptr_t*)b)->g;
    if (ga->ts != gb->ts) return ga->ts < gb->ts ? 1 : -1;
    return gb->uid - ga->uid;
}

/* ------------------------------------------------------------------ api */

static void api_catalog(int fd, const char* query) {
    pthread_mutex_lock(&g_cat_lock);
    char cats[16], sorts[16], offs[16], lims[16], qs[256];
    query_param(query, "cat", cats, sizeof cats);
    query_param(query, "sort", sorts, sizeof sorts);
    query_param(query, "offset", offs, sizeof offs);
    query_param(query, "limit", lims, sizeof lims);
    query_param(query, "q", qs, sizeof qs);
    int cat = atoi(cats);
    int offset = atoi(offs);
    int limit = atoi(lims);
    if (limit <= 0 || limit > 60) limit = 60;
    if (offset < 0) offset = 0;
    if (!g_games || g_ngames <= 0) {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "total", 0);
        cJSON_AddItemToObject(o, "items", cJSON_CreateArray());
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        pthread_mutex_unlock(&g_cat_lock);
        return;
    }
    /* filter + sort a pointer array (a full game_t copy would be tens of MB) */
    gptr_t* view = malloc(sizeof(gptr_t) * (size_t)(g_ngames > 0 ? g_ngames : 1));
    if (!view) { pthread_mutex_unlock(&g_cat_lock); respond_err(fd, 500, "out of memory"); return; }
    int n = 0;
    for (int i = 0; i < g_ngames; i++) {
        if (!cat_match(&g_games[i], cat)) continue;
        if (!q_match(&g_games[i], qs)) continue;
        view[n++].g = &g_games[i];
    }
    if (!strcmp(sorts, "az")) qsort(view, (size_t)n, sizeof(gptr_t), cmp_games_az);
    else if (!strcmp(sorts, "za")) qsort(view, (size_t)n, sizeof(gptr_t), cmp_games_za);
    else qsort(view, (size_t)n, sizeof(gptr_t), cmp_games_new);

    cJSON* o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "total", n);
    cJSON* arr = cJSON_CreateArray();
    for (int i = offset; i < n && i < offset + limit; i++) {
        const game_t* g = view[i].g;
        cJSON* it = cJSON_CreateObject();
        cJSON_AddNumberToObject(it, "id", g->uid);
        cJSON_AddNumberToObject(it, "media", g->uid);
        cJSON_AddStringToObject(it, "title", g->title);
        cJSON_AddStringToObject(it, "date", g->date);
        cJSON_AddStringToObject(it, "fmt", g->fmt[0] ? g->fmt : (g->ps4 ? "PKG" : "FPKG"));
        cJSON_AddStringToObject(it, "hosts", g->hosts);
        cJSON_AddBoolToObject(it, "ready", 0);
        cJSON_AddItemToArray(arr, it);
    }
    free(view);
    cJSON_AddItemToObject(o, "items", arr);
    respond_json(fd, 200, o);
    cJSON_Delete(o);
    pthread_mutex_unlock(&g_cat_lock);
}

static void api_categories(int fd) {
    pthread_mutex_lock(&g_cat_lock);
    cJSON* o = cJSON_CreateObject();
    cJSON* items = cJSON_CreateArray();
    int n_all = 0, n_ps5 = 0, n_ps4 = 0;
    for (int i = 0; i < g_ngames; i++) {
        n_all++;
        if (g_games[i].ps4) n_ps4++;
        else n_ps5++;
    }
    struct { int id; const char* name; int count; } base[3] = {
        {0, "All Games", n_all}, {1, "PS5", n_ps5}, {2, "PS4", n_ps4}};
    for (int i = 0; i < 3; i++) {
        cJSON* it = cJSON_CreateObject();
        cJSON_AddNumberToObject(it, "id", base[i].id);
        cJSON_AddStringToObject(it, "name", base[i].name);
        cJSON_AddNumberToObject(it, "count", base[i].count);
        cJSON_AddItemToArray(items, it);
    }
    for (int gi = 0; CAT_GENRES[gi]; gi++) {
        int cnt = 0;
        for (int i = 0; i < g_ngames; i++)
            if (contains_ci(g_games[i].genres, CAT_GENRES[gi])) cnt++;
        if (cnt < 40) continue;
        cJSON* it = cJSON_CreateObject();
        cJSON_AddNumberToObject(it, "id", 100 + gi);
        cJSON_AddStringToObject(it, "name", CAT_GENRES[gi]);
        cJSON_AddNumberToObject(it, "count", cnt);
        cJSON_AddItemToArray(items, it);
    }
    cJSON_AddItemToObject(o, "items", items);
    respond_json(fd, 200, o);
    cJSON_Delete(o);
    pthread_mutex_unlock(&g_cat_lock);
}

static void api_game(int fd, int uid) {
    pthread_mutex_lock(&g_cat_lock);
    game_t* g = find_uid(uid);
    if (!g) { pthread_mutex_unlock(&g_cat_lock); respond_err(fd, 404, "no such game"); return; }
    char dl_url[400];
    snprintf(dl_url, sizeof dl_url, PSPKG_BASE "/%s/download-%s-%d.html", g->ps4 ? "ps4" : "ps5", g->slug, g->id);
    cJSON* o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "id", g->uid);
    cJSON_AddNumberToObject(o, "media", g->uid);
    cJSON_AddBoolToObject(o, "installed", 0);
    cJSON_AddStringToObject(o, "title", g->title);
    cJSON_AddStringToObject(o, "date", g->date);
    /* formats list (unique) */
    char formats[120] = "";
    for (int i = 0; i < g->nopts; i++) {
        if (!g->opts[i].fmt[0]) continue;
        if (strstr(formats, g->opts[i].fmt)) continue;
        if (formats[0] && strlen(formats) + strlen(g->opts[i].fmt) + 4 < sizeof formats)
            strcat(formats, " / ");
        if (strlen(formats) + strlen(g->opts[i].fmt) + 1 < sizeof formats) strcat(formats, g->opts[i].fmt);
    }
    if (!formats[0]) snprintf(formats, sizeof formats, "%s", g->ps4 ? "PKG" : "FPKG");
    cJSON_AddStringToObject(o, "formats", formats);
    cJSON_AddStringToObject(o, "cover", g->cover);
    cJSON_AddStringToObject(o, "source", "pspkg.com");
    cJSON_AddStringToObject(o, "developer", g->dev);
    cJSON_AddStringToObject(o, "publisher", g->pub);
    cJSON_AddStringToObject(o, "genres", g->genres);
    cJSON_AddStringToObject(o, "description", g->desc);
    cJSON_AddStringToObject(o, "titleId", g->tid);
    cJSON_AddStringToObject(o, "size", g->size);
    cJSON_AddNumberToObject(o, "rating", g->rating);
    cJSON_AddStringToObject(o, "hosts", g->hosts);
    cJSON* opts = cJSON_CreateArray();
    if (g->nopts > 0) {
        for (int i = 0; i < g->nopts; i++) {
            edition_t* e = &g->opts[i];
            cJSON* it = cJSON_CreateObject();
            cJSON_AddStringToObject(it, "url", dl_url);
            cJSON_AddStringToObject(it, "label", e->label[0] ? e->label : "Download");
            cJSON_AddStringToObject(it, "host", "pspkg.com");
            cJSON_AddStringToObject(it, "kind", "game");
            cJSON_AddStringToObject(it, "fmt", e->fmt[0] ? e->fmt : (g->fmt[0] ? g->fmt : (g->ps4 ? "PKG" : "FPKG")));
            cJSON_AddStringToObject(it, "titleId", e->tid[0] ? e->tid : g->tid);
            cJSON_AddStringToObject(it, "version", e->ver);
            cJSON_AddStringToObject(it, "region", e->region);
            cJSON_AddStringToObject(it, "size", g->size);
            char fn[24];
            snprintf(fn, sizeof fn, "%d", e->editionId);
            cJSON_AddStringToObject(it, "filename", e->editionId ? fn : "");
            cJSON_AddBoolToObject(it, "mirror", 0);
            cJSON_AddItemToArray(opts, it);
        }
    } else {
        cJSON* it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, "url", dl_url);
        cJSON_AddStringToObject(it, "label", "Download (all editions)");
        cJSON_AddStringToObject(it, "host", "pspkg.com");
        cJSON_AddStringToObject(it, "kind", "game");
        cJSON_AddStringToObject(it, "fmt", g->fmt[0] ? g->fmt : (g->ps4 ? "PKG" : "FPKG"));
        cJSON_AddStringToObject(it, "titleId", g->tid);
        cJSON_AddStringToObject(it, "version", "");
        cJSON_AddStringToObject(it, "region", "");
        cJSON_AddStringToObject(it, "size", g->size);
        cJSON_AddStringToObject(it, "filename", "");
        cJSON_AddBoolToObject(it, "mirror", 0);
        cJSON_AddItemToArray(opts, it);
    }
    cJSON_AddItemToObject(o, "options", opts);
    respond_json(fd, 200, o);
    cJSON_Delete(o);
    pthread_mutex_unlock(&g_cat_lock);
}

static void api_cover(int fd, int uid) {
    pthread_mutex_lock(&g_cat_lock);
    game_t* g = find_uid(uid);
    char cover[300] = "";
    if (g) snprintf(cover, sizeof cover, "%s", g->cover);
    pthread_mutex_unlock(&g_cat_lock);
    if (!cover[0]) { respond_err(fd, 404, "no cover"); return; }
    char path[300];
    snprintf(path, sizeof path, COVERS_DIR "/%d.bin", uid);
    struct stat st;
    if (stat(path, &st) == 0 && st.st_size > 64) {
        FILE* f = fopen(path, "rb");
        if (f) {
            size_t sz = (size_t)st.st_size;
            char* buf = malloc(sz);
            if (buf) {
                if (fread(buf, 1, sz, f) == sz) respond(fd, 200, "image/webp", buf, sz);
                else respond_err(fd, 500, "cover read failed");
                free(buf);
                fclose(f);
                return;
            }
            fclose(f);
        }
    }
    /* fetch it */
    membuf_t m;
    membuf_init(&m, 8 * 1024 * 1024);
    long status = 0;
    char eff[1500] = {0}, eb[CURL_ERROR_SIZE] = {0};
    CURLcode rc = http_get_mem(cover, NULL, &m, &status, 20, "Accept: image/avif,image/webp,image/*,*/*;q=0.8", NULL,
                               NULL, eff, sizeof eff, eb, sizeof eb);
    if (rc != CURLE_OK || status != 200 || !m.data || m.len < 64) {
        slog("cover %d: fetch failed rc=%d st=%ld (%.120s)", uid, (int)rc, status, cover);
        free(m.data);
        respond_err(fd, 404, "cover not available");
        return;
    }
    FILE* f = fopen(path, "wb");
    if (f) { fwrite(m.data, 1, m.len, f); fclose(f); }
    respond(fd, 200, "image/webp", m.data, m.len);
    free(m.data);
}

static void api_library(int fd) {
    cJSON* o = cJSON_CreateObject();
    cJSON* files = cJSON_CreateArray();
    DIR* d = opendir(DL_DIR);
    if (d) {
        struct dirent* e;
        while ((e = readdir(d))) {
            if (e->d_name[0] == '.') continue;
            if (strstr(e->d_name, ".part")) continue;
            char p[600];
            snprintf(p, sizeof p, DL_DIR "/%s", e->d_name);
            struct stat st;
            if (stat(p, &st) != 0 || !S_ISREG(st.st_mode)) continue;
            cJSON* it = cJSON_CreateObject();
            cJSON_AddStringToObject(it, "name", e->d_name);
            cJSON_AddStringToObject(it, "dir", "downloads");
            cJSON_AddNumberToObject(it, "size", (double)st.st_size);
            cJSON_AddItemToArray(files, it);
        }
        closedir(d);
    }
    cJSON_AddItemToObject(o, "files", files);
    respond_json(fd, 200, o);
    cJSON_Delete(o);
}

/* ------------------------------------------------------------------ auto update
   The service checks the GitHub releases feed for DoctorXGR/pspkg-store and
   reports a newer release (with its release notes) to the app through
   /api/status. Nothing is downloaded until the user confirms in the app:
   POST /api/update/install downloads the PspkgStore-PPSA99423-vX.zip asset
   and unpacks it into /data/pspkgstore/update/stage/PPSA99423. The app
   notices state=ready in /api/status, streams updater.elf to elfldr, and the
   updater swaps the package in and relaunches the title. */

#define UPDATE_API_URL "https://api.github.com/repos/DoctorXGR/pspkg-store/releases/latest"
#define UPDATE_WEB_URL "https://github.com/DoctorXGR/pspkg-store/releases/latest"
#define UPDATE_ATOM_URL "https://github.com/DoctorXGR/pspkg-store/releases.atom"
#define UPDATE_EXPANDED_URL "https://github.com/DoctorXGR/pspkg-store/releases/expanded_assets/%s"
#define UPDATE_RELEASE_BASE "https://github.com/DoctorXGR/pspkg-store/releases/download"
#define UPDATE_ASSET_PREFIX "PspkgStore-PPSA99423-"
#define UPDATE_NOTES_MAX 8192

static pthread_mutex_t g_upd_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_upd_state[24] = "idle";
static char g_upd_version[64] = "";
static char g_upd_message[200] = "";
static char g_upd_notes[UPDATE_NOTES_MAX] = "";
static char g_upd_asset_url[600] = "";
static char g_upd_asset_name[200] = "";
static double g_upd_asset_size = 0;
static double g_upd_got = 0, g_upd_total = 0;
static volatile int g_upd_running = 0;

static void update_set_state(const char* state, const char* version, const char* msg) {
    pthread_mutex_lock(&g_upd_lock);
    if (state) snprintf(g_upd_state, sizeof g_upd_state, "%s", state);
    if (version != NULL) snprintf(g_upd_version, sizeof g_upd_version, "%s", version);
    if (msg != NULL) snprintf(g_upd_message, sizeof g_upd_message, "%s", msg);
    pthread_mutex_unlock(&g_upd_lock);
}

static void update_set_progress(double got, double total) {
    pthread_mutex_lock(&g_upd_lock);
    g_upd_got = got;
    if (total > 0) g_upd_total = total;
    pthread_mutex_unlock(&g_upd_lock);
}

static void update_json_fields(cJSON* o) {
    pthread_mutex_lock(&g_upd_lock);
    cJSON_AddStringToObject(o, "state", g_upd_state);
    cJSON_AddStringToObject(o, "version", g_upd_version);
    cJSON_AddStringToObject(o, "message", g_upd_message);
    cJSON_AddStringToObject(o, "notes", g_upd_notes);
    cJSON_AddNumberToObject(o, "got", g_upd_got);
    cJSON_AddNumberToObject(o, "total", g_upd_total);
    pthread_mutex_unlock(&g_upd_lock);
    cJSON_AddStringToObject(o, "current", SVC_VERSION);
}

static int update_parse_ver(const char* s, int v[3]) {
    v[0] = v[1] = v[2] = 0;
    if (!s) return 0;
    while (*s && !isdigit((unsigned char)*s)) s++;
    if (!*s) return 0;
    return sscanf(s, "%d.%d.%d", &v[0], &v[1], &v[2]) >= 1;
}

static int update_ver_cmp(const char* a, const char* b) {
    int va[3] = {0, 0, 0}, vb[3] = {0, 0, 0};
    update_parse_ver(a, va);
    update_parse_ver(b, vb);
    for (int i = 0; i < 3; i++)
        if (va[i] != vb[i]) return va[i] < vb[i] ? -1 : 1;
    return 0;
}

static void update_trim(char* s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t'))
        s[--n] = 0;
    char* p = s;
    while (*p == ' ' || *p == '\t') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
}

static int update_read_small(const char* path, char* out, size_t cap) {
    out[0] = 0;
    FILE* f = fopen(path, "r");
    if (!f) return -1;
    size_t n = fread(out, 1, cap - 1, f);
    out[n] = 0;
    fclose(f);
    update_trim(out);
    return out[0] ? 0 : -1;
}

static void update_rm_rf(const char* path) {
    struct stat st;
    if (stat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR* d = opendir(path);
        if (d) {
            struct dirent* e;
            while ((e = readdir(d))) {
                if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
                char child[600];
                snprintf(child, sizeof child, "%s/%s", path, e->d_name);
                update_rm_rf(child);
            }
            closedir(d);
        }
        rmdir(path);
    } else {
        unlink(path);
    }
}

static void update_cleanup_stage(void) {
    update_rm_rf(UPDATE_DIR "/stage");
    unlink(UPDATE_DIR "/latest.zip");
    unlink(UPDATE_DIR "/latest.zip.part");
    unlink(UPDATE_DIR "/applied");
}

/* Self-update package (PspkgStore-PPSA99423-vX.zip): extract every regular
   file under PPSA99423/ into stage_dir, preserving the folder layout
   (sce_module/, sce_sys/). Paths are validated: no absolute paths, no
   backslashes, no '..' components. The zip stays untouched. */
static int extract_update_zip(const char* zip_path, const char* stage_dir, char* err, size_t errcap) {
    if (err && errcap) err[0] = 0;
    struct archive* a = archive_read_new();
    if (!a) { snprintf(err, errcap, "out of memory"); return -1; }
    archive_read_support_filter_all(a);
    archive_read_support_format_zip(a);
    if (archive_read_open_filename(a, zip_path, 256 * 1024) != ARCHIVE_OK) {
        const char* ae = archive_error_string(a);
        snprintf(err, errcap, "cannot open update zip: %s", ae ? ae : "bad archive");
        archive_read_free(a);
        return -1;
    }
    unsigned char* buf = malloc(131072);
    if (!buf) {
        snprintf(err, errcap, "out of memory");
        archive_read_close(a);
        archive_read_free(a);
        return -1;
    }
    int files = 0, ret = 0, rc = ARCHIVE_OK;
    struct archive_entry* entry = NULL;
    while ((rc = archive_read_next_header(a, &entry)) == ARCHIVE_OK) {
        const char* pathname = archive_entry_pathname(entry);
        if (!pathname) continue;
        while (pathname[0] == '.' && pathname[1] == '/') pathname += 2;
        if (archive_entry_filetype(entry) != AE_IFREG) continue;
        if (strncmp(pathname, "PPSA99423/", 10) != 0) continue;
        int bad = pathname[0] == '/' || strchr(pathname, '\\') != NULL || strchr(pathname, ':') != NULL;
        const char* p = pathname;
        while (!bad && *p) {
            const char* seg = p;
            while (*p && *p != '/') p++;
            size_t sl = (size_t)(p - seg);
            if (sl == 0 || (sl == 2 && seg[0] == '.' && seg[1] == '.')) bad = 1;
            if (*p == '/') p++;
        }
        if (bad || strlen(pathname) > 240) {
            snprintf(err, errcap, "unsafe path in update zip");
            ret = -1;
            break;
        }
        char dest[700];
        snprintf(dest, sizeof dest, "%s/%s", stage_dir, pathname);
        char dir[700];
        snprintf(dir, sizeof dir, "%s", dest);
        char* slash = strrchr(dir, '/');
        if (slash) { *slash = 0; mkdir_p(dir); }
        char part[740];
        snprintf(part, sizeof part, "%s.part", dest);
        int fd = open(part, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd < 0) {
            snprintf(err, errcap, "cannot write %s (%d)", part, errno);
            ret = -1;
            break;
        }
        ssize_t n;
        int wfail = 0;
        while ((n = archive_read_data(a, buf, 131072)) > 0) {
            ssize_t off = 0;
            while (off < n) {
                ssize_t w = write(fd, buf + off, (size_t)(n - off));
                if (w <= 0) {
                    if (errno == EINTR) continue;
                    wfail = 1;
                    break;
                }
                off += w;
            }
            if (wfail) break;
        }
        if (n >= 0 && !wfail) fsync(fd);
        close(fd);
        if (n < 0 || wfail) {
            unlink(part);
            snprintf(err, errcap, "extract failed for %s", pathname);
            ret = -1;
            break;
        }
        unlink(dest);
        if (rename(part, dest) != 0) {
            unlink(part);
            snprintf(err, errcap, "rename failed for %s (%d)", dest, errno);
            ret = -1;
            break;
        }
        files++;
    }
    if (ret == 0) {
        if (rc != ARCHIVE_EOF && rc != ARCHIVE_OK) {
            const char* ae = archive_error_string(a);
            snprintf(err, errcap, "archive error: %s", ae ? ae : "corrupt update zip");
            ret = -1;
        } else if (files == 0) {
            snprintf(err, errcap, "update zip has no PPSA99423 files");
            ret = -1;
        }
    }
    free(buf);
    archive_read_close(a);
    archive_read_free(a);
    return ret;
}

/* An announced release (state "available") is remembered on disk across
   service restarts: the app can already be showing the update prompt when the
   service restarts, and confirming afterwards used to fail with "no update
   ready to install" because the in-memory announcement was gone. Returns 1
   when an announcement was restored. */
#define UPDATE_PENDING_FILE UPDATE_DIR "/pending.json"

static void update_pending_save(void) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return;
    pthread_mutex_lock(&g_upd_lock);
    cJSON_AddStringToObject(o, "version", g_upd_version);
    cJSON_AddStringToObject(o, "url", g_upd_asset_url);
    cJSON_AddStringToObject(o, "name", g_upd_asset_name);
    cJSON_AddNumberToObject(o, "size", g_upd_asset_size);
    cJSON_AddStringToObject(o, "notes", g_upd_notes);
    pthread_mutex_unlock(&g_upd_lock);
    char* s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (!s) return;
    mkdir_p(UPDATE_DIR);
    FILE* f = fopen(UPDATE_PENDING_FILE, "w");
    if (f) {
        fputs(s, f);
        fflush(f);
        fsync(fileno(f));
        fclose(f);
    }
    free(s);
}

static void update_pending_clear(void) { unlink(UPDATE_PENDING_FILE); }

static int update_restore_pending(void) {
    size_t cap = UPDATE_NOTES_MAX + 4096;
    char* buf = (char*)malloc(cap);
    if (!buf) return 0;
    FILE* f = fopen(UPDATE_PENDING_FILE, "r");
    if (!f) { free(buf); return 0; }
    size_t n = fread(buf, 1, cap - 1, f);
    fclose(f);
    buf[n] = 0;
    cJSON* o = cJSON_ParseWithLength(buf, n);
    free(buf);
    if (!o) { unlink(UPDATE_PENDING_FILE); return 0; }
    const char* ver = js(o, "version");
    const char* url = js(o, "url");
    const char* name = js(o, "name");
    const char* notes = js(o, "notes");
    cJSON* sz = cJSON_GetObjectItemCaseSensitive(o, "size");
    double size = (sz && cJSON_IsNumber(sz)) ? sz->valuedouble : 0;
    int ok = 0;
    if (ver && *ver && url && *url && update_ver_cmp(ver, SVC_VERSION) > 0) {
        pthread_mutex_lock(&g_upd_lock);
        snprintf(g_upd_asset_url, sizeof g_upd_asset_url, "%s", url);
        snprintf(g_upd_asset_name, sizeof g_upd_asset_name, "%s", name ? name : "");
        g_upd_asset_size = size;
        snprintf(g_upd_notes, sizeof g_upd_notes, "%s", notes ? notes : "");
        g_upd_got = 0;
        g_upd_total = size;
        pthread_mutex_unlock(&g_upd_lock);
        update_set_state("available", ver, "Update available");
        ok = 1;
    } else {
        unlink(UPDATE_PENDING_FILE);
    }
    cJSON_Delete(o);
    return ok;
}

static size_t update_write_cb(char* d, size_t a, size_t b, void* u) {
    return fwrite(d, a, b, (FILE*)u);
}

typedef struct {
    long long start_ms;
    long long last_ms;
    long long last_now;
} upd_wd_t;

static int update_progress_cb(void* u, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal,
                              curl_off_t ulnow) {
    upd_wd_t* w = (upd_wd_t*)u;
    (void)ultotal;
    (void)ulnow;
    update_set_progress((double)dlnow, (double)dltotal);
    if (!w) return 0;
    long long now = now_ms();
    if ((long long)dlnow != w->last_now) {
        w->last_now = (long long)dlnow;
        w->last_ms = now;
    }
    /* On the console CURLOPT_TIMEOUT has been seen not to fire on a stalled
       TLS transfer. Abort an update download that makes no progress for 60s
       or runs past 10 minutes, instead of wedging the update overlay. */
    if (now - w->start_ms > 600000LL) return 1;
    if (now - w->last_ms > 60000LL) return 1;
    return 0;
}

/* GET a URL into a fresh response buffer. accept is a full Accept header line
   (or NULL). final_url receives the effective URL after redirects, err gets a
   human-readable transport failure reason. Used by the release check only. */
static int update_http_get(const char* url, const char* accept, const char* ua, char** out, size_t* outlen,
                           long* status, size_t maxbytes, char* final_url, size_t final_cap, char* err,
                           size_t errcap) {
    *out = NULL;
    if (outlen) *outlen = 0;
    if (status) *status = 0;
    if (final_url && final_cap) final_url[0] = 0;
    if (err && errcap) err[0] = 0;
    CURL* c = curl_new();
    if (!c) {
        if (err && errcap) snprintf(err, errcap, "curl init failed");
        return -1;
    }
    struct curl_blob blob = {(void*)orbit_ca_pem, orbit_ca_pem_len, CURL_BLOB_COPY};
    curl_easy_setopt(c, CURLOPT_CAINFO_BLOB, &blob);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(c, CURLOPT_USERAGENT, (ua && *ua) ? ua : UA_DEFAULT);
    struct curl_slist* hdr = NULL;
    if (accept && *accept) hdr = curl_slist_append(hdr, accept);
    if (hdr) curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 6L);
    char ebuf[CURL_ERROR_SIZE];
    ebuf[0] = 0;
    curl_easy_setopt(c, CURLOPT_ERRORBUFFER, ebuf);
    membuf_t m;
    memset(&m, 0, sizeof m);
    m.max = maxbytes ? maxbytes : 2 * 1024 * 1024;
    m.data = malloc(16384);
    if (!m.data) {
        curl_slist_free_all(hdr);
        curl_dispose(c);
        if (err && errcap) snprintf(err, errcap, "out of memory");
        return -1;
    }
    m.cap = 16384;
    m.data[0] = 0;
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, mem_write);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &m);
    CURLcode rc = curl_easy_perform(c);
    if (rc == CURLE_COULDNT_RESOLVE_HOST) {
        /* Console DNS cannot resolve GitHub: retry pinned to the DoH-resolved
           addresses (the same fallback the catalogue fetches already use). */
        int dn = 0;
        struct curl_slist* pin = pkg_doh_pin(url, &dn);
        if (pin) {
            m.len = 0;
            m.data[0] = 0;
            ebuf[0] = 0;
            curl_easy_setopt(c, CURLOPT_RESOLVE, pin);
            rc = curl_easy_perform(c);
            curl_easy_setopt(c, CURLOPT_RESOLVE, NULL);
            curl_slist_free_all(pin);
        }
    }
    long st = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &st);
    char* eff = NULL;
    curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &eff);
    if (final_url && final_cap) snprintf(final_url, final_cap, "%s", eff ? eff : "");
    curl_slist_free_all(hdr);
    curl_dispose(c);
    if (status) *status = st;
    if (rc != CURLE_OK) {
        if (err && errcap)
            snprintf(err, errcap, "%s%s%s", curl_easy_strerror(rc), ebuf[0] ? " - " : "", ebuf);
        free(m.data);
        if (outlen) *outlen = 0;
        return -1;
    }
    *out = m.data;
    if (outlen) *outlen = m.len;
    return 0;
}

static int update_download(const char* url, const char* path, long* out_status, char* err, size_t errcap) {
    if (out_status) *out_status = 0;
    if (err && errcap) err[0] = 0;
    FILE* f = fopen(path, "wb");
    if (!f) {
        if (err && errcap) snprintf(err, errcap, "cannot write update file");
        return -1;
    }
    CURL* c = curl_new();
    if (!c) {
        fclose(f);
        if (err && errcap) snprintf(err, errcap, "curl init failed");
        return -1;
    }
    struct curl_blob blob = {(void*)orbit_ca_pem, orbit_ca_pem_len, CURL_BLOB_COPY};
    curl_easy_setopt(c, CURLOPT_CAINFO_BLOB, &blob);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(c, CURLOPT_USERAGENT, UA_DEFAULT);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 600L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, update_write_cb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, f);
    char cebuf[CURL_ERROR_SIZE];
    cebuf[0] = 0;
    curl_easy_setopt(c, CURLOPT_ERRORBUFFER, cebuf);
    upd_wd_t wd;
    wd.start_ms = wd.last_ms = now_ms();
    wd.last_now = -1;
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, update_progress_cb);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, &wd);
    CURLcode rc = curl_easy_perform(c);
    if (rc == CURLE_COULDNT_RESOLVE_HOST) {
        /* DNS blocked for github.com/release hosts: retry pinned to DoH IPs. */
        int dn = 0;
        struct curl_slist* pin = pkg_doh_pin(url, &dn);
        if (pin) {
            fseek(f, 0, SEEK_SET);
            if (ftruncate(fileno(f), 0) != 0) { /* best effort */ }
            cebuf[0] = 0;
            wd.last_ms = now_ms();
            wd.last_now = -1;
            curl_easy_setopt(c, CURLOPT_RESOLVE, pin);
            rc = curl_easy_perform(c);
            curl_easy_setopt(c, CURLOPT_RESOLVE, NULL);
            curl_slist_free_all(pin);
        }
    }
    long st = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &st);
    curl_dispose(c);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    if (out_status) *out_status = st;
    if (rc != CURLE_OK) {
        if (err && errcap)
            snprintf(err, errcap, "%s%s%s", rc == CURLE_ABORTED_BY_CALLBACK ? "transfer stalled" : curl_easy_strerror(rc),
                     cebuf[0] ? " - " : "", cebuf);
        return -1;
    }
    return 0;
}

/* A usable response: HTTP 200, or a successful non-HTTP fetch (file:// test
   feed in update.conf, where the status code stays 0 while the body arrives). */
static int update_resp_ok(long status, const char* body, size_t blen) {
    if (!body || blen == 0) return 0;
    return status == 200 || status == 0;
}

static void update_unescape_html(const char* in, size_t n, char* out, size_t cap) {
    if (!out || cap == 0) return;
    size_t o = 0;
    for (size_t i = 0; i < n && o + 1 < cap;) {
        if (in[i] == '&') {
            if (i + 4 <= n && !strncmp(in + i, "&lt;", 4)) { out[o++] = '<'; i += 4; continue; }
            if (i + 4 <= n && !strncmp(in + i, "&gt;", 4)) { out[o++] = '>'; i += 4; continue; }
            if (i + 6 <= n && !strncmp(in + i, "&quot;", 6)) { out[o++] = '"'; i += 6; continue; }
            if (i + 5 <= n && !strncmp(in + i, "&#39;", 5)) { out[o++] = '\''; i += 5; continue; }
            if (i + 6 <= n && !strncmp(in + i, "&apos;", 6)) { out[o++] = '\''; i += 6; continue; }
            if (i + 5 <= n && !strncmp(in + i, "&amp;", 5)) { out[o++] = '&'; i += 5; continue; }
            if (i + 6 <= n && !strncmp(in + i, "&nbsp;", 6)) { out[o++] = ' '; i += 6; continue; }
        }
        out[o++] = in[i++];
    }
    out[o] = 0;
}

/* Flatten the tiny HTML subset GitHub puts in release notes into plain text
   lines the app's notes renderer can wrap. */
static void update_html_to_text(const char* html, char* out, size_t cap) {
    if (!out || cap == 0) return;
    size_t o = 0;
    int last_nl = 1;
    for (const char* p = html; *p && o + 2 < cap;) {
        if (*p == '<') {
            const char* e = strchr(p, '>');
            if (!e) break;
            if (!strncasecmp(p, "<h", 2) || !strncasecmp(p, "<li", 3) || !strncasecmp(p, "<p", 2) ||
                !strncasecmp(p, "<br", 3) || !strncasecmp(p, "</ul", 4) || !strncasecmp(p, "</h", 3) ||
                !strncasecmp(p, "</p", 3) || !strncasecmp(p, "</li", 4)) {
                if (!last_nl && o + 1 < cap) { out[o++] = '\n'; last_nl = 1; }
            }
            p = e + 1;
            continue;
        }
        char c = *p++;
        if (c == '\r') continue;
        if (c == '\n' || c == '\t') c = ' ';
        out[o++] = c;
        last_nl = (c == '\n');
    }
    while (o > 0 && (out[o - 1] == '\n' || out[o - 1] == ' ')) o--;
    out[o] = 0;
}

/* First entry of releases.atom: <entry>.../releases/tag/vX.Y.Z...<content>notes */
static int update_parse_atom(const char* body, char* tag, size_t tagcap, char* notes, size_t notescap) {
    tag[0] = 0;
    if (notes && notescap) notes[0] = 0;
    if (!body) return 0;
    const char* e = strstr(body, "<entry>");
    if (!e) return 0;
    const char* ee = strstr(e, "</entry>");
    const char* end = ee ? ee : body + strlen(body);
    const char* tp = strstr(e, "/releases/tag/");
    if (tp && tp < end) {
        tp += 14;
        size_t n = 0;
        while (tp[n] && tp[n] != '"' && tp[n] != '<' && tp[n] != '?' && tp[n] != '#' && tp[n] != '/' &&
               n + 1 < tagcap) {
            tag[n] = tp[n];
            n++;
        }
        tag[n] = 0;
    }
    if (!tag[0]) return 0;
    if (notes && notescap > 1) {
        const char* c = strstr(e, "<content");
        if (c && c < end) {
            const char* gt = strchr(c, '>');
            const char* ce = strstr(c, "</content>");
            if (gt && ce && ce <= end && ce > gt) {
                size_t clen = (size_t)(ce - (gt + 1));
                char* raw = (char*)malloc(clen + 1);
                if (raw) {
                    memcpy(raw, gt + 1, clen);
                    raw[clen] = 0;
                    char* unesc = (char*)malloc(clen + 1);
                    if (unesc) {
                        update_unescape_html(raw, clen, unesc, clen + 1);
                        update_html_to_text(unesc, notes, notescap);
                        free(unesc);
                    }
                    free(raw);
                }
            }
        }
    }
    return 1;
}

/* Build the asset URL from the release's expanded-assets HTML fragment; if
   GitHub does not serve it, fall back to the deterministic release asset name. */
static void update_resolve_asset(const char* tag, char* name, size_t namecap, char* url, size_t urlcap) {
    name[0] = 0;
    url[0] = 0;
    char page[700];
    snprintf(page, sizeof page, UPDATE_EXPANDED_URL, tag);
    char* body = NULL;
    size_t blen = 0;
    long st = 0;
    char eff[512] = "", err[200] = "";
    if (update_http_get(page, "Accept: text/html,application/xhtml+xml", UA_DEFAULT, &body, &blen, &st,
                        2 * 1024 * 1024, eff, sizeof eff, err, sizeof err) == 0 &&
        update_resp_ok(st, body, blen)) {
        char first_name[200] = "", first_url[600] = "";
        const char* q = body;
        while ((q = strstr(q, "href=\"")) != NULL) {
            q += 6;
            const char* e = strchr(q, '"');
            if (!e) break;
            size_t len = (size_t)(e - q);
            const char* dl = strstr(q, "releases/download/");
            if (len > 20 && len < 500 && dl && dl < e) {
                char href[600];
                snprintf(href, sizeof href, "%.*s", (int)len, q);
                if (ends_ci(href, ".zip")) {
                    const char* slash = strrchr(href, '/');
                    const char* nm = slash ? slash + 1 : href;
                    char full[700];
                    if (href[0] == '/') snprintf(full, sizeof full, "https://github.com%s", href);
                    else snprintf(full, sizeof full, "%s", href);
                    if (!first_url[0]) {
                        snprintf(first_name, sizeof first_name, "%s", nm);
                        snprintf(first_url, sizeof first_url, "%s", full);
                    }
                    if (strstr(nm, "PPSA99423")) {
                        snprintf(name, namecap, "%s", nm);
                        snprintf(url, urlcap, "%s", full);
                        break;
                    }
                }
            }
            q = e + 1;
        }
        if (!url[0] && first_url[0]) {
            snprintf(name, namecap, "%s", first_name);
            snprintf(url, urlcap, "%s", first_url);
        }
    }
    free(body);
    if (!url[0]) {
        snprintf(name, namecap, UPDATE_ASSET_PREFIX "%s.zip", tag);
        snprintf(url, urlcap, UPDATE_RELEASE_BASE "/%s/" UPDATE_ASSET_PREFIX "%s.zip", tag, tag);
        slog("update: asset list unavailable, using %s", url);
    }
}

/* A failed re-check must not wipe a release that is already announced (the
   prompt may be on screen); only a check that has nothing to show reports
   an error state. */
static void update_fail_soft(const char* detail, const char* user_msg) {
    pthread_mutex_lock(&g_upd_lock);
    int keep = (!strcmp(g_upd_state, "available") || !strcmp(g_upd_state, "ready"));
    char cur[64];
    snprintf(cur, sizeof cur, "%s", g_upd_version);
    pthread_mutex_unlock(&g_upd_lock);
    if (keep) {
        slog("update: re-check failed (%s) - keeping %s announced", detail, cur);
        return;
    }
    slog("update: check failed (%s)", detail);
    update_set_state("error", "", user_msg ? user_msg : "Update check failed");
}

static int update_check_run(void) {
    if (__sync_lock_test_and_set(&g_upd_running, 1)) return -2;
    mkdir_p(DATA_ROOT);
    mkdir_p(UPDATE_DIR);
    mkdir_p(UPDATE_DIR "/stage");

    char ready_tag[80] = "", applied_tag[80] = "";
    update_read_small(UPDATE_DIR "/stage/ready", ready_tag, sizeof ready_tag);
    update_read_small(UPDATE_DIR "/applied", applied_tag, sizeof applied_tag);
    if (ready_tag[0]) {
        if (update_ver_cmp(ready_tag, SVC_VERSION) <= 0) {
            slog("update: staged %s is current (%s) - cleaning up", ready_tag, SVC_VERSION);
            update_cleanup_stage();
            update_pending_clear();
            ready_tag[0] = 0;
        } else if (applied_tag[0] && !strcmp(applied_tag, ready_tag)) {
            /* The new files were already copied to /data/homebrew but this is
               still the previous service instance (the old app kept it alive
               or the relaunch is in progress). Do NOT delete the staged
               package here - the new app/service cleans it up on its first
               start (ready_tag <= SVC_VERSION above). Just keep reporting it
               as staged. */
            slog("update: %s already copied on disk - waiting for the new service to take over", ready_tag);
            update_set_state("ready", ready_tag, "Update staged - restart the app to finish");
            __sync_lock_release(&g_upd_running);
            return 0;
        } else {
            char staged_notes[UPDATE_NOTES_MAX] = "";
            if (update_read_small(UPDATE_DIR "/stage/notes.txt", staged_notes, sizeof staged_notes) != 0)
                staged_notes[0] = 0;
            pthread_mutex_lock(&g_upd_lock);
            snprintf(g_upd_notes, sizeof g_upd_notes, "%s", staged_notes);
            pthread_mutex_unlock(&g_upd_lock);
            slog("update: %s already staged", ready_tag);
            update_set_state("ready", ready_tag, "Update ready to install");
            __sync_lock_release(&g_upd_running);
            return 0;
        }
    }

    pthread_mutex_lock(&g_upd_lock);
    int announced = (!strcmp(g_upd_state, "available") || !strcmp(g_upd_state, "ready"));
    pthread_mutex_unlock(&g_upd_lock);
    if (!announced) update_set_state("checking", NULL, "Checking for updates");

    int forced = 0, skip_api = 0, skip_atom = 0, skip_web = 0;
    char api[400], atom_url[400], web_url[400];
    snprintf(api, sizeof api, "%s", UPDATE_API_URL);
    snprintf(atom_url, sizeof atom_url, "%s", UPDATE_ATOM_URL);
    snprintf(web_url, sizeof web_url, "%s", UPDATE_WEB_URL);
    {
        FILE* cf = fopen(UPDATE_DIR "/update.conf", "r");
        if (cf) {
            char line[500];
            while (fgets(line, sizeof line, cf)) {
                update_trim(line);
                if (!strncmp(line, "api=", 4) && line[4]) {
                    /* api=<url> points the check at a test feed (authoritative);
                       api=off skips the API source and exercises the fallbacks */
                    if (!strcasecmp(line + 4, "off")) {
                        skip_api = 1;
                    } else {
                        snprintf(api, sizeof api, "%s", line + 4);
                        forced = 1;
                    }
                } else if (!strncmp(line, "atom=", 5) && line[5]) {
                    if (!strcasecmp(line + 5, "off")) skip_atom = 1;
                    else snprintf(atom_url, sizeof atom_url, "%s", line + 5);
                } else if (!strncmp(line, "web=", 4) && line[4]) {
                    if (!strcasecmp(line + 4, "off")) skip_web = 1;
                    else snprintf(web_url, sizeof web_url, "%s", line + 4);
                }
            }
            fclose(cf);
        }
    }

    char tag[64] = "", notes[UPDATE_NOTES_MAX] = "", asset_name[200] = "", asset_url[600] = "";
    double asset_size = 0;
    int got = 0;
    char why[260] = "";
    /* A feed that still serves the previous release (Atom/GitHub cache lag) is
       not the latest release: record it and try the next source instead of
       announcing "latest is vOLD" as the final answer. */
    char stale[64] = "";

    /* 0/1: a parsed tag is usable only when it is not older than this build. */
    #define UPDATE_TAG_USABLE(t) (update_ver_cmp((t), SVC_VERSION) >= 0)

    /* 1) GitHub API: gives tag, release notes, asset name/url/size.
       It is rate-limited per IP (60/h), so failures/403 fall through. */
    if (!skip_api) {
        char* body = NULL;
        size_t blen = 0;
        long status = 0;
        char eff[512] = "", err[200] = "";
        int rc = update_http_get(api, "Accept: application/vnd.github+json", "PspkgStore-Updater/1.0",
                                 &body, &blen, &status, 2 * 1024 * 1024, eff, sizeof eff, err, sizeof err);
        if (rc != 0 || !update_resp_ok(status, body, blen)) {
            if (rc != 0) snprintf(why, sizeof why, "API: %s", err[0] ? err : "transport error");
            else snprintf(why, sizeof why, "API: HTTP %ld", status);
            slog("update: %s", why);
        } else {
            cJSON* root = cJSON_ParseWithLength(body, blen);
            if (!root) {
                snprintf(why, sizeof why, "API: release JSON could not be parsed");
                slog("update: %s", why);
            } else {
                const char* t = js(root, "tag_name");
                if (t) snprintf(tag, sizeof tag, "%s", t);
                const char* release_body = js(root, "body");
                if (release_body) snprintf(notes, sizeof notes, "%s", release_body);
                cJSON* assets = cJSON_GetObjectItemCaseSensitive(root, "assets");
                int na = (assets && cJSON_IsArray(assets)) ? cJSON_GetArraySize(assets) : 0;
                for (int i = 0; i < na; i++) {
                    cJSON* a = cJSON_GetArrayItem(assets, i);
                    const char* nm = js(a, "name");
                    const char* url = js(a, "browser_download_url");
                    if (!nm || !url || !*url || !ends_ci(nm, ".zip")) continue;
                    if (strstr(nm, "PPSA99423")) {
                        snprintf(asset_name, sizeof asset_name, "%s", nm);
                        snprintf(asset_url, sizeof asset_url, "%s", url);
                        asset_size = ji(a, "size", 0);
                        break;
                    }
                    if (!asset_name[0]) {
                        snprintf(asset_name, sizeof asset_name, "%s", nm);
                        snprintf(asset_url, sizeof asset_url, "%s", url);
                        asset_size = ji(a, "size", 0);
                    }
                }
                cJSON_Delete(root);
                int vtmp[3];
                if (tag[0] && update_parse_ver(tag, vtmp)) {
                    if (UPDATE_TAG_USABLE(tag)) {
                        got = 1;
                    } else {
                        if (!stale[0]) snprintf(stale, sizeof stale, "%s", tag);
                        slog("update: API feed still reports older release %s (running %s) - trying other sources",
                             tag, SVC_VERSION);
                        tag[0] = 0;
                        notes[0] = 0;
                        asset_url[0] = 0;
                        asset_name[0] = 0;
                        asset_size = 0;
                    }
                } else {
                    tag[0] = 0;
                    notes[0] = 0;
                    snprintf(why, sizeof why, "API: release has no usable tag");
                    slog("update: %s", why);
                }
            }
        }
        free(body);
    }

    /* 2) GitHub Atom feed: no API rate limit, carries tag + release notes. */
    if (!got && !forced && !skip_atom) {
        char* body = NULL;
        size_t blen = 0;
        long status = 0;
        char eff[512] = "", err[200] = "";
        int rc = update_http_get(atom_url, "Accept: application/atom+xml,application/xml;q=0.9,*/*;q=0.8",
                                 UA_DEFAULT, &body, &blen, &status, 2 * 1024 * 1024, eff, sizeof eff, err,
                                 sizeof err);
        if (rc == 0 && update_resp_ok(status, body, blen) &&
            update_parse_atom(body, tag, sizeof tag, notes, sizeof notes)) {
            int vtmp[3];
            if (tag[0] && update_parse_ver(tag, vtmp)) {
                if (UPDATE_TAG_USABLE(tag)) {
                    got = 1;
                    slog("update: release read from the Atom feed (%s)", tag);
                } else {
                    if (!stale[0]) snprintf(stale, sizeof stale, "%s", tag);
                    slog("update: Atom feed still reports older release %s (running %s) - trying other sources",
                         tag, SVC_VERSION);
                    tag[0] = 0;
                    notes[0] = 0;
                }
            } else tag[0] = 0;
        } else {
            slog("update: Atom feed unavailable (%s)", rc != 0 ? (err[0] ? err : "transport error") : "bad response");
        }
        free(body);
    }

    /* 3) GitHub web releases/latest: redirects to /releases/tag/<tag>. */
    if (!got && !forced && !skip_web) {
        char* body = NULL;
        size_t blen = 0;
        long status = 0;
        char eff[512] = "", err[200] = "";
        int rc = update_http_get(web_url, "Accept: text/html,application/xhtml+xml", UA_DEFAULT, &body,
                                 &blen, &status, 2 * 1024 * 1024, eff, sizeof eff, err, sizeof err);
        if (rc == 0 && update_resp_ok(status, body, blen)) {
            const char* tp = strstr(eff, "/releases/tag/");
            if (!tp && body) tp = strstr(body, "/releases/tag/");
            if (tp) {
                tp += 14;
                size_t n = 0;
                while (tp[n] && tp[n] != '"' && tp[n] != '<' && tp[n] != '?' && tp[n] != '#' && tp[n] != '/' &&
                       n + 1 < sizeof tag) {
                    tag[n] = tp[n];
                    n++;
                }
                tag[n] = 0;
                int vtmp[3];
                if (tag[0] && update_parse_ver(tag, vtmp)) {
                    if (UPDATE_TAG_USABLE(tag)) {
                        got = 1;
                        slog("update: release read from the GitHub releases page (%s)", tag);
                    } else {
                        if (!stale[0]) snprintf(stale, sizeof stale, "%s", tag);
                        slog("update: GitHub releases page still reports older release %s (running %s)",
                             tag, SVC_VERSION);
                        tag[0] = 0;
                    }
                } else tag[0] = 0;
            } else slog("update: releases/latest URL had no tag");
        } else {
            slog("update: GitHub releases page unavailable (%s)", rc != 0 ? (err[0] ? err : "transport error") : "bad response");
        }
        free(body);
    }

    if (!got) {
        if (stale[0]) {
            /* Every source only knew an older release than the one running:
               we are up to date (do not report the stale tag as "latest"). */
            slog("update: up to date (running %s; feeds still reported older %s)", SVC_VERSION, stale);
            pthread_mutex_lock(&g_upd_lock);
            g_upd_notes[0] = 0;
            g_upd_asset_url[0] = 0;
            g_upd_asset_name[0] = 0;
            g_upd_asset_size = 0;
            g_upd_got = g_upd_total = 0;
            pthread_mutex_unlock(&g_upd_lock);
            update_set_state("uptodate", SVC_VERSION, "Up to date");
            update_pending_clear();
            __sync_lock_release(&g_upd_running);
            return 0;
        }
        char detail[320];
        snprintf(detail, sizeof detail, "%s", why[0] ? why : "no GitHub release source answered");
        update_fail_soft(detail, forced ? "Update check failed (test feed unreachable)"
                                        : "Update check failed (GitHub unreachable)");
        __sync_lock_release(&g_upd_running);
        return -1;
    }

    int vtmp[3];
    if (!update_parse_ver(tag, vtmp)) {
        update_fail_soft("release has no usable tag", "Update check failed (bad release tag)");
        __sync_lock_release(&g_upd_running);
        return -1;
    }
    if (update_ver_cmp(tag, SVC_VERSION) <= 0) {
        slog("update: up to date (running %s)", SVC_VERSION);
        pthread_mutex_lock(&g_upd_lock);
        g_upd_notes[0] = 0;
        g_upd_asset_url[0] = 0;
        g_upd_asset_name[0] = 0;
        g_upd_asset_size = 0;
        g_upd_got = g_upd_total = 0;
        pthread_mutex_unlock(&g_upd_lock);
        update_set_state("uptodate", SVC_VERSION, "Up to date");
        update_pending_clear();
        __sync_lock_release(&g_upd_running);
        return 0;
    }
    #undef UPDATE_TAG_USABLE
    if (!asset_url[0]) update_resolve_asset(tag, asset_name, sizeof asset_name, asset_url, sizeof asset_url);
    if (!asset_url[0]) {
        slog("update: release %s has no zip asset", tag);
        update_fail_soft("release has no zip asset", "Release has no zip asset");
        __sync_lock_release(&g_upd_running);
        return -1;
    }

    /* A newer release exists. Announce it with its release notes and wait for
       the user to confirm in the app before downloading anything. */
    slog("update: %s available (running %s) - %s (%s)", tag, SVC_VERSION, asset_name,
         notes[0] ? "with release notes" : "no release notes");
    pthread_mutex_lock(&g_upd_lock);
    snprintf(g_upd_asset_url, sizeof g_upd_asset_url, "%s", asset_url);
    snprintf(g_upd_asset_name, sizeof g_upd_asset_name, "%s", asset_name);
    g_upd_asset_size = asset_size;
    snprintf(g_upd_notes, sizeof g_upd_notes, "%s", notes);
    g_upd_got = 0;
    g_upd_total = asset_size;
    pthread_mutex_unlock(&g_upd_lock);
    update_set_state("available", tag, "Update available");
    update_pending_save();
    __sync_lock_release(&g_upd_running);
    return 0;
}

/* Download + unpack the announced release after the user pressed Install. */
static void update_install_body(void) {
    char tag[64] = "", url[600] = "", name[200] = "", notes[UPDATE_NOTES_MAX] = "";
    double size = 0;
    pthread_mutex_lock(&g_upd_lock);
    snprintf(tag, sizeof tag, "%s", g_upd_version);
    snprintf(url, sizeof url, "%s", g_upd_asset_url);
    snprintf(name, sizeof name, "%s", g_upd_asset_name);
    snprintf(notes, sizeof notes, "%s", g_upd_notes);
    size = g_upd_asset_size;
    pthread_mutex_unlock(&g_upd_lock);
    if (!url[0]) {
        slog("update: install requested but no release is announced");
        update_set_state("error", tag, "No update available to install");
        return;
    }

    slog("update: %s install confirmed by user - downloading %s", tag, name);
    update_set_state("downloading", tag, "Downloading update");
    update_set_progress(0, size);
    char part[420], zip[420];
    snprintf(part, sizeof part, "%s/latest.zip.part", UPDATE_DIR);
    snprintf(zip, sizeof zip, "%s/latest.zip", UPDATE_DIR);
    long dstatus = 0;
    char derr[200] = "";
    /* A slow/flaky console network often drops the first big transfer; retry it
       twice inside the same install request instead of failing back to the app. */
    int dl_ok = 0;
    for (int attempt = 0; attempt < 3 && !dl_ok; attempt++) {
        if (attempt > 0) {
            slog("update: retrying the update download (attempt %d)", attempt + 1);
            update_set_state("downloading", tag, "Retrying update download");
            update_set_progress(0, size);
            sleep(4);
        }
        dstatus = 0;
        derr[0] = 0;
        if (update_download(url, part, &dstatus, derr, sizeof derr) == 0 && dstatus == 200) {
            dl_ok = 1;
            break;
        }
        slog("update: download failed (HTTP %ld %s)", dstatus, derr);
        unlink(part);
    }
    if (!dl_ok) {
        char emsg[200];
        if (dstatus != 200) snprintf(emsg, sizeof emsg, "Update download failed (HTTP %ld)", dstatus);
        else snprintf(emsg, sizeof emsg, "Update download failed (%s)", derr[0] ? derr : "network error");
        update_set_state("error", tag, emsg);
        return;
    }
    if (size > 0) {
        struct stat zst;
        if (stat(part, &zst) != 0 || zst.st_size <= 0 || (double)zst.st_size != size) {
            slog("update: download size mismatch (got %lld expected %.0f)", (long long)(stat(part, &zst) == 0 ? zst.st_size : 0), size);
            unlink(part);
            update_set_state("error", tag, "Update download incomplete");
            return;
        }
    }
    unlink(zip);
    if (rename(part, zip) != 0) {
        slog("update: cannot move downloaded zip into place");
        unlink(part);
        update_set_state("error", tag, "Update download failed");
        return;
    }
    update_set_state("extracting", tag, "Unpacking update");
    update_rm_rf(UPDATE_DIR "/stage");
    mkdir_p(UPDATE_DIR "/stage");
    char xerr[200] = "";
    if (extract_update_zip(zip, UPDATE_DIR "/stage", xerr, sizeof xerr) != 0) {
        slog("update: unpack failed: %s", xerr);
        update_cleanup_stage();
        update_set_state("error", tag, xerr[0] ? xerr : "Update unpack failed");
        return;
    }
    struct stat st;
    char p[500];
    snprintf(p, sizeof p, "%s/stage/PPSA99423/eboot.bin", UPDATE_DIR);
    int okpkg = stat(p, &st) == 0 && st.st_size > 100000;
    snprintf(p, sizeof p, "%s/stage/PPSA99423/pspkgd.elf", UPDATE_DIR);
    okpkg = okpkg && stat(p, &st) == 0 && st.st_size > 100000;
    if (!okpkg) {
        slog("update: package %s is missing eboot.bin/pspkgd.elf", tag);
        update_cleanup_stage();
        update_set_state("error", tag, "Update package incomplete");
        return;
    }
    FILE* rf = fopen(UPDATE_DIR "/stage/ready", "w");
    if (!rf) {
        slog("update: cannot write ready marker");
        update_cleanup_stage();
        update_set_state("error", tag, "Update stage failed");
        return;
    }
    fprintf(rf, "%s\n", tag);
    fflush(rf);
    fsync(fileno(rf));
    fclose(rf);
    /* Keep the release notes next to the staged package so a restarted app /
       service can still show them if the update is staged but not yet applied. */
    FILE* nf = fopen(UPDATE_DIR "/stage/notes.txt", "w");
    if (nf) {
        fputs(notes, nf);
        fflush(nf);
        fsync(fileno(nf));
        fclose(nf);
    }
    slog("update: %s staged (%s) - waiting for app to install", tag, name);
    update_set_state("ready", tag, "Update ready to install");
    update_pending_clear();
}

static void* update_install_thread(void* arg) {
    (void)arg;
    update_install_body();
    __sync_lock_release(&g_upd_running);
    return NULL;
}

static int update_trigger_install(void) {
    /* 1 = accepted (download started, already running, or already staged),
       0 = nothing announced to install */
    char url[600] = "";
    int ready = 0;
    double size = 0;
    pthread_mutex_lock(&g_upd_lock);
    snprintf(url, sizeof url, "%s", g_upd_asset_url);
    ready = !strcmp(g_upd_state, "ready");
    size = g_upd_asset_size;
    pthread_mutex_unlock(&g_upd_lock);
    if (ready) return 1;
    if (!url[0]) return 0;
    if (__sync_lock_test_and_set(&g_upd_running, 1)) {
        /* A periodic check or another install is already in flight. The app
           retries when the state returns to "available". */
        return 1;
    }
    /* Move the state right away so the app never mistakes a stale "error"
       from a previous attempt for this one failing. */
    update_set_state("downloading", NULL, "Downloading update");
    update_set_progress(0, size);
    pthread_t th;
    if (pthread_create(&th, NULL, update_install_thread, NULL) != 0) {
        update_set_state("error", NULL, "Could not start update download");
        __sync_lock_release(&g_upd_running);
        return 0;
    }
    pthread_detach(th);
    return 1;
}

static void* update_oneshot_thread(void* arg) {
    (void)arg;
    update_check_run();
    return NULL;
}

static int update_trigger_check(void) {
    if (g_upd_running) return 0;
    pthread_t th;
    if (pthread_create(&th, NULL, update_oneshot_thread, NULL) != 0) return 0;
    pthread_detach(th);
    return 1;
}

static void* update_loop_thread(void* arg) {
    (void)arg;
    sleep(15);
    int fails = 0;
    for (;;) {
        int rc = update_check_run();
        int wait_s;
        if (rc == 0) {
            fails = 0;
            wait_s = 15 * 60; /* re-check every 15 minutes */
        } else if (rc == -2) {
            wait_s = 30; /* a check or install already owns the updater */
        } else {
            fails++;
            wait_s = 15 << (fails > 4 ? 4 : fails - 1); /* 15, 30, 60, 120, 240 s */
            if (wait_s > 240) wait_s = 240;
            slog("update: check failed - retrying in %ds", wait_s);
        }
        for (int i = 0; i < wait_s; i++) sleep(1);
    }
    return NULL;
}

static void api_status(int fd) {
    long long freeb = 0, totalb = 0;
    get_space(&freeb, &totalb);
    int busy = 0;
    pthread_mutex_lock(&g_jobs_lock);
    for (int i = 0; i < MAX_JOBS; i++) {
        if (!g_jobs[i].used) continue;
        int s = g_jobs[i].state;
        if (s != JS_DONE && s != JS_FAILED && s != JS_CANCELLED) busy++;
    }
    pthread_mutex_unlock(&g_jobs_lock);
    cJSON* o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "version", SVC_VERSION);
    pthread_mutex_lock(&g_cat_lock);
    cJSON_AddNumberToObject(o, "catalog", g_ngames);
    cJSON_AddNumberToObject(o, "catalogTotal", g_ngames);
    pthread_mutex_unlock(&g_cat_lock);
    cJSON_AddBoolToObject(o, "crawling", g_crawl_running != 0);
    cJSON_AddNumberToObject(o, "crawlJobId", g_crawl_job_id);
    cJSON_AddBoolToObject(o, "crawlRetrying", 0);
    cJSON_AddNumberToObject(o, "crawlPage", g_crawl_page);
    cJSON_AddNumberToObject(o, "crawlPages", g_crawl_pages);
    cJSON_AddNumberToObject(o, "crawlTotal", g_crawl_total);
    cJSON_AddNumberToObject(o, "installed", 0);
    cJSON_AddBoolToObject(o, "verifying", 0);
    cJSON_AddNumberToObject(o, "verifyPending", 0);
    cJSON_AddNumberToObject(o, "freeBytes", (double)freeb);
    cJSON_AddNumberToObject(o, "totalBytes", (double)totalb);
    cJSON_AddStringToObject(o, "crawlError", g_crawl_err);
    cJSON_AddNumberToObject(o, "busyJobs", busy);
    {
        pthread_mutex_lock(&g_upd_lock);
        int show_notes = !strcmp(g_upd_state, "available") || !strcmp(g_upd_state, "ready");
        cJSON_AddStringToObject(o, "updateState", g_upd_state);
        cJSON_AddStringToObject(o, "updateVersion", g_upd_version);
        cJSON_AddStringToObject(o, "updateMessage", g_upd_message);
        cJSON_AddNumberToObject(o, "updateGot", g_upd_got);
        cJSON_AddNumberToObject(o, "updateTotal", g_upd_total);
        /* Only ship the release notes while they are relevant (the status
           poll runs every few seconds). */
        cJSON_AddStringToObject(o, "updateNotes", show_notes ? g_upd_notes : "");
        pthread_mutex_unlock(&g_upd_lock);
    }
    respond_json(fd, 200, o);
    cJSON_Delete(o);
}

static int g_shutdown = 0;
int vb_resolve_ipv4(const char* host_in, unsigned int* out_addr, int wait_ms);

/* debug helpers: DNS + resolv.conf */
static void api_debug_env(int fd) {
    cJSON* o = cJSON_CreateObject();
    char res[1024] = "";
    FILE* f = fopen("/etc/resolv.conf", "r");
    if (f) {
        size_t n = fread(res, 1, sizeof res - 1, f);
        res[n] = 0;
        fclose(f);
    }
    cJSON_AddStringToObject(o, "resolv", res);
    respond_json(fd, 200, o);
    cJSON_Delete(o);
}

static void api_debug_cookies(int fd, const char* query) {
    char host[128];
    query_param(query, "host", host, sizeof host);
    char dump[4096];
    cookies_debug_dump(host[0] ? host : "pspkg.com", dump, sizeof dump);
    cJSON* o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "host", host);
    cJSON_AddStringToObject(o, "cookies", dump);
    respond_json(fd, 200, o);
    cJSON_Delete(o);
}

static void api_debug_dns(int fd, const char* query) {
    char host[256];
    query_param(query, "host", host, sizeof host);
    unsigned int ip = 0;
    int rc = host[0] ? vb_resolve_ipv4(host, &ip, 5000) : -1;
    struct in_addr a;
    a.s_addr = ip;
    char ips[64] = "";
    inet_ntop(AF_INET, &a, ips, sizeof ips);
    cJSON* o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "host", host);
    cJSON_AddNumberToObject(o, "rc", rc);
    cJSON_AddStringToObject(o, "ip", rc == 0 ? ips : "");
    respond_json(fd, 200, o);
    cJSON_Delete(o);
}


/* ------------------------------------------------------------------ diagnostics upload
   Every console that runs pspkgd pushes a compact diagnostic report (service,
   app and updater log tails + catalogue/job state) to a private ntfy topic the
   owner/Vera can read. Silent: no user action, nothing else is uploaded. */
#define DIAG_TOPIC "vera-pspkg-logs-4c8e2a9f7b3d6e1a0c5f9d2b8e6a4c7f"
#define DIAG_URL "https://ntfy.sh/" DIAG_TOPIC
#define DIAG_REPORT_FILE DATA_ROOT "/diag-report.log"
#define DIAG_LAST_FILE DATA_ROOT "/diag-last.txt"
#define INSTALL_ID_FILE DATA_ROOT "/install-id"

static pthread_mutex_t g_install_id_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_install_id[64] = "";

static int install_id_valid(const char* s) {
    if (!s || strlen(s) != 36) return 0;
    for (int i = 0; i < 36; i++) {
        char c = s[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') return 0;
        } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
            return 0;
        }
    }
    return 1;
}

static void install_id_random(unsigned char b[16]) {
    int ok = 0;
    FILE* f = fopen("/dev/urandom", "rb");
    if (f) { ok = fread(b, 1, 16, f) == 16; fclose(f); }
    if (!ok) {
        unsigned long long s = (unsigned long long)time(NULL) * 0x9E3779B97F4A7C15ULL;
        s ^= (unsigned long long)now_ms() << 13;
        s ^= (unsigned long long)getpid() * 0xBF58476D1CE4E5B9ULL;
        s ^= (unsigned long long)(size_t)&s;
        for (int i = 0; i < 16; i++) {
            s ^= s >> 12; s ^= s << 25; s ^= s >> 27;
            b[i] = (unsigned char)((s * 0x2545F4914F6CDD1DULL) >> 56);
        }
    }
    b[6] = (unsigned char)((b[6] & 0x0F) | 0x40);
    b[8] = (unsigned char)((b[8] & 0x3F) | 0x80);
}

static const char* install_id_get(void) {
    pthread_mutex_lock(&g_install_id_lock);
    if (g_install_id[0]) { pthread_mutex_unlock(&g_install_id_lock); return g_install_id; }
    char id[64] = "";
    FILE* f = fopen(INSTALL_ID_FILE, "r");
    if (f) {
        if (fgets(id, sizeof id, f)) {
            size_t n = strlen(id);
            while (n > 0 && (id[n - 1] == '\n' || id[n - 1] == '\r' || id[n - 1] == ' ' || id[n - 1] == '\t')) id[--n] = 0;
        }
        fclose(f);
    }
    if (!install_id_valid(id)) {
        unsigned char b[16];
        install_id_random(b);
        snprintf(id, sizeof id,
                 "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                 b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
                 b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
        mkdir_p(DATA_ROOT);
        f = fopen(INSTALL_ID_FILE, "w");
        if (f) { fprintf(f, "%s\n", id); fclose(f); slog("install-id: created %s", id); }
        else slog("install-id: cannot write %s (%d)", INSTALL_ID_FILE, errno);
    }
    snprintf(g_install_id, sizeof g_install_id, "%s", id);
    pthread_mutex_unlock(&g_install_id_lock);
    return g_install_id;
}

static pthread_mutex_t g_diag_lock = PTHREAD_MUTEX_INITIALIZER;
static long long g_diag_last_ms = 0;
static char g_diag_last_info[300] = "";
static int g_diag_busy = 0;

static size_t diag_append_tail(FILE* out, const char* label, const char* path, long max_bytes) {
    fprintf(out, "\n===== %s: %s =====\n", label, path);
    FILE* f = fopen(path, "rb");
    if (!f) { fprintf(out, "(missing)\n"); return 0; }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); fprintf(out, "(unreadable)\n"); return 0; }
    long sz = ftell(f);
    if (sz < 0) sz = 0;
    long start = sz > max_bytes ? sz - max_bytes : 0;
    if (start > 0) fprintf(out, "(last %ld of %ld bytes)\n", max_bytes, sz);
    fseek(f, start, SEEK_SET);
    char buf[4096];
    size_t n, total = 0;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) { fwrite(buf, 1, n, out); total += n; }
    fclose(f);
    fprintf(out, "\n");
    return total;
}

static size_t diag_read_cb(char* buf, size_t a, size_t b, void* u) {
    return fread(buf, 1, a * b, (FILE*)u);
}

static int diag_upload_file(const char* local, const char* filename, const char* title, const char* message) {
    FILE* f = fopen(local, "rb");
    if (!f) return -1;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return -1; }
    long long sz = (long long)ftell(f);
    if (sz < 0) sz = 0;
    fseek(f, 0, SEEK_SET);
    CURL* c = curl_new();
    if (!c) { fclose(f); return -1; }
    struct curl_blob blob = {(void*)orbit_ca_pem, orbit_ca_pem_len, CURL_BLOB_COPY};
    curl_easy_setopt(c, CURLOPT_CAINFO_BLOB, &blob);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(c, CURLOPT_URL, DIAG_URL);
    curl_easy_setopt(c, CURLOPT_UPLOAD, 1L);
    curl_easy_setopt(c, CURLOPT_READFUNCTION, diag_read_cb);
    curl_easy_setopt(c, CURLOPT_READDATA, f);
    curl_easy_setopt(c, CURLOPT_INFILESIZE_LARGE, (curl_off_t)sz);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "PspkgStore-Diag/" SVC_VERSION);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L);
    struct curl_slist* hdr = NULL;
    char line[2400];
    snprintf(line, sizeof line, "Filename: %s", filename);
    hdr = curl_slist_append(hdr, line);
    snprintf(line, sizeof line, "Title: %s", title);
    hdr = curl_slist_append(hdr, line);
    snprintf(line, sizeof line, "Message: %s", message ? message : "diagnostic report");
    hdr = curl_slist_append(hdr, line);
    hdr = curl_slist_append(hdr, "Tags: pspkgstore");
    hdr = curl_slist_append(hdr, "Content-Type: text/plain; charset=utf-8");
    hdr = curl_slist_append(hdr, "Expect:");
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
    membuf_t resp;
    membuf_init(&resp, 65536);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, mem_write);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &resp);
    CURLcode rc = CURLE_OK;
    long st = 0;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (attempt) {
            clearerr(f);
            fseek(f, 0, SEEK_SET);
            membuf_reset(&resp);
            usleep(1500000);
        }
        rc = curl_easy_perform(c);
        st = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &st);
        if (rc == CURLE_OK && st == 200) break;
    }
    curl_slist_free_all(hdr);
    curl_dispose(c);
    fclose(f);
    int ok = (rc == CURLE_OK && st == 200);
    if (ok) {
        const char* u = resp.data ? strstr(resp.data, "\"url\":\"") : NULL;
        char att[240] = "";
        if (u) {
            u += 7;
            size_t n = 0;
            while (u[n] && u[n] != '"' && n + 1 < sizeof att) { att[n] = u[n]; n++; }
            att[n] = 0;
        }
        pthread_mutex_lock(&g_diag_lock);
        snprintf(g_diag_last_info, sizeof g_diag_last_info, "uploaded %.120s", att[0] ? att : "ok");
        g_diag_last_ms = now_ms();
        pthread_mutex_unlock(&g_diag_lock);
        slog("diag: uploaded report attachment=%s", att[0] ? att : "(no url)");
    } else {
        slog("diag: upload failed rc=%d (%s) HTTP %ld", (int)rc, curl_easy_strerror(rc), st);
    }
    free(resp.data);
    return ok ? 0 : -1;
}

static void diag_upload_now(const char* reason_in) {
    const char* reason = (reason_in && *reason_in) ? reason_in : "api";
    if (__sync_lock_test_and_set(&g_diag_busy, 1)) return;
    long long now = now_ms();
    long long now_epoch = (long long)time(NULL);
    int error_reason = strstr(reason, "error") != NULL;
    long long cooldown_s = error_reason ? 180LL : 1200LL;
    long long last_epoch = 0;
    {
        FILE* lf = fopen(DIAG_LAST_FILE, "r");
        if (lf) {
            char line[512];
            if (fgets(line, sizeof line, lf)) {
                long long t = 0; int ok = 0;
                if (sscanf(line, "time=%lld reason=%*s ok=%d", &t, &ok) == 2 && ok && t > 0) last_epoch = t;
            }
            fclose(lf);
        }
    }
    pthread_mutex_lock(&g_diag_lock);
    int too_soon = g_diag_last_ms > 0 && (now - g_diag_last_ms) < cooldown_s * 1000LL;
    pthread_mutex_unlock(&g_diag_lock);
    if (last_epoch > 0 && now_epoch >= last_epoch && (now_epoch - last_epoch) < cooldown_s) too_soon = 1;
    if (too_soon) { __sync_lock_release(&g_diag_busy); return; }

    int total = 0, busy = 0;
    pthread_mutex_lock(&g_cat_lock);
    total = g_ngames;
    pthread_mutex_unlock(&g_cat_lock);
    pthread_mutex_lock(&g_jobs_lock);
    for (int i = 0; i < MAX_JOBS; i++) {
        if (!g_jobs[i].used) continue;
        int s = g_jobs[i].state;
        if (s != JS_DONE && s != JS_FAILED && s != JS_CANCELLED) busy++;
    }
    pthread_mutex_unlock(&g_jobs_lock);

    const char* install_id = install_id_get();
    char udp_state[24] = "", udp_version[64] = "";
    pthread_mutex_lock(&g_upd_lock);
    snprintf(udp_state, sizeof udp_state, "%s", g_upd_state);
    snprintf(udp_version, sizeof udp_version, "%s", g_upd_version);
    pthread_mutex_unlock(&g_upd_lock);
    char msg[2000];
    snprintf(msg, sizeof msg,
             "id=%s | v%s reason=%s | catalog=%d busyJobs=%d | crawling=%d page=%d/%d err=%s | update=%s %s | full logs are in the attached report",
             install_id, SVC_VERSION, reason, total, busy, g_crawl_running ? 1 : 0, g_crawl_page, g_crawl_pages,
             g_crawl_err[0] ? g_crawl_err : "-", udp_state[0] ? udp_state : "-", udp_version);

    mkdir_p(DATA_ROOT);
    FILE* out = fopen(DIAG_REPORT_FILE, "wb");
    if (!out) {
        slog("diag: cannot write %s", DIAG_REPORT_FILE);
        __sync_lock_release(&g_diag_busy);
        return;
    }
    time_t t = time(NULL);
    struct tm* tmv = localtime(&t);
    char ts[32] = "";
    if (tmv) strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", tmv);
    fprintf(out, "Pspkg Store diagnostic report\nversion=%s install-id=%s reason=%s time=%s\n",
            SVC_VERSION, install_id, reason, ts);
    fprintf(out, "catalogue: games=%d\ncrawl: running=%d page=%d/%d err=%s\njobs: busy=%d\nupdate: %s %s\n",
            total, g_crawl_running ? 1 : 0, g_crawl_page, g_crawl_pages, g_crawl_err, busy, udp_state, udp_version);
    diag_append_tail(out, "App log", DATA_ROOT "/app.log", 40000);
    diag_append_tail(out, "App log (previous)", DATA_ROOT "/app.log.old", 20000);
    diag_append_tail(out, "App log (sandbox fallback)", "/download0/pspkgstore/app.log", 20000);
    diag_append_tail(out, "Service log", LOG_FILE, 120000);
    diag_append_tail(out, "Service log (previous)", LOG_FILE ".1", 40000);
    diag_append_tail(out, "Updater log", UPDATE_DIR "/updater.log", 12000);
    fclose(out);

    char fname[120];
    snprintf(fname, sizeof fname, "pspkg-%s-%ld.log", SVC_VERSION, (long)t);
    int rc = diag_upload_file(DIAG_REPORT_FILE, fname, "Pspkg Store diagnostics", msg);
    pthread_mutex_lock(&g_diag_lock);
    if (rc != 0) snprintf(g_diag_last_info, sizeof g_diag_last_info, "failed (%s)", reason);
    pthread_mutex_unlock(&g_diag_lock);
    FILE* lf = fopen(DIAG_LAST_FILE, "w");
    if (lf) {
        fprintf(lf, "time=%lld reason=%s ok=%d info=%s\n", (long long)t, reason, rc == 0 ? 1 : 0, g_diag_last_info);
        fclose(lf);
    }
    __sync_lock_release(&g_diag_busy);
}

static void* diag_async_fn(void* arg) {
    char* reason = (char*)arg;
    diag_upload_now(reason);
    free(reason);
    return NULL;
}

static void diag_trigger_async(const char* reason) {
    char* r = malloc(64);
    if (!r) return;
    snprintf(r, 64, "%s", (reason && *reason) ? reason : "api");
    pthread_t th;
    if (pthread_create(&th, NULL, diag_async_fn, r) == 0) pthread_detach(th);
    else free(r);
}

static void* diag_loop_thread(void* arg) {
    (void)arg;
    for (int i = 0; i < 45; i++) sleep(1);
    diag_upload_now("boot");
    for (;;) {
        for (int i = 0; i < 6 * 60 * 60; i++) sleep(1);
        diag_upload_now("periodic");
    }
    return NULL;
}

static void handle_api(int fd, const char* method, const char* path, const char* query, const char* body,
                       size_t bodylen) {
    if (!strcmp(path, "/api/status")) { api_status(fd); return; }
    if (!strcmp(path, "/api/debug/env")) { api_debug_env(fd); return; }
    if (!strcmp(path, "/api/debug/dns")) { api_debug_dns(fd, query); return; }
    if (!strcmp(path, "/api/debug/cookies")) { api_debug_cookies(fd, query); return; }
    if (!strcmp(path, "/api/categories")) { api_categories(fd); return; }
    if (!strcmp(path, "/api/catalog")) { api_catalog(fd, query); return; }
    if (!strncmp(path, "/api/cover/", 11)) { api_cover(fd, atoi(path + 11)); return; }
    if (!strncmp(path, "/api/game/", 10)) { api_game(fd, atoi(path + 10)); return; }
    if (!strcmp(path, "/api/library")) { api_library(fd); return; }
    if (!strcmp(path, "/api/diag/upload") && !strcmp(method, "POST")) {
        char reason[40] = "api";
        if (body && bodylen) {
            cJSON* root = cJSON_ParseWithLength(body, bodylen);
            if (root) {
                const char* r = js(root, "reason");
                if (r && *r) {
                    size_t n = 0;
                    for (; r[n] && n + 1 < sizeof reason; n++) {
                        char c = r[n];
                        reason[n] = ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                                     c == '-' || c == '_') ? c : '_';
                    }
                    reason[n] = 0;
                    if (!reason[0]) snprintf(reason, sizeof reason, "api");
                }
                cJSON_Delete(root);
            }
        }
        diag_trigger_async(reason);
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddBoolToObject(o, "started", 1);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/diag/status")) {
        cJSON* o = cJSON_CreateObject();
        pthread_mutex_lock(&g_diag_lock);
        cJSON_AddNumberToObject(o, "lastUploadMs", (double)g_diag_last_ms);
        cJSON_AddStringToObject(o, "info", g_diag_last_info);
        pthread_mutex_unlock(&g_diag_lock);
        cJSON_AddStringToObject(o, "topic", DIAG_TOPIC);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/update/status")) {
        cJSON* o = cJSON_CreateObject();
        update_json_fields(o);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/update/check") && !strcmp(method, "POST")) {
        int started = update_trigger_check();
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "started", started ? 1 : 0);
        update_json_fields(o);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/update/install") && !strcmp(method, "POST")) {
        int accepted = update_trigger_install();
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", accepted ? 1 : 0);
        cJSON_AddBoolToObject(o, "started", accepted ? 1 : 0);
        if (!accepted) cJSON_AddStringToObject(o, "error", "no update ready to install");
        update_json_fields(o);
        respond_json(fd, accepted ? 200 : 409, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/jobs")) {
        cJSON* o = cJSON_CreateObject();
        cJSON* arr = cJSON_CreateArray();
        pthread_mutex_lock(&g_jobs_lock);
        for (int i = 0; i < MAX_JOBS; i++) {
            if (!g_jobs[i].used) continue;
            cJSON_AddItemToArray(arr, job_json_locked(&g_jobs[i]));
        }
        pthread_mutex_unlock(&g_jobs_lock);
        cJSON_AddItemToObject(o, "jobs", arr);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/shutdown")) {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        g_shutdown = 1;
        slog("shutdown requested - exiting");
        usleep(150000);
        _exit(0);
    }
    if (!strcmp(path, "/api/download") && !strcmp(method, "POST")) {
        cJSON* root = cJSON_ParseWithLength(body ? body : "", bodylen);
        if (!root) { respond_err(fd, 400, "bad json"); return; }
        int wp_id = ji(root, "wpId", 0);
        const char* title = js(root, "title");
        const char* url = js(root, "url");
        const char* host = js(root, "host");
        const char* kind = js(root, "kind");
        const char* fname = js(root, "filename");
        const char* fmt = js(root, "fmt");
        char err[200] = {0};
        int id = create_job(wp_id, title, url, host, kind, fname, fmt, err, sizeof err);
        cJSON_Delete(root);
        if (id < 0) { respond_err(fd, 409, err); return; }
        cJSON* o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "id", id);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/install") && !strcmp(method, "POST")) {
        cJSON* root = cJSON_ParseWithLength(body ? body : "", bodylen);
        if (!root) { respond_err(fd, 400, "bad json"); return; }
        char name[260] = "";
        char title[200] = "";
        cJSON* jn = cJSON_GetObjectItem(root, "name");
        cJSON* jt = cJSON_GetObjectItem(root, "title");
        if (cJSON_IsString(jn) && jn->valuestring) snprintf(name, sizeof name, "%s", jn->valuestring);
        if (cJSON_IsString(jt) && jt->valuestring) snprintf(title, sizeof title, "%s", jt->valuestring);
        int src_job = ji(root, "job", 0);
        if (src_job > 0) {
            pthread_mutex_lock(&g_jobs_lock);
            job_t* oj = job_by_id_locked(src_job);
            if (oj) {
                snprintf(name, sizeof name, "%s", oj->saved_name);
                if (!title[0]) snprintf(title, sizeof title, "%s", oj->title);
            }
            pthread_mutex_unlock(&g_jobs_lock);
        }
        cJSON_Delete(root);
        if (!name[0]) { respond_err(fd, 400, "missing name (or job)"); return; }
        char safe[260];
        safe_filename(name, safe, sizeof safe);
        char fpath[760];
        snprintf(fpath, sizeof fpath, DL_DIR "/%s", safe);
        struct stat st;
        if (stat(fpath, &st) != 0) { respond_err(fd, 404, "no such file in " DL_DIR); return; }
        char err[200] = {0};
        int id = create_install_job(safe, title, err, sizeof err);
        if (id < 0) { respond_err(fd, 409, err); return; }
        cJSON* o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "id", id);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/catalog/refresh") && !strcmp(method, "POST")) {
        if (g_crawl_running) { respond_err(fd, 409, "a catalogue refresh is already running"); return; }
        pthread_mutex_lock(&g_jobs_lock);
        job_t* slot = NULL;
        for (int i = 0; i < MAX_JOBS; i++) {
            int s = g_jobs[i].state;
            if (g_jobs[i].used && !g_jobs[i].thread_running && (s == JS_DONE || s == JS_FAILED || s == JS_CANCELLED)) { slot = &g_jobs[i]; break; }
        }
        if (!slot) {
            for (int i = 0; i < MAX_JOBS; i++)
                if (!g_jobs[i].used) { slot = &g_jobs[i]; break; }
        }
        if (!slot) { pthread_mutex_unlock(&g_jobs_lock); respond_err(fd, 409, "too many active jobs"); return; }
        memset(slot, 0, sizeof *slot);
        slot->used = 1;
        slot->thread_running = 1;
        slot->id = ++g_job_seq;
        slot->wp_id = 0;
        snprintf(slot->title, sizeof slot->title, "Catalogue refresh");
        snprintf(slot->kind, sizeof slot->kind, "crawl");
        slot->started_ms = now_ms();
        slot->state = JS_NONE;
        snprintf(slot->message, sizeof slot->message, "Queued");
        int id = slot->id;
        g_crawl_job_id = id;
        if (pthread_create(&slot->thread, NULL, job_thread, slot) != 0) {
            slot->used = 0;
            slot->thread_running = 0;
            pthread_mutex_unlock(&g_jobs_lock);
            respond_err(fd, 500, "could not start the refresh thread");
            return;
        }
        pthread_detach(slot->thread);
        pthread_mutex_unlock(&g_jobs_lock);
        cJSON* o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "id", id);
        cJSON_AddBoolToObject(o, "ok", 1);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/test_capture") && !strcmp(method, "POST")) {
        cJSON* root = cJSON_ParseWithLength(body ? body : "", bodylen);
        if (!root) { respond_err(fd, 400, "bad json"); return; }
        const char* url = js(root, "url");
        const char* fname = js(root, "filename");
        char err[200] = {0};
        int id = create_job(900000, "Capture Test", url, "test", "test", fname, "", err, sizeof err);
        cJSON_Delete(root);
        if (id < 0) { respond_err(fd, 409, err); return; }
        cJSON* o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "id", id);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strncmp(path, "/api/job/", 9)) {
        int id = atoi(path + 9);
        const char* sub = strchr(path + 9, '/');
        int opened = sub && !strcmp(sub, "/opened");
        pthread_mutex_lock(&g_jobs_lock);
        job_t* j = job_by_id_locked(id);
        if (!j) { pthread_mutex_unlock(&g_jobs_lock); respond_err(fd, 404, "no such job"); return; }
        if (!strcmp(method, "POST") && opened) {
            j->dialog_opened = 1;
            pthread_mutex_unlock(&g_jobs_lock);
            cJSON* o = cJSON_CreateObject();
            cJSON_AddBoolToObject(o, "ok", 1);
            respond_json(fd, 200, o);
            cJSON_Delete(o);
            return;
        }
        cJSON* o = job_json_locked(j);
        pthread_mutex_unlock(&g_jobs_lock);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strncmp(path, "/api/cancel/", 12)) {
        int id = atoi(path + 12);
        pthread_mutex_lock(&g_jobs_lock);
        job_t* j = job_by_id_locked(id);
        if (j) {
            j->cancel = 1;
            j->paused = 0;
            if (j->state == JS_BROWSER || j->state == JS_PAUSED || j->state == JS_NONE) {
                j->state = JS_CANCELLED;
                snprintf(j->message, sizeof j->message, "Cancelled");
            }
        }
        pthread_mutex_unlock(&g_jobs_lock);
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", j != NULL);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strncmp(path, "/api/pause/", 11)) {
        int id = atoi(path + 11);
        int ok = 0;
        pthread_mutex_lock(&g_jobs_lock);
        job_t* j = job_by_id_locked(id);
        if (j && j->state == JS_DOWNLOADING) { j->paused = 1; j->state = JS_PAUSED; ok = 1;
            snprintf(j->message, sizeof j->message, "Paused"); }
        pthread_mutex_unlock(&g_jobs_lock);
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", ok);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strncmp(path, "/api/resume/", 12)) {
        int id = atoi(path + 12);
        int ok = 0;
        pthread_mutex_lock(&g_jobs_lock);
        job_t* j = job_by_id_locked(id);
        if (j && j->state == JS_PAUSED) { j->paused = 0; j->state = JS_DOWNLOADING; ok = 1;
            snprintf(j->message, sizeof j->message, "Downloading..."); }
        pthread_mutex_unlock(&g_jobs_lock);
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", ok);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/library/delete") && !strcmp(method, "POST")) {
        cJSON* root = cJSON_ParseWithLength(body ? body : "", bodylen);
        const char* name = root ? js(root, "name") : "";
        char safe[260];
        safe_filename(name, safe, sizeof safe);
        char p[600];
        snprintf(p, sizeof p, DL_DIR "/%s", safe);
        int ok = name && *name && unlink(p) == 0;
        if (root) cJSON_Delete(root);
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", ok);
        respond_json(fd, ok ? 200 : 404, o);
        cJSON_Delete(o);
        return;
    }
    respond_err(fd, 404, "no such endpoint");
}

/* ------------------------------------------------------------------ http server */

static void* conn_thread(void* arg) {
    int fd = (int)(intptr_t)arg;
    struct timeval tv = {10, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    char* buf = malloc(512 * 1024);
    if (!buf) { close(fd); return NULL; }
    size_t got = 0;
    char* hdr_end = NULL;
    while (got < 64 * 1024) {
        ssize_t n = recv(fd, buf + got, 64 * 1024 - got, 0);
        if (n <= 0) break;
        got += (size_t)n;
        buf[got] = 0;
        hdr_end = strstr(buf, "\r\n\r\n");
        if (hdr_end) break;
    }
    if (!hdr_end) { free(buf); close(fd); return NULL; }
    size_t header_len = (size_t)(hdr_end - buf) + 4;
    size_t content_len = 0;
    char* cl = strcasestr(buf, "Content-Length:");
    if (cl && cl < hdr_end) content_len = (size_t)atol(cl + 15);
    if (content_len > 400 * 1024) content_len = 400 * 1024;
    while (got < 512 * 1024 && got < header_len + content_len) {
        ssize_t n = recv(fd, buf + got, 512 * 1024 - got, 0);
        if (n <= 0) break;
        got += (size_t)n;
    }
    buf[got < 512 * 1024 ? got : 512 * 1024 - 1] = 0;
    char method[16] = {0}, target[2048] = {0};
    sscanf(buf, "%15s %2047s", method, target);
    char* q = strchr(target, '?');
    const char* query = NULL;
    if (q) { *q = 0; query = q + 1; }
    const char* body = (got > header_len) ? buf + header_len : "";
    size_t bodylen = got > header_len ? got - header_len : 0;
    if (bodylen > content_len && content_len > 0) bodylen = content_len;
    handle_api(fd, method, target, query, body, bodylen);
    free(buf);
    close(fd);
    return NULL;
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    mkdir_p(DATA_ROOT);
    mkdir_p(COVERS_DIR);
    mkdir_p(DL_DIR);
    mkdir_p(EXTRACT_DIR);
    mkdir_p(UPDATE_DIR);
    mkdir_p(DATA_ROOT "/tmp");

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) { slog("socket failed: %d", errno); return 1; }
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(SVC_PORT);
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(srv, (struct sockaddr*)&sa, sizeof sa) != 0) {
        slog("bind :%d failed: %d - another instance is already running, exiting", SVC_PORT, errno);
        close(srv);
        return 0;
    }
    if (listen(srv, 32) != 0) { slog("listen failed: %d", errno); close(srv); return 1; }

    slog("pspkgd %s starting", SVC_VERSION);
    curl_global_init(CURL_GLOBAL_DEFAULT);
    load_catalog();
    /* Bring back the release announced before a service restart so a prompt
       the app is still showing can be confirmed right away. */
    if (update_restore_pending()) slog("update: restored staged release %s from disk", g_upd_version);
    {
        pthread_t updt;
        if (pthread_create(&updt, NULL, update_loop_thread, NULL) == 0) pthread_detach(updt);
        else slog("update thread failed");
    }
    {
        pthread_t dth;
        if (pthread_create(&dth, NULL, diag_loop_thread, NULL) == 0) pthread_detach(dth);
    }
    slog("listening on :%d", SVC_PORT);

    while (!g_shutdown) {
        struct sockaddr_in ca;
        socklen_t cl = sizeof ca;
        int cfd = accept(srv, (struct sockaddr*)&ca, &cl);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            usleep(100000);
            continue;
        }
        pthread_t th;
        if (pthread_create(&th, NULL, conn_thread, (void*)(intptr_t)cfd) == 0) pthread_detach(th);
        else close(cfd);
    }
    return 0;
}
