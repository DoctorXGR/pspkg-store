// pspkg - native PS5 store app (PPSA99423)
//
// The console storefront for the pspkg PS4/PS5 game catalogue. The bundled
// service payload (pspkgd.elf, started through the console's ELF loader)
// serves the catalogue and resolves every download link on the console: the
// pspkg download page / link-vault / file-host pages are opened in the in-app
// browser dialog and the links are captured from the browser (Orbit Store /
// BlackBox style), then the file is downloaded, unpacked and handed to the PS5
// installer by the service. This app is the TV interface: category sidebar,
// cover grid, game details and download/install progress.
#define _GNU_SOURCE
#include <SDL2/SDL.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdarg.h>
#include <unistd.h>
#include <dirent.h>
#include <ctype.h>
#include <math.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>

#include "ui.h"
#include "net.h"
#include "json.h"
#include "browser_dialog.h"
#include "audio.h"
#include "brand_pspkg.h"

#define APP_VERSION "0.5.0"
#define SERVICE_BASE "http://127.0.0.1:34280"
/* The title's own package is mounted read-only at /app0 on every loader
   (ShadowMountPlus, fake apps), so the bundled payloads live there. /data is
   only visible inside the sandbox when the loader mounts it (e.g.
   ShadowMountPlus fakelib); keep those paths as fallbacks. */
#define SERVICE_ELF_APP "/app0/pspkgd.elf"
#define SERVICE_ELF_1 "/data/homebrew/PPSA99423/pspkgd.elf"
#define SERVICE_ELF_2 "/data/pspkgstore/pspkgd.elf"
/* Prefer the updater.elf that came with the downloaded release: the installed
   package's own updater.elf is the previous version's code. */
#define UPDATER_ELF_STAGE "/data/pspkgstore/update/stage/PPSA99423/updater.elf"
#define UPDATER_ELF_APP "/app0/updater.elf"
#define UPDATER_ELF_1 "/data/homebrew/PPSA99423/updater.elf"
#define UPDATER_ELF_2 "/data/pspkgstore/updater.elf"
#define CONF_FILE "/data/pspkgstore.conf"
/* /download0 is the title's persistent writable mount even when the loader
   gives the sandbox no /data. Log there when /data cannot be opened. */
#define LOG_FILE "/data/pspkgstore/app.log"
#define LOG_FALLBACK_DIR "/download0/pspkgstore"
#define LOG_FALLBACK_FILE LOG_FALLBACK_DIR "/app.log"
#define EGL_ROOT "/data/pspkgstore"
#define EGL_ROMS "/data/pspkgstore/downloads"
#define EGL_UPD "/data/pspkgstore/downloads"

#define COLS 5
#define VIS_ROWS 2
#define PAGE_SIZE 60
#define MAX_ITEMS 8192
#define CAT_PAGE_MAX 60
/* fetch the next catalogue page while the selection is this close to the end of
   what is loaded, so scrolling through the whole list never stalls on a seam */
#define PREFETCH_ITEMS 18
#define MAX_OPTIONS 16
#define COVER_CACHE 96
#define LIB_VIS_ROWS 8 /* library list rows on screen at once */
/* layout: left navigation rail + content column */
#define RAIL_W 252
#define CX 284
#define CR 1836
#define CW (CR - CX)

/* self-update prompt */
#define UPD_NOTES_MAX 8192
#define UPD_LINES_MAX 160
#define UPD_LINE_LEN 256
#define UPD_VIS_LINES 13

/* ------------------------------------------------------------------ colors
   Pspkg Store "chip & lime" theme: deep forest-black layers, warm white type,
   one electric lime accent and a mint secondary. Deliberately different from
   the switch-store / Orbit look (grey layers + orange accent + multicolour pad). */
#define C_BG0     0xFF060A08u
#define C_BG1     0xFF0E1913u
#define C_PANEL   0xFF111C16u
#define C_PANEL2  0xFF18271Eu
#define C_LINE    0x26FFFFFFu
#define C_LINE2   0x14FFFFFFu
#define C_TEXT    0xFFF2F6F0u
#define C_TEXT2   0xFFC6D2C9u
#define C_TEXT3   0xFF8FA095u
#define C_SOFT    0xFFB9C9BDu
#define C_MUTED   0xFF5E6F64u
#define C_FIELD   0x16FFFFFFu
#define C_FIELD_OPEN 0x2CC9F531u
#define C_WHITE   0xFFF3F7F0u
#define C_DARK    0xFF08100Bu
#define C_RED     0xFFC9F531u   /* pspkg electric lime accent */
#define C_RED2    0xFFE1F77Au
#define C_GREEN   0xFF4FE3B0u   /* mint: done / installed */
#define C_AMBER   0xFFF5C451u
#define C_BLUE    0xFF8FE3FFu
#define C_PURPLE  0xFFFFB07Au

#define HINT_CROSS    C_RED
#define HINT_CIRCLE   0xFFE7F0E8u
#define HINT_SQUARE   0xFF9FB3A5u
#define HINT_TRIANGLE C_GREEN

/* ------------------------------------------------------------------ types */

typedef struct {
    int id, media;
    char title[230];
    char date[16];
    char fmt[24];
    char hosts[48]; /* comma list: akirabox,datanodes,vikingfile */
    int ready;
} cat_item_t;

typedef struct {
    char url[2400];
    char label[200];
    char host[40];
    char kind[12];
    char filename[200];
    char fmt[24];
    char tid[16];
    char version[24];
    char region[12];
    char size[24];
    int mirror;
} option_t;

typedef struct {
    int id, media, installed;
    char title[230], date[16], formats[32], cover[320];
    char source[40];
    char size[24];
    char hosts[48]; /* comma list: akirabox,datanodes,vikingfile */
    char desc[720], dev[80], pub[80], genres[120];
    option_t opts[MAX_OPTIONS];
    int nopts;
    char err[200];
} detail_t;

typedef struct {
    int id;
    char name[64];
    int count;
} category_t;

typedef struct {
    int media;
    void* tex;
    int w, h;
    unsigned int last_used;
    unsigned int born; /* SDL ticks when the texture arrived (fade-in) */
} cover_entry_t;

typedef struct {
    int id, wp;
    char title[200];
    char kind[12];
    char host[40];
    char fmt[24];
    char link[2048];
    char state[24];
    char message[260];
    char error[260];
    char saved[240];
    double got, total, elapsed;
    double prev_got;
    unsigned int prev_ms;
    double speed;
    char speed_state[24]; /* state the speed was measured in (reset on change) */
} dl_item_t;

typedef struct { char name[200]; long long size; } egl_entry_t;

typedef enum {
    J_NONE = 0, J_STATUS, J_CATS, J_CATALOG, J_COVER, J_DETAIL, J_START_DL, J_START_TEST, J_JOB, J_JOBS,
    J_CANCEL, J_PAUSE, J_RESUME, J_OPENED, J_START_SVC, J_STOP_SVC, J_LIB, J_LIB_DEL, J_APPLY_UPD, J_UPD_CHECK,
    J_UPD_INSTALL, J_DIAG, J_INSTALL_FILE, J_REFRESH
} jkind_t;

typedef struct job {
    int kind;
    /* params */
    int a, b, c;
    char s1[8192], s2[256], s3[300];
    int gen, append, offset;

    /* results */
    volatile int done;
    int ok;
    char err[256];

    /* status */
    int s_catalog, s_crawling, s_cpage, s_cpages, s_ctotal, s_installed;
    int s_cretyring;
    int s_crawl_job;
    int s_verifying, s_vpending, s_cattotal;
    char s_version[24];
    double s_free, s_total;
    char s_cerr[200];
    char s_upd_state[24], s_upd_version[64], s_upd_msg[200];
    char s_upd_notes[UPD_NOTES_MAX];
    double s_upd_got, s_upd_total;
    int s_busy_jobs;

    /* library listing from the service (authoritative /data/pspkgstore/downloads scan) */
    egl_entry_t l_roms[120];
    egl_entry_t l_upd[120];
    int l_roms_n, l_upd_n;

    /* categories */
    category_t c_cats[20];
    int c_n;

    /* catalog */
    int cat_total, cat_n;
    cat_item_t cat_items[CAT_PAGE_MAX];

    /* cover */
    int cover_media;
    unsigned char* cover_buf;
    size_t cover_len;

    /* detail */
    detail_t detail;

    /* start/download job response */
    int new_job_id;

    /* job poll */
    char r_state[24], r_msg[260], r_err[260], r_browser[1200], r_saved[260];
    char r_fmt[24], r_link[2048], r_host[40];
    double r_got, r_total;
    int r_state_code;
    int r_dialog_opened;
    int r_browser_nonce;
    int r_http;

    /* jobs list */
    dl_item_t jobs[12];
    int jobs_n;
} job_t;

enum { SCR_CATALOG = 0, SCR_DETAIL = 1, SCR_LIBRARY = 2, SCR_DOWNLOADS = 3 };

typedef struct {
    int screen;
    int online;
    int status_fails;
    char conn_err[200];
    char svc_msg[200];
    char svc_err[240];
    unsigned int last_status_try, last_svc_try;
    unsigned int svc_sent_ms; /* when the payload was handed to the ELF loader */
    int inproc_tried;
    int inproc_started;
    int force_inproc; /* /data/pspkgstore.conf: inproc=1 (diagnostics) */
    char svc_version[24];
    int svc_restart_tried;
    int svc_restart_pending;
    unsigned int svc_restart_at;

    /* status */
    int catalog_count, crawling, crawl_page, crawl_pages, crawl_total, installed_count;
    int crawl_retrying;
    int crawl_job_id;
    int crawl_adopted;
    int verifying, verify_pending, catalog_total;
    char crawl_err[200];
    double free_bytes, total_bytes;
    int free_known;

    /* categories */
    category_t cats[20];
    int ncats;
    int cats_loaded;
    unsigned int cats_last_try; /* retry backoff while the first load fails */
    int cat_sel; /* index into cats */

    /* catalogue */
    int sort_idx; /* 0 az, 1 za, 2 new */
    int gen, gen_loaded;
    int total, offset, n;
    cat_item_t items[MAX_ITEMS];
    int sel, top_row;
    int cat_pending, cat_pending_offset, cat_pending_append;
    int cat_done; /* server has no more items (or the array is full) */
    char cat_err[200];
    int reload_keep_id;

    /* search (catalogue filter + on-screen keyboard overlay) */
    char search[64];
    char search_edit[64];
    int search_open;
    int search_kr, search_kc;

    /* covers */
    cover_entry_t covers[COVER_CACHE];
    unsigned int cover_tick;
    int cover_pending_media;
    int cover_bad[32]; /* media ids whose image could not be decoded */
    int ncover_bad;

    /* detail */
    detail_t d;
    int detail_pending;
    int detail_need;
    int detail_need_refresh; /* the queued detail request should bypass the cache */
    int detail_id;

    /* active download job */
    int job_id;
    int job_wp;
    char job_state[24];
    char job_msg[260];
    char job_err[260];
    char job_browser[1200];
    char job_saved[240];
    char job_fmt[24];
    char job_host[40];
    char job_link[2048];
    double job_got, job_total;
    double job_speed;
    double job_prev_got;
    unsigned int job_prev_ms;
    int job_speed_code; /* state code the speed was measured in */
    unsigned int job_last_poll;
    int job_browser_nonce;      /* browserNonce of the current browser stage (from the service) */
    int job_dialog_attempted;   /* last browserNonce we opened the dialog for */
    int dialog_cancel_sent;
    int dialog_active;
    int dialog_running;
    int dialog_close_requested;
    int dialog_close_attempts;
    unsigned int dialog_opened_ms;
    unsigned int dialog_close_next_ms;
    int dialog_failed;
    int job_post_pending;
    int job_pending_wp; /* game id of the start request currently in flight */
    int job_poll_fails;
    int start_dl_queued; /* Cross pressed; start as soon as the request slot is free */

    /* options */
    int opt_sel;

    /* library: 0 = Games (roms), 1 = Updates & DLC (updates); one cursor and
       scroll position per section so switching back remembers where you were */
    int lib_sec;
    int lib_sel[2];
    int lib_top[2];
    int lib_pending;
    unsigned int lib_last_poll;
    int lib_confirm; /* 0 none, 1 confirm delete, 2 delete request in flight */
    char lib_del_dir[16];
    char lib_del_name[200];
    char lib_note[220]; /* last delete result, shown next to the section tabs */
    int lib_note_err;
    unsigned int lib_note_ms;

    /* auto-update (service stages, app applies through updater.elf) */
    char upd_state[24], upd_version[64], upd_msg[200];
    int busy_jobs;
    unsigned int upd_apply_last;
    unsigned int upd_apply_at; /* ticks when the updater payload was sent */
    int upd_apply_sent;
    unsigned int upd_install_at; /* ticks of the last install POST (rate limit) */

    /* self-update prompt: release notes + explicit user confirmation */
    char upd_notes[UPD_NOTES_MAX];
    double upd_got, upd_total;
    int upd_check_sent;
    char upd_dismissed_version[64];
    int upd_prompt_open, upd_prompt_mode; /* mode 0 = ask, 1 = installing */
    char upd_prompt_version[64];
    int upd_notes_scroll, upd_nlines;
    char upd_lines[UPD_LINES_MAX][UPD_LINE_LEN];
    unsigned char upd_line_head[UPD_LINES_MAX];
    char upd_action_err[200];
    int upd_consent, upd_install_sent, upd_install_pending, upd_install_seen_active;
    unsigned int upd_check_at; /* SDL ticks when the last update check was requested */
    unsigned int upd_retry_at; /* when to retry a failed update check (0 = not scheduled) */
    int upd_check_retries;

    /* downloads window (all service jobs) */
    dl_item_t dl[12];
    int ndl;
    int ndl_active;
    int dl_pending;
    unsigned int dl_last_poll;
    int dl_sel_id;

    /* queued control actions (pause/resume/cancel) when another request is busy */
    int ctl_q_kind[8];
    int ctl_q_id[8];
    int ctl_q_head, ctl_q_tail;

    /* autotest */
    char autotest_url[300];
    char autotest_file[140];
    int autotest_started;
    int autotest_mode;

    /* cover/detail for selected */
    unsigned int last_cover_req_ms;
} app_t;

static app_t app;
static job_t* g_job = NULL;        /* foreground request: catalog/detail/start/update/control */
static job_t* g_status_job = NULL; /* background pollers never starve the UI request slot */
static job_t* g_cover_job = NULL;
static job_t* g_jobs_job = NULL;
static job_t* g_lib_job = NULL;
static job_t* g_jobpoll_job = NULL;
static job_t* g_diag_job = NULL;
static int g_diag_ready_sent = 0;
static int g_diag_error_sent = 0;
static void* g_brand_tex = NULL;   /* embedded pspkg dragon brand mark */
static int g_brand_w = 0, g_brand_h = 0;
static char g_last_crawl_err_logged[200] = ""; /* avoid logging the same crawl error every poll */
static volatile int g_running = 1;
static int g_catalog_shown = -1; /* total reported by the last loaded catalogue page */

static egl_entry_t g_egl_roms[120];
static int g_egl_roms_n;
static egl_entry_t g_egl_upd[120];
static int g_egl_upd_n;

static void sort_egl_entries(egl_entry_t* out, int n) {
    for (int i = 1; i < n; i++) {
        egl_entry_t key = out[i];
        int k = i - 1;
        while (k >= 0 && strcasecmp(out[k].name, key.name) > 0) { out[k + 1] = out[k]; k--; }
        out[k + 1] = key;
    }
}

/* ------------------------------------------------------------------ logging */

static SDL_SpinLock g_log_spin = 0;
static char g_log_path[160] = ""; /* first writable log destination (under g_log_spin) */

static int log_write_line(const char* path, const char* line) {
    FILE* f = fopen(path, "a");
    if (!f) return 0;
    time_t t = time(NULL);
    struct tm* tmv = localtime(&t);
    if (tmv) fprintf(f, "[%02d:%02d:%02d] ", tmv->tm_hour, tmv->tm_min, tmv->tm_sec);
    fputs(line, f);
    fputc('\n', f);
    fclose(f);
    return 1;
}

void logmsg(const char* fmt, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    SDL_AtomicLock(&g_log_spin);
    if (!g_log_path[0]) {
        if (log_write_line(LOG_FILE, line)) snprintf(g_log_path, sizeof g_log_path, "%s", LOG_FILE);
        else if (log_write_line(LOG_FALLBACK_FILE, line))
            snprintf(g_log_path, sizeof g_log_path, "%s", LOG_FALLBACK_FILE);
    } else if (!log_write_line(g_log_path, line)) {
        const char* alt = !strcmp(g_log_path, LOG_FILE) ? LOG_FALLBACK_FILE : LOG_FILE;
        if (log_write_line(alt, line)) snprintf(g_log_path, sizeof g_log_path, "%s", alt);
    }
    SDL_AtomicUnlock(&g_log_spin);
}

static const char* log_path(void) { return g_log_path[0] ? g_log_path : LOG_FILE; }

/* ------------------------------------------------------------------ helpers */

static void fmt_bytes(double b, char* out, size_t cap) {
    const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    int i = 0;
    while (b >= 1024.0 && i < 4) { b /= 1024.0; i++; }
    if (i == 0) snprintf(out, cap, "%.0f %s", b, units[i]);
    else if (b >= 100.0) snprintf(out, cap, "%.0f %s", b, units[i]);
    else snprintf(out, cap, "%.1f %s", b, units[i]);
}

/* Remaining time from bytes left and a bytes/sec speed (download or unpack).
   Writes "45s left", "3m 20s left" or "1h 05m left"; returns 0 and leaves
   out empty when there is no usable estimate. */
static int fmt_eta(double left_bytes, double speed, char* out, size_t cap) {
    if (out && cap) out[0] = 0;
    if (!out || cap < 8 || left_bytes <= 0 || speed <= 0) return 0;
    double secs = left_bytes / speed;
    if (secs < 0.5) secs = 0.5;
    if (secs > 99.0 * 3600.0) return 0;
    int s = (int)(secs + 0.5);
    if (s < 60) {
        snprintf(out, cap, "%ds left", s);
    } else if (s < 3600) {
        int m = s / 60, r = s % 60;
        if (r) snprintf(out, cap, "%dm %ds left", m, r);
        else snprintf(out, cap, "%dm left", m);
    } else {
        int h = s / 3600, m = (s % 3600) / 60;
        if (m) snprintf(out, cap, "%dh %dm left", h, m);
        else snprintf(out, cap, "%dh left", h);
    }
    return 1;
}

static const char* MONTHS[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
static void pretty_date(const char* iso, char* out, size_t cap) {
    int y = 0, m = 0, d = 0;
    if (iso && sscanf(iso, "%d-%d-%d", &y, &m, &d) == 3 && m >= 1 && m <= 12)
        snprintf(out, cap, "%d %s %d", d, MONTHS[m - 1], y);
    else snprintf(out, cap, "%s", iso ? iso : "");
}

static int str_ends_ci(const char* s, const char* suf) {
    size_t ls = strlen(s), lf = strlen(suf);
    if (ls < lf) return 0;
    return strcasecmp(s + ls - lf, suf) == 0;
}

static void json_escape_str(const char* in, char* out, size_t cap) {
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

static void url_encode_q(const char* in, char* out, size_t cap) {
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

static void mkdir_p_simple(const char* path) {
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') { *p = 0; mkdir(tmp, 0777); *p = '/'; }
    }
    mkdir(tmp, 0777);
}

static void load_conf(void) {
    FILE* f = fopen(CONF_FILE, "r");
    if (!f) return;
    char line[400];
    while (fgets(line, sizeof line, f)) {
        char* nl = strpbrk(line, "\r\n");
        if (nl) *nl = 0;
        if (!strncmp(line, "autotest=", 9)) {
            char* sep = strchr(line + 9, '|');
            if (sep) {
                *sep = 0;
                snprintf(app.autotest_url, sizeof app.autotest_url, "%s", line + 9);
                snprintf(app.autotest_file, sizeof app.autotest_file, "%s", sep + 1);
            } else {
                snprintf(app.autotest_url, sizeof app.autotest_url, "%s", line + 9);
            }
        } else if (!strncmp(line, "inproc=", 7)) {
            app.force_inproc = atoi(line + 7) != 0;
        }
    }
    fclose(f);
}

/* read remaining child output after writing all data (elfldr closes its side) */
static void drain_socket(int fd) {
    char tmp[256];
    struct timeval tv = {2, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    while (recv(fd, tmp, sizeof tmp, 0) > 0) {
    }
}

static __attribute__((noinline)) int stream_file_to_loader(const char* path, char* err, size_t errcap) {
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size < 1000) {
        snprintf(err, errcap, "payload file missing: %s", path);
        return -1;
    }
    char last[240] = {0};
    /* 9021 is the standard elfldr port (nexHEN / etaHEN / ps5-payload-sdk);
       9020 is the bootstrap loader some exploits leave listening. */
    const int ports[2] = {9021, 9020};
    for (int pi = 0; pi < 2; pi++) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) { snprintf(err, errcap, "socket failed (%d)", errno); return -1; }
        struct timeval tv = {5, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof sa);
        sa.sin_family = AF_INET;
        sa.sin_port = htons((unsigned short)ports[pi]);
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (connect(fd, (struct sockaddr*)&sa, sizeof sa) != 0) {
            snprintf(last, sizeof last,
                     "no ELF loader on port %d (enable ELF Loader / elfldr in your HEN)", ports[pi]);
            close(fd);
            continue;
        }
        FILE* f = fopen(path, "rb");
        if (!f) { snprintf(err, errcap, "cannot open payload: %s", path); close(fd); return -1; }
        char* buf = malloc(65536);
        if (!buf) { fclose(f); close(fd); snprintf(err, errcap, "out of memory"); return -1; }
        size_t n;
        int bad = 0;
        while ((n = fread(buf, 1, 65536, f)) > 0) {
            size_t off = 0;
            while (off < n) {
                ssize_t w = send(fd, buf + off, n - off, 0);
                if (w <= 0) { bad = 1; break; }
                off += (size_t)w;
            }
            if (bad) break;
        }
        free(buf);
        fclose(f);
        if (bad) { snprintf(err, errcap, "ELF loader stopped taking the payload"); close(fd); return -1; }
        shutdown(fd, SHUT_WR);
        drain_socket(fd);
        close(fd);
        return 0;
    }
    snprintf(err, errcap, "%s", last[0] ? last
             : "no ELF loader on port 9021 (enable ELF Loader / elfldr in your HEN)");
    return -1;
}

static const char* job_state_of(int code) {
    switch (code) {
        case 1: return "browser";
        case 3: return "downloading";
        case 4: return "extracting";
        case 5: return "done";
        case 6: return "failed";
        case 7: return "cancelled";
        case 8: return "paused";
        case 9: return "installing";
        default: return "idle";
    }
}
static int state_code(const char* s) {
    if (!s) return 0;
    if (!strcmp(s, "browser")) return 1;
    if (!strcmp(s, "downloading")) return 3;
    if (!strcmp(s, "extracting")) return 4;
    if (!strcmp(s, "done")) return 5;
    if (!strcmp(s, "failed")) return 6;
    if (!strcmp(s, "cancelled")) return 7;
    if (!strcmp(s, "paused")) return 8;
    if (!strcmp(s, "installing")) return 9;
    return 0;
}
static int job_terminal(const char* s) {
    return !strcmp(s, "done") || !strcmp(s, "failed") || !strcmp(s, "cancelled");
}
static int job_active_now(void) { return app.job_id > 0 && app.job_state[0] && !job_terminal(app.job_state); }

/* ------------------------------------------------------------------ cover cache */

static cover_entry_t* cover_find(int media) {
    for (int i = 0; i < COVER_CACHE; i++)
        if (app.covers[i].tex && app.covers[i].media == media) {
            app.covers[i].last_used = ++app.cover_tick;
            return &app.covers[i];
        }
    return NULL;
}

static void cover_put(int media, void* tex, int w, int h) {
    int slot = -1, oldest = 0;
    unsigned int oldest_used = 0xFFFFFFFFu;
    for (int i = 0; i < COVER_CACHE; i++) {
        if (!app.covers[i].tex) { slot = i; break; }
        if (app.covers[i].last_used < oldest_used) { oldest_used = app.covers[i].last_used; oldest = i; }
    }
    if (slot < 0) {
        slot = oldest;
        if (app.covers[slot].tex) ui_img_free(app.covers[slot].tex);
    }
    app.covers[slot].media = media;
    app.covers[slot].tex = tex;
    app.covers[slot].w = w;
    app.covers[slot].h = h;
    app.covers[slot].last_used = ++app.cover_tick;
    app.covers[slot].born = SDL_GetTicks() ? SDL_GetTicks() : 1u;
}

static void cover_clear_all(void) {
    for (int i = 0; i < COVER_CACHE; i++) {
        if (app.covers[i].tex) ui_img_free(app.covers[i].tex);
        app.covers[i].tex = NULL;
        app.covers[i].media = 0;
    }
}

/* Unsupported cover formats (e.g. AVIF) must not be re-requested forever. */
static int cover_is_bad(int media) {
    for (int i = 0; i < app.ncover_bad; i++)
        if (app.cover_bad[i] == media) return 1;
    return 0;
}

static void cover_mark_bad(int media) {
    if (media <= 0 || cover_is_bad(media)) return;
    if (app.ncover_bad < 32) app.cover_bad[app.ncover_bad++] = media;
}

/* ------------------------------------------------------------------ workers */

static int start_job(job_t* j);
static void request_diag_upload(const char* reason);

static int thread_main(void* arg) {
    job_t* j = (job_t*)arg;
    char url[1800], err[256] = {0};
    http_resp r;

    if (j->kind == J_STATUS) {
        snprintf(url, sizeof url, "%s/api/status", SERVICE_BASE);
        if (http_request("GET", url, NULL, NULL, &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else if (r.status != 200 || !r.body) { snprintf(j->err, sizeof j->err, "service HTTP %d", r.status); http_resp_free(&r); }
        else {
            jval* root = json_parse(r.body);
            http_resp_free(&r);
            if (!root) snprintf(j->err, sizeof j->err, "bad status JSON");
            else {
                snprintf(j->s_version, sizeof j->s_version, "%s", jstr(jget(root, "version"), ""));
                j->s_catalog = jint(jget(root, "catalog"), 0);
                j->s_crawling = jbool(jget(root, "crawling"), 0);
                j->s_cretyring = jbool(jget(root, "crawlRetrying"), 0);
                j->s_cpage = jint(jget(root, "crawlPage"), 0);
                j->s_cpages = jint(jget(root, "crawlPages"), 0);
                j->s_ctotal = jint(jget(root, "crawlTotal"), 0);
                j->s_installed = jint(jget(root, "installed"), 0);
                j->s_verifying = jbool(jget(root, "verifying"), 0);
                j->s_vpending = jint(jget(root, "verifyPending"), 0);
                j->s_cattotal = jint(jget(root, "catalogTotal"), 0);
                j->s_free = jnum(jget(root, "freeBytes"), 0);
                j->s_total = jnum(jget(root, "totalBytes"), 0);
                snprintf(j->s_cerr, sizeof j->s_cerr, "%s", jstr(jget(root, "crawlError"), ""));
                j->s_busy_jobs = jint(jget(root, "busyJobs"), 0);
                j->s_crawl_job = jint(jget(root, "crawlJobId"), 0);
                snprintf(j->s_upd_state, sizeof j->s_upd_state, "%s", jstr(jget(root, "updateState"), ""));
                snprintf(j->s_upd_version, sizeof j->s_upd_version, "%s", jstr(jget(root, "updateVersion"), ""));
                snprintf(j->s_upd_msg, sizeof j->s_upd_msg, "%s", jstr(jget(root, "updateMessage"), ""));
                snprintf(j->s_upd_notes, sizeof j->s_upd_notes, "%s", jstr(jget(root, "updateNotes"), ""));
                j->s_upd_got = jnum(jget(root, "updateGot"), 0);
                j->s_upd_total = jnum(jget(root, "updateTotal"), 0);
                json_free(root);
                j->ok = 1;
            }
        }
    } else if (j->kind == J_CATS) {
        snprintf(url, sizeof url, "%s/api/categories", SERVICE_BASE);
        if (http_request("GET", url, NULL, NULL, &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else if (r.status != 200 || !r.body) { snprintf(j->err, sizeof j->err, "HTTP %d", r.status); http_resp_free(&r); }
        else {
            jval* root = json_parse(r.body);
            http_resp_free(&r);
            if (!root) snprintf(j->err, sizeof j->err, "bad categories JSON");
            else {
                jval* items = jget(root, "items");
                int n = jlen(items);
                j->c_n = 0;
                for (int i = 0; i < n && j->c_n < 20; i++) {
                    jval* it = jat(items, i);
                    category_t* c = &j->c_cats[j->c_n];
                    c->id = jint(jget(it, "id"), 0);
                    snprintf(c->name, sizeof c->name, "%s", jstr(jget(it, "name"), "?"));
                    c->count = jint(jget(it, "count"), 0);
                    j->c_n++;
                }
                json_free(root);
                j->ok = 1;
            }
        }
    } else if (j->kind == J_CATALOG) {
        const char* sorts[] = {"az", "za", "new"};
        char qenc[220] = {0};
        if (j->s2[0]) url_encode_q(j->s2, qenc, sizeof qenc);
        snprintf(url, sizeof url, "%s/api/catalog?cat=%d&sort=%s&offset=%d&limit=%d%s%s", SERVICE_BASE, j->a,
                 sorts[j->b % 3], j->offset, PAGE_SIZE, qenc[0] ? "&q=" : "", qenc);
        if (http_request("GET", url, NULL, NULL, &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else if (r.status != 200 || !r.body) { snprintf(j->err, sizeof j->err, "HTTP %d", r.status); http_resp_free(&r); }
        else {
            jval* root = json_parse(r.body);
            http_resp_free(&r);
            if (!root) snprintf(j->err, sizeof j->err, "bad catalog JSON");
            else {
                j->cat_total = jint(jget(root, "total"), 0);
                jval* items = jget(root, "items");
                int n = jlen(items);
                if (n > CAT_PAGE_MAX) n = CAT_PAGE_MAX;
                for (int i = 0; i < n; i++) {
                    jval* it = jat(items, i);
                    cat_item_t* c = &j->cat_items[i];
                    memset(c, 0, sizeof *c);
                    c->id = jint(jget(it, "id"), 0);
                    c->media = jint(jget(it, "media"), 0);
                    snprintf(c->title, sizeof c->title, "%s", jstr(jget(it, "title"), ""));
                    snprintf(c->date, sizeof c->date, "%.10s", jstr(jget(it, "date"), ""));
                    snprintf(c->fmt, sizeof c->fmt, "%s", jstr(jget(it, "fmt"), "FPKG"));
                    snprintf(c->hosts, sizeof c->hosts, "%s", jstr(jget(it, "hosts"), ""));
                    c->ready = jbool(jget(it, "ready"), 0);
                }
                j->cat_n = n;
                json_free(root);
                j->ok = 1;
            }
        }
    } else if (j->kind == J_COVER) {
        snprintf(url, sizeof url, "%s/api/cover/%d", SERVICE_BASE, j->a);
        if (http_request("GET", url, NULL, NULL, &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else if (r.status != 200 || !r.body || r.len < 64) { snprintf(j->err, sizeof j->err, "cover HTTP %d", r.status); http_resp_free(&r); }
        else {
            j->cover_media = j->a;
            j->cover_buf = (unsigned char*)r.body;
            j->cover_len = r.len;
            r.body = NULL;
            j->ok = 1;
        }
    } else if (j->kind == J_DETAIL) {
        snprintf(url, sizeof url, "%s/api/game/%d%s", SERVICE_BASE, j->a, j->b ? "?refresh=1" : "");
        if (http_request("GET", url, NULL, NULL, &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else if (r.status != 200 || !r.body) { snprintf(j->err, sizeof j->err, "HTTP %d", r.status); http_resp_free(&r); }
        else {
            jval* root = json_parse(r.body);
            http_resp_free(&r);
            if (!root) snprintf(j->err, sizeof j->err, "bad detail JSON");
            else {
                detail_t* d = &j->detail;
                memset(d, 0, sizeof *d);
                d->id = jint(jget(root, "id"), j->a);
                d->media = jint(jget(root, "media"), 0);
                d->installed = jbool(jget(root, "installed"), 0);
                snprintf(d->title, sizeof d->title, "%s", jstr(jget(root, "title"), ""));
                snprintf(d->date, sizeof d->date, "%.10s", jstr(jget(root, "date"), ""));
                snprintf(d->formats, sizeof d->formats, "%s", jstr(jget(root, "formats"), "FPKG"));
                snprintf(d->cover, sizeof d->cover, "%s", jstr(jget(root, "cover"), ""));
                snprintf(d->source, sizeof d->source, "%s", jstr(jget(root, "source"), "pspkg.com"));
                snprintf(d->size, sizeof d->size, "%s", jstr(jget(root, "size"), ""));
                snprintf(d->hosts, sizeof d->hosts, "%s", jstr(jget(root, "hosts"), ""));
                snprintf(d->desc, sizeof d->desc, "%s", jstr(jget(root, "description"), ""));
                snprintf(d->dev, sizeof d->dev, "%s", jstr(jget(root, "developer"), ""));
                snprintf(d->pub, sizeof d->pub, "%s", jstr(jget(root, "publisher"), ""));
                snprintf(d->genres, sizeof d->genres, "%s", jstr(jget(root, "genres"), ""));
                jval* opts = jget(root, "options");
                int n = jlen(opts);
                for (int i = 0; i < n && d->nopts < MAX_OPTIONS; i++) {
                    jval* o = jat(opts, i);
                    option_t* op = &d->opts[d->nopts++];
                    memset(op, 0, sizeof *op);
                    snprintf(op->url, sizeof op->url, "%s", jstr(jget(o, "url"), ""));
                    snprintf(op->label, sizeof op->label, "%s", jstr(jget(o, "label"), "Download"));
                    snprintf(op->host, sizeof op->host, "%s", jstr(jget(o, "host"), ""));
                    snprintf(op->kind, sizeof op->kind, "%s", jstr(jget(o, "kind"), "game"));
                    snprintf(op->filename, sizeof op->filename, "%s", jstr(jget(o, "filename"), ""));
                    snprintf(op->fmt, sizeof op->fmt, "%s", jstr(jget(o, "fmt"), d->formats[0] ? d->formats : "FPKG"));
                    snprintf(op->tid, sizeof op->tid, "%s", jstr(jget(o, "titleId"), ""));
                    snprintf(op->version, sizeof op->version, "%s", jstr(jget(o, "version"), ""));
                    snprintf(op->region, sizeof op->region, "%s", jstr(jget(o, "region"), ""));
                    snprintf(op->size, sizeof op->size, "%s", jstr(jget(o, "size"), d->size));
                    op->mirror = jbool(jget(o, "mirror"), 0);
                }
                json_free(root);
                j->ok = 1;
            }
        }
    } else if (j->kind == J_START_DL || j->kind == J_START_TEST) {
        snprintf(url, sizeof url, "%s/api/%s", SERVICE_BASE, j->kind == J_START_DL ? "download" : "test_capture");
        if (http_request("POST", url, NULL, j->s1, &r, err, sizeof err) != 0) {
            snprintf(j->err, sizeof j->err, "%s", err);
        } else if (r.status != 200 || !r.body) {
            if (r.body) {
                jval* root = json_parse(r.body);
                snprintf(j->err, sizeof j->err, "%s", root ? jstr(jget(root, "error"), "service refused the download") : "service refused the download");
                if (root) json_free(root);
            } else snprintf(j->err, sizeof j->err, "HTTP %d", r.status);
            http_resp_free(&r);
        } else {
            jval* root = json_parse(r.body);
            http_resp_free(&r);
            if (!root) snprintf(j->err, sizeof j->err, "bad start JSON");
            else {
                j->new_job_id = jint(jget(root, "id"), 0);
                json_free(root);
                j->ok = j->new_job_id > 0;
                if (!j->ok) snprintf(j->err, sizeof j->err, "service returned no job id");
            }
        }
    } else if (j->kind == J_JOB) {
        snprintf(url, sizeof url, "%s/api/job/%d", SERVICE_BASE, j->a);
        if (http_request("GET", url, NULL, NULL, &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else if (r.status != 200 || !r.body) { j->r_http = (int)r.status; snprintf(j->err, sizeof j->err, "HTTP %d", r.status); http_resp_free(&r); }
        else {
            jval* root = json_parse(r.body);
            http_resp_free(&r);
            if (!root) snprintf(j->err, sizeof j->err, "bad job JSON");
            else {
                snprintf(j->r_state, sizeof j->r_state, "%s", jstr(jget(root, "state"), "idle"));
                snprintf(j->r_msg, sizeof j->r_msg, "%s", jstr(jget(root, "message"), ""));
                snprintf(j->r_err, sizeof j->r_err, "%s", jstr(jget(root, "error"), ""));
                snprintf(j->r_browser, sizeof j->r_browser, "%s", jstr(jget(root, "browserUrl"), ""));
                snprintf(j->r_saved, sizeof j->r_saved, "%s", jstr(jget(root, "savedName"), ""));
                snprintf(j->r_fmt, sizeof j->r_fmt, "%s", jstr(jget(root, "fmt"), ""));
                snprintf(j->r_host, sizeof j->r_host, "%s", jstr(jget(root, "host"), ""));
                {
                    const char* direct = jstr(jget(root, "directUrl"), "");
                    const char* optu = jstr(jget(root, "optionUrl"), "");
                    snprintf(j->r_link, sizeof j->r_link, "%s", direct[0] ? direct : optu);
                }
                j->r_got = jnum(jget(root, "got"), 0);
                j->r_total = jnum(jget(root, "total"), 0);
                j->r_browser_nonce = jint(jget(root, "browserNonce"), 0);
                j->r_dialog_opened = jbool(jget(root, "dialogOpened"), 0);
                j->r_state_code = 0;
                if (!strcmp(j->r_state, "browser")) j->r_state_code = 1;
                else if (!strcmp(j->r_state, "downloading")) j->r_state_code = 3;
                else if (!strcmp(j->r_state, "extracting")) j->r_state_code = 4;
                else if (!strcmp(j->r_state, "done")) j->r_state_code = 5;
                else if (!strcmp(j->r_state, "failed")) j->r_state_code = 6;
                else if (!strcmp(j->r_state, "cancelled")) j->r_state_code = 7;
                else if (!strcmp(j->r_state, "paused")) j->r_state_code = 8;
                else if (!strcmp(j->r_state, "installing")) j->r_state_code = 9;
                json_free(root);
                j->ok = 1;
            }
        }
    } else if (j->kind == J_INSTALL_FILE || j->kind == J_REFRESH) {
        snprintf(url, sizeof url, "%s/api/%s", SERVICE_BASE, j->kind == J_REFRESH ? "catalog/refresh" : "install");
        if (http_request("POST", url, NULL, j->s1, &r, err, sizeof err) != 0) {
            snprintf(j->err, sizeof j->err, "%s", err);
        } else if (r.status != 200 || !r.body) {
            if (r.body) {
                jval* root = json_parse(r.body);
                snprintf(j->err, sizeof j->err, "%s", root ? jstr(jget(root, "error"), "request refused") : "request refused");
                if (root) json_free(root);
            } else snprintf(j->err, sizeof j->err, "HTTP %d", r.status);
            http_resp_free(&r);
        } else {
            jval* root = json_parse(r.body);
            http_resp_free(&r);
            if (!root) snprintf(j->err, sizeof j->err, "bad answer");
            else {
                j->new_job_id = jint(jget(root, "id"), 0);
                json_free(root);
                j->ok = j->new_job_id > 0;
                if (!j->ok) snprintf(j->err, sizeof j->err, "service returned no job id");
            }
        }
    } else if (j->kind == J_JOBS) {
        snprintf(url, sizeof url, "%s/api/jobs", SERVICE_BASE);
        if (http_request("GET", url, NULL, NULL, &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else if (r.status != 200 || !r.body) { snprintf(j->err, sizeof j->err, "HTTP %d", r.status); http_resp_free(&r); }
        else {
            jval* root = json_parse(r.body);
            http_resp_free(&r);
            if (!root) snprintf(j->err, sizeof j->err, "bad jobs JSON");
            else {
                jval* arr = jget(root, "jobs");
                int n = jlen(arr);
                j->jobs_n = 0;
                for (int i = 0; i < n && j->jobs_n < 12; i++) {
                    jval* it = jat(arr, i);
                    dl_item_t* d = &j->jobs[j->jobs_n++];
                    memset(d, 0, sizeof *d);
                    d->id = jint(jget(it, "id"), 0);
                    d->wp = jint(jget(it, "wpId"), 0);
                    snprintf(d->title, sizeof d->title, "%s", jstr(jget(it, "title"), ""));
                    snprintf(d->kind, sizeof d->kind, "%s", jstr(jget(it, "kind"), "game"));
                    snprintf(d->host, sizeof d->host, "%s", jstr(jget(it, "host"), ""));
                    snprintf(d->fmt, sizeof d->fmt, "%s", jstr(jget(it, "fmt"), ""));
                    {
                        const char* direct = jstr(jget(it, "directUrl"), "");
                        const char* optu = jstr(jget(it, "optionUrl"), "");
                        snprintf(d->link, sizeof d->link, "%s", direct[0] ? direct : optu);
                    }
                    snprintf(d->state, sizeof d->state, "%s", jstr(jget(it, "state"), "idle"));
                    snprintf(d->message, sizeof d->message, "%s", jstr(jget(it, "message"), ""));
                    snprintf(d->error, sizeof d->error, "%s", jstr(jget(it, "error"), ""));
                    snprintf(d->saved, sizeof d->saved, "%s", jstr(jget(it, "savedName"), ""));
                    d->got = jnum(jget(it, "got"), 0);
                    d->total = jnum(jget(it, "total"), 0);
                    d->elapsed = jnum(jget(it, "elapsedMs"), 0);
                }
                json_free(root);
                j->ok = 1;
            }
        }
    } else if (j->kind == J_OPENED) {
        snprintf(url, sizeof url, "%s/api/job/%d/opened", SERVICE_BASE, j->a);
        if (http_request("POST", url, NULL, "{}", &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else { http_resp_free(&r); j->ok = 1; }
    } else if (j->kind == J_CANCEL || j->kind == J_PAUSE || j->kind == J_RESUME) {
        const char* ep = j->kind == J_CANCEL ? "cancel" : j->kind == J_PAUSE ? "pause" : "resume";
        snprintf(url, sizeof url, "%s/api/%s/%d", SERVICE_BASE, ep, j->a);
        if (http_request("POST", url, NULL, "{}", &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else {
            int ok = r.status == 200;
            if (r.body) {
                jval* root = json_parse(r.body);
                if (root) {
                    ok = jbool(jget(root, "ok"), ok);
                    json_free(root);
                }
            }
            http_resp_free(&r);
            j->ok = ok;
            if (!ok) snprintf(j->err, sizeof j->err, "service refused the %s", ep);
        }
    } else if (j->kind == J_START_SVC) {
        char e[240] = {0};
        char last_err[240] = {0};
        const char* paths[3] = {SERVICE_ELF_APP, SERVICE_ELF_1, SERVICE_ELF_2};
        int rc = -1;
        for (int i = 0; i < 3 && rc != 0; i++) {
            struct stat st;
            if (stat(paths[i], &st) != 0 || st.st_size < 1000) continue;
            rc = stream_file_to_loader(paths[i], e, sizeof e);
            if (rc == 0) snprintf(j->s1, sizeof j->s1, "%s", paths[i]);
            else snprintf(last_err, sizeof last_err, "%s", e);
        }
        if (rc == 0) {
            j->ok = 1;
            /* give elfldr a moment to spawn and bind the service port */
            SDL_Delay(1200);
        } else {
            snprintf(j->err, sizeof j->err, "%s",
                     last_err[0] ? last_err : "no bundled pspkgd.elf found (app0 / data)");
        }
    } else if (j->kind == J_STOP_SVC) {
        snprintf(url, sizeof url, "%s/api/shutdown", SERVICE_BASE);
        if (http_request("POST", url, NULL, "{}", &r, err, sizeof err) == 0) http_resp_free(&r);
        else logmsg("service shutdown request: %s", err);
        SDL_Delay(800);
        j->ok = 1;
    } else if (j->kind == J_LIB) {
        snprintf(url, sizeof url, "%s/api/library", SERVICE_BASE);
        if (http_request("GET", url, NULL, NULL, &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else if (r.status != 200 || !r.body) { snprintf(j->err, sizeof j->err, "HTTP %d", r.status); http_resp_free(&r); }
        else {
            jval* root = json_parse(r.body);
            http_resp_free(&r);
            if (!root) snprintf(j->err, sizeof j->err, "bad library JSON");
            else {
                jval* files = jget(root, "files");
                int n = jlen(files);
                j->l_roms_n = 0;
                j->l_upd_n = 0;
                for (int i = 0; i < n; i++) {
                    jval* it = jat(files, i);
                    const char* name = jstr(jget(it, "name"), "");
                    if (!name[0]) continue;
                    int is_upd = !strcmp(jstr(jget(it, "dir"), "roms"), "updates");
                    egl_entry_t* dst;
                    if (is_upd) {
                        if (j->l_upd_n >= 120) continue;
                        dst = &j->l_upd[j->l_upd_n++];
                    } else {
                        if (j->l_roms_n >= 120) continue;
                        dst = &j->l_roms[j->l_roms_n++];
                    }
                    memset(dst, 0, sizeof *dst);
                    snprintf(dst->name, sizeof dst->name, "%s", name);
                    dst->size = (long long)jnum(jget(it, "size"), 0);
                }
                json_free(root);
                j->ok = 1;
            }
        }
    } else if (j->kind == J_LIB_DEL) {
        snprintf(url, sizeof url, "%s/api/library/delete", SERVICE_BASE);
        if (http_request("POST", url, NULL, j->s1, &r, err, sizeof err) != 0) {
            snprintf(j->err, sizeof j->err, "%s", err);
        } else {
            int ok = r.status == 200;
            int status = (int)r.status;
            if (r.body) {
                jval* root = json_parse(r.body);
                if (root) {
                    ok = jbool(jget(root, "ok"), ok);
                    if (!ok) snprintf(j->err, sizeof j->err, "%s", jstr(jget(root, "error"), "service refused the delete"));
                    json_free(root);
                }
            }
            http_resp_free(&r);
            j->ok = ok;
            if (!ok && !j->err[0]) snprintf(j->err, sizeof j->err, "service refused the delete (HTTP %d)", status);
        }
    } else if (j->kind == J_APPLY_UPD) {
        char e[240] = {0};
        const char* paths[4] = {UPDATER_ELF_STAGE, UPDATER_ELF_APP, UPDATER_ELF_1, UPDATER_ELF_2};
        int rc = -1;
        for (int i = 0; i < 4 && rc != 0; i++) {
            struct stat st;
            if (stat(paths[i], &st) != 0 || st.st_size < 1000) continue;
            rc = stream_file_to_loader(paths[i], e, sizeof e);
            if (rc == 0) snprintf(j->s1, sizeof j->s1, "%s", paths[i]);
        }
        if (rc == 0) j->ok = 1;
        else snprintf(j->err, sizeof j->err, "%s", e[0] ? e : "cannot send updater to elfldr");
    } else if (j->kind == J_UPD_CHECK) {
        snprintf(url, sizeof url, "%s/api/update/check", SERVICE_BASE);
        if (http_request("POST", url, NULL, "{}", &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else {
            j->ok = r.status == 200;
            if (!j->ok) snprintf(j->err, sizeof j->err, "update check HTTP %d", r.status);
            else if (r.body) {
                /* the check response is a full update status snapshot: use it
                   right away instead of waiting for the next /api/status poll */
                jval* root = json_parse(r.body);
                if (root) {
                    snprintf(j->s_upd_state, sizeof j->s_upd_state, "%s", jstr(jget(root, "state"), ""));
                    snprintf(j->s_upd_version, sizeof j->s_upd_version, "%s", jstr(jget(root, "version"), ""));
                    snprintf(j->s_upd_msg, sizeof j->s_upd_msg, "%s", jstr(jget(root, "message"), ""));
                    snprintf(j->s_upd_notes, sizeof j->s_upd_notes, "%s", jstr(jget(root, "notes"), ""));
                    j->s_upd_got = jnum(jget(root, "got"), 0);
                    j->s_upd_total = jnum(jget(root, "total"), 0);
                    json_free(root);
                }
            }
            http_resp_free(&r);
        }
    } else if (j->kind == J_UPD_INSTALL) {
        snprintf(url, sizeof url, "%s/api/update/install", SERVICE_BASE);
        if (http_request("POST", url, NULL, "{}", &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else {
            int ok = r.status == 200;
            if (r.body) {
                jval* root = json_parse(r.body);
                if (root) {
                    ok = jbool(jget(root, "ok"), ok);
                    if (!ok) snprintf(j->err, sizeof j->err, "%s", jstr(jget(root, "error"), "service refused the update install"));
                    /* the install response also carries the fresh update snapshot */
                    snprintf(j->s_upd_state, sizeof j->s_upd_state, "%s", jstr(jget(root, "state"), ""));
                    snprintf(j->s_upd_version, sizeof j->s_upd_version, "%s", jstr(jget(root, "version"), ""));
                    snprintf(j->s_upd_msg, sizeof j->s_upd_msg, "%s", jstr(jget(root, "message"), ""));
                    snprintf(j->s_upd_notes, sizeof j->s_upd_notes, "%s", jstr(jget(root, "notes"), ""));
                    j->s_upd_got = jnum(jget(root, "got"), 0);
                    j->s_upd_total = jnum(jget(root, "total"), 0);
                    json_free(root);
                }
            }
            http_resp_free(&r);
            j->ok = ok;
            if (!ok && !j->err[0]) snprintf(j->err, sizeof j->err, "service refused the update install");
        }
    } else if (j->kind == J_DIAG) {
        snprintf(url, sizeof url, "%s/api/diag/upload", SERVICE_BASE);
        char body[200];
        snprintf(body, sizeof body, "{\"reason\":\"%s\"}", j->s2[0] ? j->s2 : "app");
        if (http_request("POST", url, NULL, body, &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else {
            j->ok = r.status == 200;
            http_resp_free(&r);
        }
    }
    __sync_synchronize();
    j->done = 1;
    return 0;
}

static int start_job_slot(job_t** slot, job_t* j) {
    if (*slot) { free(j); return 0; }
    j->done = 0;
    *slot = j;
    SDL_Thread* th = SDL_CreateThreadWithStackSize(thread_main, "job", 512 * 1024, j);
    if (!th) { logmsg("SDL_CreateThread failed"); *slot = NULL; free(j); return 0; }
    /* Threads are joinable by default; without detaching, every request leaks
       a thread handle and after enough requests SDL_CreateThread fails for
       good (the app froze after a few minutes of catalogue/cover requests). */
    SDL_DetachThread(th);
    return 1;
}

static int start_job(job_t* j) { return start_job_slot(&g_job, j); }

/* ------------------------------------------------------------------ input */

enum {
    PB_A = 0, PB_B, PB_X, PB_Y,
    PB_UP, PB_DOWN, PB_LEFT, PB_RIGHT,
    PB_L1, PB_R1, PB_L2, PB_R2, PB_START, PB_L3, PB_R3,
    PB_COUNT
};

static SDL_GameController* g_pad = NULL;
static int g_prev[PB_COUNT];
static Uint32 g_hold_start[PB_COUNT];
static Uint32 g_last_rep[PB_COUNT];
static int g_hits[PB_COUNT];

static int pad_raw(int b) {
    if (!g_pad) return 0;
    switch (b) {
        case PB_A: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_A);
        case PB_B: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_B);
        case PB_X: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_X);
        case PB_Y: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_Y);
        case PB_UP: {
            int d = SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_DPAD_UP);
            int a = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_LEFTY) < -14000;
            return d || a;
        }
        case PB_DOWN: {
            int d = SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_DPAD_DOWN);
            int a = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_LEFTY) > 14000;
            return d || a;
        }
        case PB_LEFT: {
            int d = SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_DPAD_LEFT);
            int a = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_LEFTX) < -14000;
            return d || a;
        }
        case PB_RIGHT: {
            int d = SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_DPAD_RIGHT);
            int a = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_LEFTX) > 14000;
            return d || a;
        }
        case PB_L1: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_LEFTSHOULDER);
        case PB_R1: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER);
        case PB_L2: return SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 8000;
        case PB_R2: return SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 8000;
        case PB_START: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_START);
        case PB_L3: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_LEFTSTICK);
        case PB_R3: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_RIGHTSTICK);
    }
    return 0;
}

static void pad_open(void) {
    int n = SDL_NumJoysticks();
    for (int i = 0; i < n; i++) {
        if (!g_pad && SDL_IsGameController(i)) g_pad = SDL_GameControllerOpen(i);
    }
    if (g_pad) logmsg("pad opened: %s", SDL_GameControllerName(g_pad));
    else logmsg("no game controller opened");
}

static void input_update(Uint32 now) {
    SDL_GameControllerUpdate();
    for (int b = 0; b < PB_COUNT; b++) {
        int v = pad_raw(b);
        if (v && !g_prev[b]) {
            g_hits[b] = 1;
            g_hold_start[b] = now;
            g_last_rep[b] = now;
        } else if (v && g_prev[b] && (b == PB_UP || b == PB_DOWN || b == PB_LEFT || b == PB_RIGHT)) {
            if (now - g_hold_start[b] > 420 && now - g_last_rep[b] > 105) {
                g_hits[b] = 1;
                g_last_rep[b] = now;
            }
        }
        g_prev[b] = v;
    }
}

static void search_append(const char* s);
static void search_backspace(void);
static void search_apply(void);
static void search_close(void);

static void pump_events(void) {
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_QUIT) g_running = 0;
        if (e.type == SDL_CONTROLLERDEVICEADDED && !g_pad) g_pad = SDL_GameControllerOpen(e.cdevice.which);
        if (e.type == SDL_CONTROLLERDEVICEREMOVED && g_pad) { SDL_GameControllerClose(g_pad); g_pad = NULL; }
        if (e.type == SDL_TEXTINPUT && app.search_open) {
            search_append(e.text.text);
            continue;
        }
        if (e.type == SDL_KEYDOWN && !e.key.repeat) {
            if (app.search_open) {
                if (e.key.keysym.sym == SDLK_BACKSPACE) search_backspace();
                else if (e.key.keysym.sym == SDLK_RETURN || e.key.keysym.sym == SDLK_KP_ENTER) search_apply();
                else if (e.key.keysym.sym == SDLK_ESCAPE) search_close();
                else if (e.key.keysym.sym == SDLK_UP) g_hits[PB_UP] = 1;
                else if (e.key.keysym.sym == SDLK_DOWN) g_hits[PB_DOWN] = 1;
                else if (e.key.keysym.sym == SDLK_LEFT) g_hits[PB_LEFT] = 1;
                else if (e.key.keysym.sym == SDLK_RIGHT) g_hits[PB_RIGHT] = 1;
                /* letters/digits arrive through SDL_TEXTINPUT */
                continue;
            }
            switch (e.key.keysym.sym) {
                case SDLK_UP: g_hits[PB_UP] = 1; break;
                case SDLK_DOWN: g_hits[PB_DOWN] = 1; break;
                case SDLK_LEFT: g_hits[PB_LEFT] = 1; break;
                case SDLK_RIGHT: g_hits[PB_RIGHT] = 1; break;
                case SDLK_RETURN: g_hits[PB_A] = 1; break;
                case SDLK_BACKSPACE:
                case SDLK_ESCAPE: g_hits[PB_B] = 1; break;
                case SDLK_x: g_hits[PB_X] = 1; break;
                case SDLK_y: g_hits[PB_Y] = 1; break;
                case SDLK_q: g_hits[PB_L1] = 1; break;
                case SDLK_e: g_hits[PB_R1] = 1; break;
                case SDLK_TAB: g_hits[PB_START] = 1; break;
                case SDLK_f:
                case SDLK_SLASH: g_hits[PB_L3] = 1; break;
                case SDLK_r: g_hits[PB_R3] = 1; break;
            }
        }
    }
}

/* ------------------------------------------------------------------ requests */

static void trigger_catalog_reload(void) {
    app.gen++;
    app.n = 0;
    app.total = 0;
    app.offset = 0;
    app.sel = 0;
    app.top_row = 0;
    app.cat_done = 0;
    app.cat_err[0] = 0;
    app.gen_loaded = 0;
}

/* ---- search helpers ---- */
static const char* const KB_ROWS[4][10] = {
    {"1", "2", "3", "4", "5", "6", "7", "8", "9", "0"},
    {"Q", "W", "E", "R", "T", "Y", "U", "I", "O", "P"},
    {"A", "S", "D", "F", "G", "H", "J", "K", "L", "-"},
    {"Z", "X", "C", "V", "B", "N", "M", ".", "'", "DEL"},
};
static const char* const KB_BOTTOM[3] = {"SPACE", "CLEAR", "SEARCH"};

static void search_append(const char* s) {
    if (!s || !*s) return;
    size_t cur = strlen(app.search_edit);
    for (const unsigned char* p = (const unsigned char*)s; *p && cur + 1 < sizeof app.search_edit; p++) {
        unsigned char c = *p;
        if (c < 0x20) continue;
        if (c >= 'a' && c <= 'z') c = (unsigned char)(c - 32);
        app.search_edit[cur++] = (char)c;
    }
    app.search_edit[cur] = 0;
}

static void search_backspace(void) {
    size_t n = strlen(app.search_edit);
    if (!n) return;
    n--;
    while (n > 0 && ((unsigned char)app.search_edit[n] & 0xC0) == 0x80) n--;
    app.search_edit[n] = 0;
}

static void search_close(void) {
    app.search_open = 0;
    SDL_StopTextInput();
}

static void search_apply(void) {
    char* s = app.search_edit;
    while (*s == ' ') s++;
    size_t n = strlen(s);
    while (n > 0 && s[n - 1] == ' ') s[--n] = 0;
    snprintf(app.search, sizeof app.search, "%s", s);
    app.search_open = 0;
    SDL_StopTextInput();
    if (app.search[0]) app.cat_sel = 0; /* search runs across every category */
    app.reload_keep_id = 0;
    trigger_catalog_reload();
    logmsg("search: '%s'", app.search);
}

static void search_open_overlay(void) {
    if (!app.online) return;
    snprintf(app.search_edit, sizeof app.search_edit, "%s", app.search);
    app.search_open = 1;
    app.search_kr = 2;
    app.search_kc = 0;
    SDL_StartTextInput();
}

static void request_status(void) {
    if (g_status_job) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_STATUS;
    app.last_status_try = SDL_GetTicks();
    start_job_slot(&g_status_job, j);
}

static void request_categories(void) {
    if (g_job) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_CATS;
    start_job(j);
}

static void request_catalog(int offset, int append) {
    if (!app.online || app.cat_pending || g_job) return;
    /* Never ask for a page that cannot be stored: when the list was full and
       the cursor sat at the end, the app used to request the next page every
       frame (15 req/s forever) and starve the service. */
    if (append && (app.cat_done || app.n >= MAX_ITEMS)) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_CATALOG;
    j->gen = app.gen;
    j->a = (app.cat_sel >= 0 && app.cat_sel < app.ncats) ? app.cats[app.cat_sel].id : 0;
    j->b = app.sort_idx;
    j->offset = offset;
    j->append = append;
    snprintf(j->s2, sizeof j->s2, "%s", app.search);
    app.cat_pending = 1;
    app.cat_pending_offset = offset;
    app.cat_pending_append = append;
    if (!start_job(j)) app.cat_pending = 0;
}

static void request_cover(int media) {
    if (g_cover_job || media <= 0 || app.cover_pending_media || cover_is_bad(media)) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_COVER;
    j->a = media;
    app.cover_pending_media = media;
    if (!start_job_slot(&g_cover_job, j)) app.cover_pending_media = 0;
}

static void request_detail_ex(int wp_id, int refresh) {
    if (wp_id <= 0) return;
    if (g_job || app.detail_pending) {
        app.detail_need = wp_id;
        app.detail_need_refresh = refresh;
        return;
    }
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_DETAIL;
    j->a = wp_id;
    j->b = refresh;
    app.detail_pending = wp_id;
    app.detail_need = 0;
    app.detail_need_refresh = 0;
    if (!start_job(j)) {
        app.detail_pending = 0;
        app.detail_need = wp_id;
        app.detail_need_refresh = refresh;
    }
}

static void request_detail(int wp_id) { request_detail_ex(wp_id, 0); }

/* A failed start must never be silent: the detail screen only drew d->err
   when there were no options, so a rejected/timed-out POST looked like
   "nothing happened" whenever the game had download options. */
static void fail_download_start(const char* msg) {
    const char* m = (msg && *msg) ? msg : "could not start the download";
    app.job_id = 0;
    app.job_post_pending = 0;
    snprintf(app.job_state, sizeof app.job_state, "failed");
    app.job_msg[0] = 0;
    snprintf(app.job_err, sizeof app.job_err, "%s", m);
    snprintf(app.d.err, sizeof app.d.err, "%s", m);
    logmsg("download start failed: %s", app.job_err);
    if (!g_diag_error_sent) { g_diag_error_sent = 1; request_diag_upload("download-start-error"); }
}

/* The console service lost this job (restarted / slot recycled): stop holding
   the detail screen in a fake active state so Cross can start it again. */
static void job_lost(void) {
    int id = app.job_id;
    app.job_id = 0;
    app.job_poll_fails = 0;
    snprintf(app.job_state, sizeof app.job_state, "failed");
    snprintf(app.job_msg, sizeof app.job_msg, "%s", "The console service restarted and lost this download.");
    snprintf(app.job_err, sizeof app.job_err, "%s", "The console service restarted - press Cross to start it again.");
    logmsg("job %d lost (service restarted)", id);
}

static void send_start_download(void) {
    if (g_job || app.job_post_pending) return;
    detail_t* d = &app.d;
    int wp = app.autotest_mode ? 900000 : d->id;
    if (!app.autotest_mode) {
        if (app.opt_sel < 0 || app.opt_sel >= d->nopts) {
            fail_download_start("no download option selected");
            return;
        }
    }
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) { fail_download_start("out of memory"); return; }
    /* Build the JSON body directly into s1 (the single-request thread reads it
       verbatim). s1 is 8 KB: long signed URLs no longer truncate the body and
       make the service answer "bad json". */
    char e_url[5600], e_title[1500], e_host[240], e_kind[40], e_fn[1400], e_fmt[120];
    int bn = -1;
    if (app.autotest_mode) {
        json_escape_str(app.autotest_url, e_url, sizeof e_url);
        snprintf(e_title, sizeof e_title, "Capture Test");
        snprintf(e_host, sizeof e_host, "test");
        snprintf(e_kind, sizeof e_kind, "game");
        snprintf(e_fmt, sizeof e_fmt, "FPKG");
        e_fn[0] = 0;
        j->kind = J_START_TEST;
        if (app.autotest_file[0]) {
            char e_fn2[300];
            json_escape_str(app.autotest_file, e_fn2, sizeof e_fn2);
            bn = snprintf(j->s1, sizeof j->s1, "{\"url\":\"%s\",\"filename\":\"%s\"}", e_url, e_fn2);
        } else {
            bn = snprintf(j->s1, sizeof j->s1, "{\"url\":\"%s\"}", e_url);
        }
    } else {
        option_t* o = &d->opts[app.opt_sel];
        json_escape_str(o->url, e_url, sizeof e_url);
        json_escape_str(d->title, e_title, sizeof e_title);
        json_escape_str(o->host, e_host, sizeof e_host);
        json_escape_str(o->kind, e_kind, sizeof e_kind);
        json_escape_str(o->filename, e_fn, sizeof e_fn);
        json_escape_str(o->fmt[0] ? o->fmt : (d->formats[0] ? d->formats : "FPKG"), e_fmt, sizeof e_fmt);
        bn = snprintf(j->s1, sizeof j->s1,
                      "{\"wpId\":%d,\"title\":\"%s\",\"url\":\"%s\",\"host\":\"%s\",\"kind\":\"%s\",\"filename\":\"%s\",\"fmt\":\"%s\"}",
                      wp, e_title, e_url, e_host, e_kind, e_fn, e_fmt);
        j->kind = J_START_DL;
        logmsg("download start requested: wp=%d opt=%d host=%s kind=%s fmt=%s (%s)", wp, app.opt_sel, o->host,
               o->kind, o->fmt[0] ? o->fmt : "FPKG", o->label);
    }
    if (bn < 0 || (size_t)bn >= sizeof j->s1) {
        free(j);
        fail_download_start("download request is too large");
        return;
    }
    app.job_pending_wp = wp;
    app.job_post_pending = 1;
    if (!start_job(j)) fail_download_start("could not start the request thread");
}

static void request_job_poll(void) {
    if (g_jobpoll_job || app.job_id <= 0) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_JOB;
    j->a = app.job_id;
    start_job_slot(&g_jobpoll_job, j);
}

/* Send one control request (pause/resume/cancel). If another network request
   is in flight, remember it and dispatch as soon as that one finishes — the
   user's button press must never be silently dropped. */
static void enqueue_job_ctl(int kind, int id) {
    int next = (app.ctl_q_tail + 1) % 8;
    if (next == app.ctl_q_head) return; /* full: drop oldest? keep latest is fine */
    app.ctl_q_kind[app.ctl_q_tail] = kind;
    app.ctl_q_id[app.ctl_q_tail] = id;
    app.ctl_q_tail = next;
}

static void dispatch_job_ctl(int kind, int id) {
    if (id <= 0) return;
    if (g_job) {
        enqueue_job_ctl(kind, id);
        return;
    }
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = kind;
    j->a = id;
    if (!start_job(j)) enqueue_job_ctl(kind, id);
}

static void request_job_ctl(int kind, int id) {
    if (id <= 0) return;
    dispatch_job_ctl(kind, id);
    /* refresh job lists as soon as the control call lands */
    app.dl_last_poll = 0;
    app.job_last_poll = 0;
}

static void request_cancel_job(void) {
    if (app.job_id > 0) request_job_ctl(J_CANCEL, app.job_id);
}

static void request_pause_job(int id) {
    if (id > 0) request_job_ctl(J_PAUSE, id);
}

static void request_resume_job(int id) {
    if (id > 0) request_job_ctl(J_RESUME, id);
}

static void request_opened(int job_id) {
    if (g_job) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_OPENED;
    j->a = job_id;
    start_job(j);
}

static void request_jobs(void) {
    if (g_jobs_job || app.dl_pending) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_JOBS;
    app.dl_pending = 1;
    app.dl_last_poll = SDL_GetTicks();
    if (!start_job_slot(&g_jobs_job, j)) app.dl_pending = 0;
}

static void request_library(void) {
    if (!app.online || g_lib_job || app.lib_pending) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_LIB;
    app.lib_pending = 1;
    app.lib_last_poll = SDL_GetTicks();
    if (!start_job_slot(&g_lib_job, j)) app.lib_pending = 0;
}

/* Ask the service to delete the file currently confirmed in the Library tab.
   Runs on the foreground slot like any other user action; the reply is handled
   in consume_job (J_LIB_DEL) and the list is refreshed right away. */
static void request_library_delete(void) {
    if (g_job || app.lib_confirm != 1) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) {
        snprintf(app.lib_note, sizeof app.lib_note, "Could not delete: out of memory");
        app.lib_note_err = 1;
        app.lib_note_ms = SDL_GetTicks();
        app.lib_confirm = 0;
        return;
    }
    j->kind = J_LIB_DEL;
    char edir[32], ename[900];
    json_escape_str(app.lib_del_dir, edir, sizeof edir);
    json_escape_str(app.lib_del_name, ename, sizeof ename);
    int bn = snprintf(j->s1, sizeof j->s1, "{\"dir\":\"%s\",\"name\":\"%s\"}", edir, ename);
    if (bn < 0 || (size_t)bn >= sizeof j->s1) {
        free(j);
        snprintf(app.lib_note, sizeof app.lib_note, "Could not delete: filename too long");
        app.lib_note_err = 1;
        app.lib_note_ms = SDL_GetTicks();
        app.lib_confirm = 0;
        return;
    }
    app.lib_confirm = 2; /* request in flight: the overlay ignores input until it answers */
    if (!start_job(j)) app.lib_confirm = 1;
}

/* Ask the console service to upload a combined app+service+updater diagnostic
   report. It runs on its own slot and the service rate-limits uploads. */
static void request_diag_upload(const char* reason) {
    if (!app.online || g_diag_job) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_DIAG;
    snprintf(j->s2, sizeof j->s2, "%s", reason ? reason : "app");
    start_job_slot(&g_diag_job, j);
}

static void request_apply_update(void) {
    if (g_job || app.upd_apply_sent) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_APPLY_UPD;
    app.upd_apply_last = SDL_GetTicks();
    start_job(j);
}

static int request_update_check(void) {
    if (g_job) return 0;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return 0;
    j->kind = J_UPD_CHECK;
    if (!start_job(j)) return 0;
    return 1;
}

/* Ask the service to (re)install a file that is still in the downloads folder
   (used when an install failed and the failed job's file is still there). */
static void request_install_saved(const char* name, const char* title) {
    if (g_job || !name || !*name) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_INSTALL_FILE;
    char en[700], et[500];
    json_escape_str(name, en, sizeof en);
    json_escape_str(title ? title : "", et, sizeof et);
    snprintf(j->s1, sizeof j->s1, "{\"name\":\"%s\",\"title\":\"%s\"}", en, et);
    logmsg("install requested for %s", name);
    start_job(j);
}

/* Refresh the catalogue from pspkg.com on the console. The refresh runs as a
   service job (it opens the pspkg list page in the browser dialog first to
   clear Cloudflare), so the app follows it like any other job. */
static void request_catalog_refresh(void) {
    if (g_job || job_active_now()) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_REFRESH;
    snprintf(j->s1, sizeof j->s1, "{}");
    logmsg("catalogue refresh requested");
    start_job(j);
}

static void request_update_install(void) {
    if (g_job || app.upd_install_pending) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_UPD_INSTALL;
    app.upd_install_pending = 1;
    app.upd_install_at = SDL_GetTicks();
    if (!start_job(j)) app.upd_install_pending = 0;
}

static void request_start_service(void) {
    if (g_job) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_START_SVC;
    app.last_svc_try = SDL_GetTicks();
    start_job(j);
}

static int request_stop_service(void) {
    if (g_job) return 0;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return 0;
    j->kind = J_STOP_SVC;
    if (!start_job(j)) {
        app.svc_restart_pending = 1;
        app.svc_restart_at = SDL_GetTicks();
    }
    return 1;
}

/* The console-side service (pspkgd.elf) is a separate payload the app starts
   through the jailbreak's ELF loader (elfldr, port 9021). There is no
   in-process fallback in this build: without an ELF loader the start screen
   shows what is missing. */
static void try_start_inproc_service(void) {
    if (app.inproc_tried) return;
    app.inproc_tried = 1;
    logmsg("no in-process service fallback in this build (needs elfldr for pspkgd.elf)");
}

/* ------------------------------------------------------------------ update notes */

/* Break the GitHub release notes into pre-wrapped display lines so the prompt
   can scroll them without re-measuring text every frame. Light markdown
   (headings, bold/italic stars, inline code ticks) is stripped. */
static void upd_build_lines(void) {
    app.upd_nlines = 0;
    app.upd_notes_scroll = 0;
    const int maxw = 1120;
    const char* p = app.upd_notes;
    while (*p && app.upd_nlines < UPD_LINES_MAX) {
        const char* e = p;
        while (*e && *e != '\n' && *e != '\r') e++;
        char raw[UPD_LINE_LEN];
        size_t rn = (size_t)(e - p);
        if (rn >= sizeof raw) rn = sizeof raw - 1;
        memcpy(raw, p, rn);
        raw[rn] = 0;
        p = e;
        while (*p == '\n' || *p == '\r') p++;

        char clean[UPD_LINE_LEN];
        size_t cn = 0;
        int head = 0;
        const char* s = raw;
        while (*s == ' ' || *s == '\t') s++;
        if (*s == '#') {
            head = 1;
            while (*s == '#') s++;
            while (*s == ' ') s++;
        }
        for (; *s && cn + 1 < sizeof clean; s++) {
            char c = *s;
            if (c == '*' || c == '`') continue;
            if (c == '\t') c = ' ';
            clean[cn++] = c;
        }
        while (cn > 0 && (clean[cn - 1] == ' ' || clean[cn - 1] == '\t')) cn--;
        clean[cn] = 0;

        int style = head ? F_MED : F_SM;
        if (!clean[0]) {
            if (app.upd_nlines > 0 && app.upd_lines[app.upd_nlines - 1][0]) {
                app.upd_lines[app.upd_nlines][0] = 0;
                app.upd_line_head[app.upd_nlines] = 0;
                app.upd_nlines++;
            }
            continue;
        }
        const char* w = clean;
        while (*w && app.upd_nlines < UPD_LINES_MAX) {
            char line[UPD_LINE_LEN];
            size_t ln = 0;
            line[0] = 0;
            while (*w) {
                while (*w == ' ') w++;
                if (!*w) break;
                const char* we = w;
                while (*we && *we != ' ') we++;
                size_t wl = (size_t)(we - w);
                if (ln + wl + 2 >= sizeof line) break;
                char cand[UPD_LINE_LEN];
                size_t cl = ln;
                if (cl) memcpy(cand, line, cl);
                if (cl) cand[cl++] = ' ';
                memcpy(cand + cl, w, wl);
                cl += wl;
                cand[cl] = 0;
                if (ln > 0 && ui_text_w(style, cand) > maxw) break;
                memcpy(line, cand, cl + 1);
                ln = cl;
                w = we;
                while (*w == ' ') w++;
            }
            if (ln == 0) break;
            snprintf(app.upd_lines[app.upd_nlines], UPD_LINE_LEN, "%s", line);
            app.upd_line_head[app.upd_nlines] = (unsigned char)(head ? 1 : 0);
            app.upd_nlines++;
        }
    }
}

/* ------------------------------------------------------------------ consume */

static void show_brief_error(const char* msg) {
    if (msg && *msg) logmsg("ui: %s", msg);
}

/* Version compare for update announcements ("v2.9.5", "2.9.5", ...). */
static int upd_parse_ver(const char* s, int v[3]) {
    v[0] = v[1] = v[2] = 0;
    if (!s) return 0;
    while (*s && !isdigit((unsigned char)*s)) s++;
    if (!*s) return 0;
    return sscanf(s, "%d.%d.%d", &v[0], &v[1], &v[2]) >= 1;
}

static int upd_ver_cmp(const char* a, const char* b) {
    int va[3] = {0, 0, 0}, vb[3] = {0, 0, 0};
    upd_parse_ver(a, va);
    upd_parse_ver(b, vb);
    for (int i = 0; i < 3; i++)
        if (va[i] != vb[i]) return va[i] < vb[i] ? -1 : 1;
    return 0;
}

/* Retry delay for a failing update check: 15 s, 30 s, 60 s, 120 s, 240 s. */
static unsigned int upd_retry_delay(int retries) {
    unsigned int d = 15000u << (retries > 4 ? 4 : (retries > 0 ? retries - 1 : 0));
    return d > 240000u ? 240000u : d;
}

/* Fold an update snapshot (from /api/status or POST /api/update/check) into
   the app state: opens the self-update prompt for any announced release that
   is newer than this app build, once per version. */
static void apply_update_status(const char* state, const char* version, const char* msg, const char* notes,
                                double got, double total) {
    snprintf(app.upd_state, sizeof app.upd_state, "%s", state ? state : "");
    snprintf(app.upd_version, sizeof app.upd_version, "%s", version ? version : "");
    snprintf(app.upd_msg, sizeof app.upd_msg, "%s", msg ? msg : "");
    app.upd_got = got;
    app.upd_total = total;
    if (notes && notes[0]) snprintf(app.upd_notes, sizeof app.upd_notes, "%s", notes);

    unsigned int now = SDL_GetTicks();
    int is_error = !strcmp(app.upd_state, "error");
    if (is_error) {
        if (!app.upd_retry_at) app.upd_retry_at = now + upd_retry_delay(app.upd_check_retries);
    } else {
        app.upd_retry_at = 0;
        if (strcmp(app.upd_state, "checking") != 0) app.upd_check_retries = 0;
    }

    if (app.upd_consent && (!strcmp(app.upd_state, "downloading") ||
                            !strcmp(app.upd_state, "extracting") ||
                            !strcmp(app.upd_state, "ready")))
        app.upd_install_seen_active = 1;
    /* an install the user confirmed failed -> show the prompt again with the reason */
    if (app.upd_consent && is_error &&
        (app.upd_install_sent || app.upd_install_seen_active)) {
        app.upd_consent = 0;
        app.upd_install_sent = 0;
        app.upd_install_seen_active = 0;
        app.upd_prompt_mode = 0;
        app.upd_prompt_open = 1;
        snprintf(app.upd_action_err, sizeof app.upd_action_err, "%s",
                 app.upd_msg[0] ? app.upd_msg : "Update failed");
        logmsg("update: install failed: %s", app.upd_action_err);
    }

    /* Only ask for a version that is newer than this app build: a stale
       console service from the previous version would otherwise announce the
       update we are already running. */
    int newer = app.upd_version[0] && upd_ver_cmp(app.upd_version, APP_VERSION) > 0;
    if ((!strcmp(app.upd_state, "available") || !strcmp(app.upd_state, "ready")) &&
        newer && strcmp(app.upd_version, app.upd_dismissed_version) != 0 &&
        !app.upd_prompt_open && !app.upd_consent) {
        snprintf(app.upd_prompt_version, sizeof app.upd_prompt_version, "%s", app.upd_version);
        app.upd_prompt_mode = 0;
        app.upd_prompt_open = 1;
        app.upd_action_err[0] = 0;
        app.upd_install_seen_active = 0;
        upd_build_lines();
        logmsg("update: prompt shown for %s (%s) notes=%d lines", app.upd_version, app.upd_state,
               app.upd_nlines);
    } else if ((!strcmp(app.upd_state, "available") || !strcmp(app.upd_state, "ready")) &&
               app.upd_version[0] && !newer) {
        static char last_ignored[64];
        if (strcmp(last_ignored, app.upd_version) != 0) {
            snprintf(last_ignored, sizeof last_ignored, "%s", app.upd_version);
            logmsg("update: ignoring %s (app is already %s)", app.upd_version, APP_VERSION);
        }
    }
}

static void consume_job(job_t* j) {
    if (j->kind == J_STATUS) {
        if (j->ok) {
            if (!app.online) logmsg("service online: catalog=%d crawling=%d", j->s_catalog, j->s_crawling);
            app.online = 1;
            app.status_fails = 0;
            app.conn_err[0] = 0;
            app.svc_err[0] = 0;
            app.svc_sent_ms = 0;
            int prev_catalog_count = app.catalog_count;
            app.catalog_count = j->s_catalog;
            app.crawling = j->s_crawling;
            app.crawl_job_id = j->s_crawl_job;
            if (!j->s_crawling) app.crawl_adopted = 0;
            app.crawl_retrying = j->s_cretyring;
            app.crawl_page = j->s_cpage;
            app.crawl_pages = j->s_cpages;
            app.crawl_total = j->s_ctotal;
            app.installed_count = j->s_installed;
            app.verifying = j->s_verifying;
            app.verify_pending = j->s_vpending;
            app.catalog_total = j->s_cattotal;
            snprintf(app.crawl_err, sizeof app.crawl_err, "%s", j->s_cerr);
            app.busy_jobs = j->s_busy_jobs;
            apply_update_status(j->s_upd_state, j->s_upd_version, j->s_upd_msg, j->s_upd_notes,
                                j->s_upd_got, j->s_upd_total);
            /* New games became playable (verification / crawl added games):
               refresh sidebar counts and the grid quickly so they show up as
               the console verifies them instead of after a long wait. */
            if (app.cats_loaded && app.screen == SCR_CATALOG && !job_active_now() &&
                !app.cat_pending && prev_catalog_count != app.catalog_count) {
                static unsigned int last_auto_cat_ms = 0;
                unsigned int now_ms = SDL_GetTicks();
                if (last_auto_cat_ms == 0 || now_ms - last_auto_cat_ms > 3500) {
                    last_auto_cat_ms = now_ms;
                    request_categories();
                }
            }
            if (j->s_free > 0) {
                app.free_bytes = j->s_free;
                app.total_bytes = j->s_total;
                app.free_known = 1;
            }
            if (j->s_cerr[0]) {
                if (strcmp(g_last_crawl_err_logged, j->s_cerr) != 0) {
                    snprintf(g_last_crawl_err_logged, sizeof g_last_crawl_err_logged, "%s", j->s_cerr);
                    logmsg("crawl error: %s", j->s_cerr);
                }
            } else {
                g_last_crawl_err_logged[0] = 0;
            }
            /* An app update replaces the package on disk, but an elfldr-spawned
               pspkgd keeps running until it is told to stop, so a fresh app
               could still be talking to the previous service version (and its
               old download bugs). Restart it once when versions differ — before
               anything else starts a request and takes the single job slot. */
            if (j->s_version[0]) snprintf(app.svc_version, sizeof app.svc_version, "%s", j->s_version);
            if (app.svc_version[0] && strcmp(app.svc_version, APP_VERSION) != 0 &&
                !app.svc_restart_tried && !app.inproc_started && app.busy_jobs == 0 &&
                !app.svc_restart_pending && !job_active_now()) {
                app.svc_restart_tried = 1;
                logmsg("service version %s != app %s - restarting the console service", app.svc_version, APP_VERSION);
                if (!request_stop_service()) app.svc_restart_tried = 0;
            }
            if (!app.cats_loaded) request_categories();
        } else {
            app.status_fails++;
            /* The first polls at app boot land before pspkgd has bound its
               port; that is not a failure, so do not log it as "status failed"
               (v2.9.18 reports carried ~500 of those per batch as noise). */
            if (app.online) logmsg("service lost (%d): %s", app.status_fails, j->err);
            else if (app.status_fails <= 2) logmsg("waiting for the console service (%d): %s", app.status_fails, j->err);
            app.online = 0;
            snprintf(app.conn_err, sizeof app.conn_err, "%s", j->err);
        }
    } else if (j->kind == J_START_SVC) {
        if (j->ok) {
            snprintf(app.svc_msg, sizeof app.svc_msg, "Service sent to the console's ELF loader");
            app.svc_sent_ms = SDL_GetTicks();
            app.svc_err[0] = 0;
            logmsg("service started from %s", j->s1);
        } else {
            snprintf(app.svc_err, sizeof app.svc_err, "%s", j->err);
            snprintf(app.conn_err, sizeof app.conn_err, "%s", j->err);
            logmsg("service start failed: %s", j->err);
            if (!g_diag_error_sent) { g_diag_error_sent = 1; request_diag_upload("service-start-error"); }
            try_start_inproc_service();
        }
    } else if (j->kind == J_STOP_SVC) {
        app.svc_restart_pending = 1;
        app.svc_restart_at = SDL_GetTicks();
        app.online = 0; /* service is down on purpose until the new payload binds */
        app.status_fails = 0;
        logmsg("service stopped for restart");
    } else if (j->kind == J_CATS) {
        if (j->ok) {
            int was_loaded = app.cats_loaded;
            int old_cat_id = -2;
            int old_ncats = app.ncats;
            if (was_loaded && app.cat_sel >= 0 && app.cat_sel < app.ncats)
                old_cat_id = app.cats[app.cat_sel].id;
            app.ncats = j->c_n;
            memcpy(app.cats, j->c_cats, sizeof(category_t) * (size_t)j->c_n);
            app.cats_loaded = 1;
            int sel = 0;
            if (was_loaded && old_cat_id != -2) {
                sel = -1;
                for (int i = 0; i < app.ncats; i++)
                    if (app.cats[i].id == old_cat_id) { sel = i; break; }
                if (sel < 0) sel = 0;
            }
            app.cat_sel = sel;
            int cat_changed = was_loaded && old_cat_id != -2 && app.cats[app.cat_sel].id != old_cat_id;
            int need_initial = (app.gen_loaded != app.gen);
            int need_empty = (app.n == 0 && app.screen == SCR_CATALOG);
            /* Counts updating while the background crawl/verify runs must not
               wipe the grid the user is browsing: only reload when the list
               really has nothing to show yet (or the category disappeared). */
            if (!was_loaded || cat_changed || need_initial || need_empty) {
                if (app.screen == SCR_CATALOG && app.n > 0 && app.sel >= 0 && app.sel < app.n)
                    app.reload_keep_id = app.items[app.sel].id;
                trigger_catalog_reload();
            }
            if (!was_loaded || old_ncats != app.ncats)
                logmsg("categories loaded: %d", app.ncats);
        } else {
            logmsg("categories failed: %s", j->err);
        }
    } else if (j->kind == J_CATALOG) {
        app.cat_pending = 0;
        if (j->gen == app.gen) {
            if (j->ok) {
                app.cat_err[0] = 0;
                if (!j->append) {
                    app.n = j->cat_n;
                    memcpy(app.items, j->cat_items, sizeof(cat_item_t) * (size_t)j->cat_n);
                    app.total = j->cat_total;
                    g_catalog_shown = j->cat_total;
                    app.offset = 0;
                    app.cat_done = (j->cat_n == 0);
                    app.gen_loaded = j->gen;
                    if (app.reload_keep_id > 0) {
                        for (int i = 0; i < app.n; i++) {
                            if (app.items[i].id == app.reload_keep_id) { app.sel = i; break; }
                        }
                        app.reload_keep_id = 0;
                    }
                    if (app.sel >= app.n) app.sel = app.n > 0 ? app.n - 1 : 0;
                    if (app.sel < 0) app.sel = 0;
                    app.top_row = app.sel / COLS;
                } else {
                    int room = MAX_ITEMS - app.n;
                    int add = j->cat_n < room ? j->cat_n : room;
                    if (add > 0) memcpy(app.items + app.n, j->cat_items, sizeof(cat_item_t) * (size_t)add);
                    if (add == 0) app.cat_done = 1; /* nothing more to store */
                    app.n += add;
                    app.total = j->cat_total;
                    g_catalog_shown = j->cat_total;
                }
                logmsg("catalog: n=%d total=%d cat=%d", app.n, app.total, app.cat_sel);
            } else {
                snprintf(app.cat_err, sizeof app.cat_err, "%s", j->err);
                if (!g_diag_error_sent) { g_diag_error_sent = 1; request_diag_upload("catalog-error"); }
            }
        }
    } else if (j->kind == J_COVER) {
        if (j->cover_media && j->cover_buf) {
            int w = 0, h = 0;
            void* tex = ui_img_load(j->cover_buf, j->cover_len, &w, &h);
            if (tex) cover_put(j->cover_media, tex, w, h);
            else cover_mark_bad(j->cover_media);
        } else {
            cover_mark_bad(j->a);
        }
        free(j->cover_buf);
        j->cover_buf = NULL;
        if (app.cover_pending_media == j->a) app.cover_pending_media = 0;
    } else if (j->kind == J_DETAIL) {
        app.detail_pending = 0;
        if (app.detail_need == j->a) {
            app.detail_need = 0;
            app.detail_need_refresh = 0;
        }
        if (j->a == app.detail_id) {
            if (j->ok) {
                app.d = j->detail;
                app.d.err[0] = 0;
                /* Default to the base GAME option: pspkg download pages sometimes list
                   an "Update" button first that is actually a PC/emulator .rar,
                   and pressing Cross on it downloaded the wrong file and failed
                   unpacking instead of downloading the game. */
                app.opt_sel = 0;
                for (int k = 0; k < app.d.nopts; k++)
                    if (!strcmp(app.d.opts[k].kind, "game")) { app.opt_sel = k; break; }
                logmsg("detail loaded: id=%d opts=%d sel=%d", app.d.id, app.d.nopts, app.opt_sel);
                /* show game cover in the detail view too */
                if (!cover_find(app.d.media) && app.d.media > 0) request_cover(app.d.media);
            } else {
                app.d.err[0] = 0;
                snprintf(app.d.err, sizeof app.d.err, "%s", j->err);
                app.d.nopts = 0;
                if (!g_diag_error_sent) { g_diag_error_sent = 1; request_diag_upload("detail-error"); }
            }
        }
    } else if (j->kind == J_START_DL || j->kind == J_START_TEST) {
        app.job_post_pending = 0;
        int pending_wp = app.job_pending_wp;
        app.job_pending_wp = 0;
        /* The request belongs to the game the user pressed Cross on; if they
           already navigated to another detail screen, leave it untracked here
           (it still shows in the Downloads list). */
        int on_that_detail = app.autotest_mode ||
                             (app.screen == SCR_DETAIL && pending_wp > 0 && app.detail_id == pending_wp);
        if (j->ok && j->new_job_id > 0) {
            app.job_id = j->new_job_id;
            snprintf(app.job_state, sizeof app.job_state, "browser");
            snprintf(app.job_msg, sizeof app.job_msg, "Starting…");
            app.job_err[0] = 0;
            app.job_browser[0] = 0;
            app.job_saved[0] = 0;
            app.job_fmt[0] = 0;
            app.job_link[0] = 0;
            app.job_got = 0;
            app.job_total = 0;
            app.job_speed = 0;
            app.job_prev_got = 0;
            app.job_speed_code = 0;
            app.job_prev_ms = SDL_GetTicks();
            app.job_last_poll = 0;
            app.job_poll_fails = 0;
            app.job_dialog_attempted = 0;
            app.job_browser_nonce = 0;
            app.dialog_cancel_sent = 0;
            app.dialog_failed = 0;
            app.dialog_running = 0;
            app.dialog_close_requested = 0;
            app.dialog_close_attempts = 0;
            app.job_wp = app.autotest_mode ? 900000 : (pending_wp > 0 ? pending_wp : app.d.id);
            app.dl_last_poll = 0;
            if (!on_that_detail) {
                /* don't show another game's job on this detail screen */
                app.job_id = 0;
                app.job_state[0] = 0;
            }
            logmsg("download job %d started (wp=%d)", j->new_job_id, app.job_wp);
        } else {
            if (app.autotest_mode) app.autotest_started = 0;
            else if (on_that_detail) fail_download_start(j->err);
            else logmsg("download start failed for wp=%d: %s", pending_wp, j->err);
        }
    } else if (j->kind == J_JOB) {
        if (j->ok && j->a == app.job_id) {
            app.job_poll_fails = 0;
            snprintf(app.job_state, sizeof app.job_state, "%s", j->r_state);
            snprintf(app.job_msg, sizeof app.job_msg, "%s", j->r_msg);
            snprintf(app.job_err, sizeof app.job_err, "%s", j->r_err);
            if (j->r_browser[0]) snprintf(app.job_browser, sizeof app.job_browser, "%s", j->r_browser);
            app.job_browser_nonce = j->r_browser_nonce;
            if (j->r_saved[0]) snprintf(app.job_saved, sizeof app.job_saved, "%s", j->r_saved);
            if (j->r_fmt[0]) snprintf(app.job_fmt, sizeof app.job_fmt, "%s", j->r_fmt);
            if (j->r_host[0]) snprintf(app.job_host, sizeof app.job_host, "%s", j->r_host);
            if (j->r_link[0]) snprintf(app.job_link, sizeof app.job_link, "%s", j->r_link);
            unsigned int now = SDL_GetTicks();
            if (j->r_state_code == 3 || j->r_state_code == 4) {
                if (app.job_speed_code != j->r_state_code) {
                    app.job_speed_code = j->r_state_code;
                    app.job_speed = 0;
                    app.job_prev_got = j->r_got;
                    app.job_prev_ms = now;
                }
                double dt = (now - app.job_prev_ms) / 1000.0;
                if (dt > 0.2) {
                    double speed = (j->r_got - app.job_prev_got) / dt;
                    if (speed < 0) speed = 0;
                    app.job_speed = app.job_speed > 0 ? (app.job_speed * 0.6 + speed * 0.4) : speed;
                    app.job_prev_got = j->r_got;
                    app.job_prev_ms = now;
                }
            } else {
                app.job_speed_code = 0;
                app.job_speed = 0;
            }
            app.job_got = j->r_got;
            app.job_total = j->r_total;
            if (job_terminal(app.job_state)) {
                logmsg("job %d %s: %s %s", app.job_id, app.job_state, app.job_msg, app.job_err);
                app.lib_last_poll = 0;
                if (app.job_wp == 0) {
                    /* catalogue refresh finished: reload the grid with the fresh catalogue */
                    app.dl_last_poll = 0;
                    trigger_catalog_reload();
                }
                if (!strcmp(app.job_state, "done") && app.job_wp > 0 && app.job_wp != 900000) {
                    for (int i = 0; i < app.n; i++)
                        if (app.items[i].id == app.job_wp) app.items[i].ready = 1;
                    app.d.installed = 1;
                }
            }
        } else if (j->a == app.job_id && app.job_id > 0) {
            /* a lost job must not leave the detail screen stuck "active":
               after a service restart the job id no longer exists and pressing
               Cross used to do nothing at all. */
            if (j->r_http == 404) {
                job_lost();
            } else if (++app.job_poll_fails >= 5) {
                logmsg("job poll failing for job %d: %s", app.job_id, j->err);
                job_lost();
            }
        }
    } else if (j->kind == J_INSTALL_FILE) {
        if (j->ok) {
            logmsg("install job %d started", j->new_job_id);
            app.dl_last_poll = 0;
        } else {
            logmsg("install request failed: %s", j->err);
            snprintf(app.lib_note, sizeof app.lib_note, "Install failed: %s",
                     j->err[0] ? j->err : "service refused");
            app.lib_note_err = 1;
            app.lib_note_ms = SDL_GetTicks();
        }
    } else if (j->kind == J_REFRESH) {
        if (j->ok) {
            app.job_id = j->new_job_id;
            app.job_wp = 0;
            app.job_state[0] = 0;
            app.job_msg[0] = 0;
            app.job_err[0] = 0;
            app.job_browser[0] = 0;
            app.job_browser_nonce = 0;
            app.job_dialog_attempted = 0;
            app.job_poll_fails = 0;
            app.job_last_poll = 0;
            app.dialog_cancel_sent = 0;
            app.dialog_failed = 0;
            app.dialog_active = 0;
            app.dialog_running = 0;
            logmsg("catalogue refresh job %d started", app.job_id);
        } else {
            logmsg("catalogue refresh request failed: %s", j->err);
            snprintf(app.svc_msg, sizeof app.svc_msg, "%s", j->err);
        }
    } else if (j->kind == J_JOBS) {
        app.dl_pending = 0;
        if (j->ok) {
            unsigned int now = SDL_GetTicks();
            int n = j->jobs_n;
            for (int i = 1; i < n; i++) {
                dl_item_t key = j->jobs[i];
                int k = i - 1;
                while (k >= 0 && j->jobs[k].id < key.id) { j->jobs[k + 1] = j->jobs[k]; k--; }
                j->jobs[k + 1] = key;
            }
            int active = 0;
            for (int i = 0; i < n; i++) {
                dl_item_t* src = &j->jobs[i];
                dl_item_t* old = NULL;
                for (int k = 0; k < app.ndl; k++)
                    if (app.dl[k].id == src->id) { old = &app.dl[k]; break; }
                if (old) {
                    src->prev_got = old->prev_got;
                    src->prev_ms = old->prev_ms;
                    src->speed = old->speed;
                    snprintf(src->speed_state, sizeof src->speed_state, "%s", old->speed_state);
                    int moving = (!strcmp(src->state, "downloading") || !strcmp(src->state, "extracting"));
                    if (moving && !strcmp(old->speed_state, src->state)) {
                        double dt = (now - src->prev_ms) / 1000.0;
                        if (dt > 0.2) {
                            double sp = (src->got - src->prev_got) / dt;
                            if (sp < 0) sp = 0;
                            src->speed = src->speed > 0 ? (src->speed * 0.55 + sp * 0.45) : sp;
                            src->prev_got = src->got;
                            src->prev_ms = now;
                        }
                    } else {
                        src->speed = 0;
                        src->prev_ms = now;
                        src->prev_got = src->got;
                        snprintf(src->speed_state, sizeof src->speed_state, "%s", moving ? src->state : "");
                    }
                } else {
                    src->prev_got = src->got;
                    src->prev_ms = now;
                    src->speed = 0;
                    snprintf(src->speed_state, sizeof src->speed_state, "%s",
                             (!strcmp(src->state, "downloading") || !strcmp(src->state, "extracting")) ? src->state : "");
                }
                if (strcmp(src->state, "done") && strcmp(src->state, "failed") && strcmp(src->state, "cancelled"))
                    active++;
            }
            memcpy(app.dl, j->jobs, sizeof(dl_item_t) * (size_t)n);
            app.ndl = n;
            app.ndl_active = active;
        }
    } else if (j->kind == J_OPENED) {
        logmsg("dialog opened reported for job %d", j->a);
    } else if (j->kind == J_CANCEL || j->kind == J_PAUSE || j->kind == J_RESUME) {
        const char* what = j->kind == J_CANCEL ? "cancel" : j->kind == J_PAUSE ? "pause" : "resume";
        if (j->ok) logmsg("%s sent for job %d", what, j->a);
        else logmsg("%s failed for job %d: %s", what, j->a, j->err);
        app.job_last_poll = 0;
        app.dl_last_poll = 0;
    } else if (j->kind == J_LIB) {
        app.lib_pending = 0;
        if (j->ok) {
            int prev_roms = g_egl_roms_n, prev_upd = g_egl_upd_n;
            sort_egl_entries(j->l_roms, j->l_roms_n);
            sort_egl_entries(j->l_upd, j->l_upd_n);
            memcpy(g_egl_roms, j->l_roms, sizeof(egl_entry_t) * (size_t)j->l_roms_n);
            memcpy(g_egl_upd, j->l_upd, sizeof(egl_entry_t) * (size_t)j->l_upd_n);
            g_egl_roms_n = j->l_roms_n;
            g_egl_upd_n = j->l_upd_n;
            if (prev_roms != g_egl_roms_n || prev_upd != g_egl_upd_n)
                logmsg("library: %d game(s), %d update(s) on disk%s%s", g_egl_roms_n, g_egl_upd_n,
                       g_egl_roms_n > 0 ? " - " : "", g_egl_roms_n > 0 ? g_egl_roms[0].name : "");
        } else {
            logmsg("library refresh failed: %s", j->err);
        }
    } else if (j->kind == J_LIB_DEL) {
        app.lib_confirm = 0;
        if (j->ok) {
            snprintf(app.lib_note, sizeof app.lib_note, "Deleted %s", app.lib_del_name);
            app.lib_note_err = 0;
            logmsg("library: deleted %s/%s", app.lib_del_dir, app.lib_del_name);
            app.lib_last_poll = 0; /* fetch the fresh list right away */
        } else {
            snprintf(app.lib_note, sizeof app.lib_note, "Could not delete: %s",
                     j->err[0] ? j->err : "the console service refused");
            app.lib_note_err = 1;
            logmsg("library delete failed (%s/%s): %s", app.lib_del_dir, app.lib_del_name,
                   j->err[0] ? j->err : "unknown");
        }
        app.lib_note_ms = SDL_GetTicks();
    } else if (j->kind == J_APPLY_UPD) {
        if (j->ok) {
            app.upd_apply_sent = 1;
            app.upd_apply_at = SDL_GetTicks();
            logmsg("update: updater sent to elfldr from %s - the app will restart", j->s1);
        } else {
            app.upd_consent = 0;
            app.upd_prompt_mode = 0;
            app.upd_prompt_open = 1;
            snprintf(app.upd_action_err, sizeof app.upd_action_err, "%s",
                     j->err[0] ? j->err : "cannot send updater to elfldr");
            app.upd_install_sent = 0;
            app.upd_install_seen_active = 0;
            logmsg("update: could not start updater: %s", j->err);
        }
    } else if (j->kind == J_UPD_CHECK) {
        if (j->ok) {
            logmsg("update: check requested (%s%s%s)", j->s_upd_state[0] ? j->s_upd_state : "no state",
                   j->s_upd_version[0] ? " " : "", j->s_upd_version);
            if (j->s_upd_state[0])
                apply_update_status(j->s_upd_state, j->s_upd_version, j->s_upd_msg, j->s_upd_notes,
                                    j->s_upd_got, j->s_upd_total);
        } else {
            logmsg("update: check request failed: %s", j->err);
            if (!app.upd_retry_at) app.upd_retry_at = SDL_GetTicks() + upd_retry_delay(app.upd_check_retries);
        }
    } else if (j->kind == J_UPD_INSTALL) {
        app.upd_install_pending = 0;
        if (j->ok) {
            app.upd_install_sent = 1;
            app.upd_install_at = SDL_GetTicks();
            logmsg("update: install requested for %s", app.upd_prompt_version);
            if (j->s_upd_state[0])
                apply_update_status(j->s_upd_state, j->s_upd_version, j->s_upd_msg, j->s_upd_notes,
                                    j->s_upd_got, j->s_upd_total);
            else if (!strcmp(app.upd_state, "available") || !strcmp(app.upd_state, "checking") ||
                     !app.upd_state[0]) {
                /* the service accepted the request; treat it as downloading until
                   /api/status reports the real state, so the app does not send
                   the install POST again on every loop iteration */
                snprintf(app.upd_state, sizeof app.upd_state, "downloading");
                snprintf(app.upd_msg, sizeof app.upd_msg, "Downloading update");
                snprintf(app.upd_version, sizeof app.upd_version, "%s", app.upd_prompt_version);
            }
        } else {
            app.upd_consent = 0;
            app.upd_install_sent = 0;
            app.upd_install_seen_active = 0;
            app.upd_prompt_mode = 0;
            app.upd_prompt_open = 1;
            snprintf(app.upd_action_err, sizeof app.upd_action_err, "%s",
                     j->err[0] ? j->err : "install request failed");
            logmsg("update: install request failed: %s", j->err);
            request_diag_upload("update-error");
        }
    } else if (j->kind == J_DIAG) {
        if (j->ok) logmsg("diagnostics upload requested (%s)", j->s2[0] ? j->s2 : "app");
        else logmsg("diagnostics upload request failed: %s", j->err);
    }
}

/* ------------------------------------------------------------------ drawing helpers */

static void fmt_int_commas(long long n, char* out, size_t cap) {
    char tmp[32];
    snprintf(tmp, sizeof tmp, "%lld", n < 0 ? -n : n);
    int len = (int)strlen(tmp);
    size_t o = 0;
    if (n < 0 && o + 1 < cap) out[o++] = '-';
    for (int i = 0; i < len && o + 1 < cap; i++) {
        if (i > 0 && (len - i) % 3 == 0 && o + 1 < cap) out[o++] = ',';
        out[o++] = tmp[i];
    }
    out[o] = 0;
}

static double now_sec(void) { return (double)SDL_GetTicks() / 1000.0; }

static void draw_soft_orb(float cx, float cy, float r, uint32_t rgb, int alpha) {
    for (int i = 0; i < 5; i++) {
        float rr = r * (1.0f - (float)i * 0.18f);
        int a = (int)((double)alpha * (double)(i + 1) / 5.0);
        if (rr <= 1.0f || a <= 0) continue;
        ui_circle(cx, cy, rr, ((uint32_t)a << 24) | rgb);
    }
}

static void draw_background(void) {
    ui_gradient_v(0, 0, 1920, 1080, C_BG1, C_BG0);
    /* slow lime / mint ambient washes */
    double t = now_sec();
    draw_soft_orb(1660.0f + (float)cos(t * 0.11) * 140.0f, 110.0f + (float)sin(t * 0.14) * 70.0f, 380.0f, 0xC9F531u, 0x0F);
    draw_soft_orb(380.0f + (float)cos(t * 0.09 + 1.3) * 120.0f, 980.0f + (float)sin(t * 0.10 + 0.4) * 80.0f, 340.0f,
                  0x4FE3B0u, 0x0C);
    /* lime hairline fading out across the top-right */
    ui_gradient_h(1480, 0, 440, 3, 0x00C9F531u, 0x99C9F531u);
}

/* Low-alpha cover wash behind a screen; the veil keeps the UI readable. */
static void draw_ambient_cover(int media, int alpha, uint32_t veil_top, uint32_t veil_bottom) {
    cover_entry_t* ce = media > 0 ? cover_find(media) : NULL;
    if (ce && ce->tex) ui_img_draw_cover_alpha(ce->tex, ce->w, ce->h, 0, 0, 1920, 1080, alpha);
    ui_gradient_v(0, 0, 1920, 1080, veil_top, veil_bottom);
}

static void draw_cover_placeholder(int x, int y, int w, int h, const char* title) {
    ui_round_rect_grad(x, y, w, h, 10, 0xFF25252Au, 0xFF141416u);
    /* slow moving sheen while the real cover is still loading */
    {
        double ph = fmod(now_sec() * 0.35 + (double)((x * 7 + y * 13) % 97) / 97.0, 1.0);
        int sw = 54;
        int sx = x - sw + (int)((double)(w + sw) * ph);
        int x0 = sx < x + 6 ? x + 6 : sx;
        int x1 = sx + sw > x + w - 6 ? x + w - 6 : sx + sw;
        if (x1 > x0 + 2 && h > 24) ui_rect(x0, y + 10, x1 - x0, h - 20, 0x09FFFFFFu);
    }
    char initial[8];
    initial[0] = 0;
    const char* p = title ? title : "";
    while (*p == ' ') p++;
    if (*p) {
        unsigned char c = (unsigned char)*p;
        if (c >= 'a' && c <= 'z') c = (unsigned char)(c - 32);
        initial[0] = (char)c;
        initial[1] = 0;
    }
    if (initial[0]) {
        int tw = ui_text_w(F_LIGHT, initial);
        int th = ui_text_h(F_LIGHT);
        ui_text(F_LIGHT, x + (w - tw) / 2, y + (h - th) / 2 - 4, initial, 0x30FFFFFFu);
    }
}

static void draw_focus_glow(int x, int y, int w, int h, int r) {
    /* gentle breathing pulse on the selection halo */
    double p = 0.5 + 0.5 * sin(now_sec() * 2.4);
    int a1 = 0x0A + (int)(0x06 * p);
    int a2 = 0x15 + (int)(0x0B * p);
    ui_round_rect_outline(x - 16, y - 16, w + 32, h + 32, r + 12, 10, ((uint32_t)a1 << 24) | 0xFFFFFFu);
    ui_round_rect_outline(x - 10, y - 10, w + 20, h + 20, r + 7, 6, ((uint32_t)a2 << 24) | 0xFFFFFFu);
}

static void draw_focus_ring(int x, int y, int w, int h, int r) {
    ui_round_rect_outline(x - 3, y - 3, w + 6, h + 6, r + 3, 3, 0xFFFFFFFFu);
}

static void draw_progress_pill(int x, int y, int w, int h, double frac, uint32_t col) {
    if (w <= 0 || h <= 0) return;
    if (frac < 0) frac = 0;
    if (frac > 1) frac = 1;
    ui_round_rect(x, y, w, h, h / 2, 0x24FFFFFFu);
    int fw = (int)((double)w * frac + 0.5);
    if (fw > 0) {
        if (fw < h) fw = h;
        if (fw > w) fw = w;
        ui_round_rect(x, y, fw, h, h / 2, col);
        if (frac < 1.0 && h >= 6 && fw > 12) {
            /* travelling sheen inside the filled part */
            int sw = fw < 90 ? fw : 90;
            double t = fmod(now_sec() * 0.55, 1.0);
            int sx = x + (int)((double)fw * t) - sw / 2;
            if (sx < x) sx = x;
            if (sx + sw > x + fw) sx = x + fw - sw;
            if (sw > 6 && sx >= x) ui_round_rect(sx, y + 1, sw, h - 2, (h - 2) / 2, 0x2EFFFFFFu);
        }
    }
}

/* Indeterminate progress: a soft pill sliding inside the track. Used while
   the browser is waiting on the service/retrying rather than advancing pages,
   so it never looks like a frozen 100%-full bar. */
static void draw_progress_indeterminate(int x, int y, int w, int h, uint32_t col) {
    if (w <= 0 || h <= 0) return;
    ui_round_rect(x, y, w, h, h / 2, 0x24FFFFFFu);
    int sw = w / 3;
    if (sw < h * 2) sw = h * 2;
    if (sw > w) sw = w;
    int span = w - sw;
    double t = 0.5 - 0.5 * cos(now_sec() * 2.4);
    int sx = x + (int)((double)span * t + 0.5);
    ui_round_rect(sx, y, sw, h, h / 2, col);
}

/* ------------------------------------------------------------------ controller glyphs + hints */

enum {
    BTN_NONE = 0, BTN_CROSS, BTN_CIRCLE, BTN_SQUARE, BTN_TRIANGLE,
    BTN_L1, BTN_R1, BTN_L2, BTN_R2, BTN_OPTIONS, BTN_DPAD,
    BTN_LSTICK, BTN_RSTICK, BTN_L3, BTN_R3
};

typedef struct {
    int btn;
    int second;
    const char* label;
} hint_t;

static float button_width(int b, float size) {
    switch (b) {
        case BTN_L1: case BTN_R1: return size * 1.45f;
        case BTN_L2: case BTN_R2: return size * 1.30f;
        case BTN_OPTIONS: case BTN_L3: case BTN_R3: return size * 1.05f;
        case BTN_NONE: return 0.0f;
        default: return size;
    }
}

static void glyph_text_center(int style, float cx, float cy, const char* s, uint32_t col) {
    int tw = ui_text_w(style, s);
    int th = ui_text_h(style);
    ui_text(style, (int)lroundf(cx - tw * 0.5f), (int)lroundf(cy - th * 0.5f) - 1, s, col);
}

static void draw_glyph(int b, float x, float cy, float size) {
    if (b == BTN_NONE) return;
    const uint32_t body = 0xF011131Fu;
    const uint32_t edge = 0x5C6C7196u;
    const uint32_t ink = 0xFFE4E3F5u;
    const float w = button_width(b, size);
    const float cx = x + w * 0.5f;
    if (b == BTN_CROSS || b == BTN_CIRCLE || b == BTN_SQUARE || b == BTN_TRIANGLE || b == BTN_DPAD) {
        ui_circle(cx, cy, size * 0.5f, body);
        ui_ring(cx, cy, size * 0.5f - 0.75f, 1.5f, edge);
        const float inner = size * 0.5f * 0.52f;
        const float stroke = size * 0.11f;
        uint32_t col = ink;
        switch (b) {
            case BTN_CROSS:
                col = HINT_CROSS;
                ui_line(cx - inner, cy - inner, cx + inner, cy + inner, stroke, col);
                ui_line(cx - inner, cy + inner, cx + inner, cy - inner, stroke, col);
                break;
            case BTN_CIRCLE:
                col = HINT_CIRCLE;
                ui_ring(cx, cy, inner + stroke * 0.3f, stroke, col);
                break;
            case BTN_SQUARE: {
                col = HINT_SQUARE;
                float s = inner * 1.7f;
                int thick = (int)lroundf(stroke * 0.8f);
                if (thick < 2) thick = 2;
                ui_round_rect_outline((int)lroundf(cx - s * 0.5f), (int)lroundf(cy - s * 0.5f),
                                      (int)lroundf(s), (int)lroundf(s), 2, thick, col);
                break;
            }
            case BTN_TRIANGLE:
                col = HINT_TRIANGLE;
                {
                    float tw = inner * 2.1f, th = inner * 1.85f;
                    float ax = cx, ay = cy - th * 0.52f;
                    float bx = cx - tw * 0.5f, by = cy + th * 0.46f;
                    float dx = cx + tw * 0.5f, dy = cy + th * 0.46f;
                    ui_line(ax, ay, bx, by, stroke, col);
                    ui_line(bx, by, dx, dy, stroke, col);
                    ui_line(dx, dy, ax, ay, stroke, col);
                }
                break;
            case BTN_DPAD: {
                float arm = size * 0.30f, t = size * 0.17f;
                ui_round_rect((int)lroundf(cx - t * 0.5f), (int)lroundf(cy - arm), (int)lroundf(t),
                              (int)lroundf(arm * 2), (int)lroundf(t * 0.3f), ink);
                ui_round_rect((int)lroundf(cx - arm), (int)lroundf(cy - t * 0.5f), (int)lroundf(arm * 2),
                              (int)lroundf(t), (int)lroundf(t * 0.3f), ink);
                ui_circle(cx, cy, t * 0.22f, body);
                break;
            }
            default: break;
        }
        return;
    }
    if (b == BTN_L1 || b == BTN_R1) {
        const float h = size * 0.74f;
        ui_round_rect((int)lroundf(x), (int)lroundf(cy - h * 0.5f), (int)lroundf(w), (int)lroundf(h),
                      (int)lroundf(h * 0.34f), body);
        ui_round_rect_outline((int)lroundf(x), (int)lroundf(cy - h * 0.5f), (int)lroundf(w),
                              (int)lroundf(h), (int)lroundf(h * 0.34f), 1, edge);
        ui_line(x + h * 0.45f, cy - h * 0.5f + 4.0f, x + w - h * 0.45f, cy - h * 0.5f + 4.0f, 2.0f, 0x66FFFFFFu);
        glyph_text_center(F_TINY, cx, cy, b == BTN_L1 ? "L1" : "R1", ink);
        return;
    }
    if (b == BTN_L2 || b == BTN_R2) {
        const float h = size * 0.92f;
        ui_round_rect((int)lroundf(x), (int)lroundf(cy - h * 0.5f), (int)lroundf(w), (int)lroundf(h),
                      (int)lroundf(h * 0.32f), body);
        ui_round_rect_outline((int)lroundf(x), (int)lroundf(cy - h * 0.5f), (int)lroundf(w),
                              (int)lroundf(h), (int)lroundf(h * 0.32f), 1, edge);
        ui_round_rect((int)lroundf(x + 5), (int)lroundf(cy - h * 0.5f + 5), (int)lroundf(w - 10),
                      (int)lroundf(h * 0.22f), (int)lroundf(h * 0.11f), 0x22FFFFFFu);
        glyph_text_center(F_TINY, cx, cy + 1, b == BTN_L2 ? "L2" : "R2", ink);
        return;
    }
    if (b == BTN_OPTIONS) {
        const float h = size * 0.70f;
        ui_round_rect((int)lroundf(x), (int)lroundf(cy - h * 0.5f), (int)lroundf(w), (int)lroundf(h),
                      (int)lroundf(h * 0.5f), body);
        ui_round_rect_outline((int)lroundf(x), (int)lroundf(cy - h * 0.5f), (int)lroundf(w),
                              (int)lroundf(h), (int)lroundf(h * 0.5f), 1, edge);
        float half = w * 0.20f;
        float stroke = size * 0.07f;
        for (int i = -1; i <= 1; i++)
            ui_line(cx - half, cy + (float)i * size * 0.13f, cx + half, cy + (float)i * size * 0.13f, stroke, ink);
        return;
    }
    if (b == BTN_L3 || b == BTN_R3) {
        const float h = size * 0.74f;
        ui_round_rect((int)lroundf(x), (int)lroundf(cy - h * 0.5f), (int)lroundf(w), (int)lroundf(h),
                      (int)lroundf(h * 0.34f), body);
        ui_round_rect_outline((int)lroundf(x), (int)lroundf(cy - h * 0.5f), (int)lroundf(w),
                              (int)lroundf(h), (int)lroundf(h * 0.34f), 1, edge);
        glyph_text_center(F_TINY, cx, cy, b == BTN_L3 ? "L3" : "R3", ink);
        return;
    }
    /* falls back to a small labelled cap */
    ui_circle(cx, cy, size * 0.5f, body);
    ui_ring(cx, cy, size * 0.5f - 0.75f, 1.5f, edge);
}

static float hints_width(const hint_t* h, int n) {
    const float size = 36.0f;
    float total = 0.0f;
    for (int i = 0; i < n; i++) {
        total += button_width(h[i].btn, size) + 12.0f + (float)ui_text_w(F_SM, h[i].label);
        if (h[i].second != BTN_NONE) total += 6.0f + button_width(h[i].second, size);
        if (i + 1 < n) total += 34.0f;
    }
    return total;
}

static void draw_footer_fade(void) {
    ui_gradient_v(0, 984, 1920, 46, 0x00000000u, 0xFA060A08u);
    ui_rect(0, 1030, 1920, 50, 0xF5050506u);
}

static void draw_hints(const hint_t* h, int n) {
    draw_footer_fade();
    if (!h || n <= 0) return;
    const float size = 36.0f;
    const float cy = 1040.0f;
    float cursor = 1820.0f - hints_width(h, n);
    int ty = (int)lroundf(cy - (float)ui_text_h(F_SM) * 0.5f) - 1;
    for (int i = 0; i < n; i++) {
        draw_glyph(h[i].btn, cursor, cy, size);
        cursor += button_width(h[i].btn, size);
        if (h[i].second != BTN_NONE) {
            cursor += 6.0f;
            draw_glyph(h[i].second, cursor, cy, size);
            cursor += button_width(h[i].second, size);
        }
        cursor += 12.0f;
        ui_text(F_SM, (int)lroundf(cursor), ty, h[i].label, 0xFFD8E4DAu);
        cursor += (float)ui_text_w(F_SM, h[i].label) + 34.0f;
    }
}

/* ------------------------------------------------------------------ top bar */

static void draw_brand_mark(int x, int y, int s) {
    if (g_brand_tex) {
        ui_img_draw(g_brand_tex, x, y, s, s);
        return;
    }
    ui_round_rect(x, y, s, s, s / 4, C_RED);
    ui_circle((float)(x + s / 2), (float)(y + s / 2), (float)(s * 18 / 100), C_WHITE);
}

static int draw_tab(int x, int y, int h, const char* label, int active, int count) {
    char cnt[16];
    cnt[0] = 0;
    if (count > 0) snprintf(cnt, sizeof cnt, "%d", count);
    int tw = ui_text_w(F_MED, label);
    int cw = cnt[0] ? ui_text_w(F_TINY, cnt) + 18 : 0;
    int w = 24 + tw + (cw ? 10 + cw : 0) + 24;
    if (active) {
        ui_round_rect(x, y, w, h, h / 2, 0x1FFFFFFFu);
        ui_round_rect_outline(x, y, w, h, h / 2, 1, 0x2EFFFFFFu);
    }
    ui_text(F_MED, x + 24, y + (h - ui_text_h(F_MED)) / 2 - 1, label, active ? C_TEXT : C_TEXT2);
    if (cw) {
        int px = x + 24 + tw + 10;
        int py = y + (h - 24) / 2;
        ui_round_rect(px, py, cw, 24, 12, C_WHITE);
        ui_text_center(F_TINY, px + cw / 2, py + (24 - ui_text_h(F_TINY)) / 2 - 1, cnt, C_DARK);
    }
    return w;
}

/* kept-host labels: csv tokens are "akirabox", "datanodes", "vikingfile" */
static void host_label_pretty(const char* tok, char* out, size_t cap) {
    if (!strcmp(tok, "akirabox")) snprintf(out, cap, "AkiraBox");
    else if (!strcmp(tok, "datanodes")) snprintf(out, cap, "DataNodes");
    else if (!strcmp(tok, "vikingfile")) snprintf(out, cap, "Vikingfile");
    else snprintf(out, cap, "%s", tok);
}

static void host_label_short(const char* tok, char* out, size_t cap) {
    if (!strcmp(tok, "akirabox")) snprintf(out, cap, "AKIRA");
    else if (!strcmp(tok, "datanodes")) snprintf(out, cap, "DATA");
    else if (!strcmp(tok, "vikingfile")) snprintf(out, cap, "VIKI");
    else snprintf(out, cap, "%s", tok);
}

/* draws a chip per kept host in the csv; returns total width drawn */
static int draw_host_chips(const char* csv, int x, int y, int compact, int right_limit) {
    if (!csv || !*csv) return 0;
    char tmp[64];
    snprintf(tmp, sizeof tmp, "%s", csv);
    int cx = x;
    for (char* sv = NULL, *tk = strtok_r(tmp, ",", &sv); tk; tk = strtok_r(NULL, ",", &sv)) {
        if (strcmp(tk, "akirabox") && strcmp(tk, "datanodes") && strcmp(tk, "vikingfile")) continue;
        char lbl[24];
        if (compact) host_label_short(tk, lbl, sizeof lbl);
        else host_label_pretty(tk, lbl, sizeof lbl);
        int style = compact ? F_TINY : F_SMALL;
        int tw = ui_text_w(style, lbl);
        int ch = compact ? 24 : 34;
        int cw = tw + (compact ? 24 : 38);
        if (cx + cw > right_limit) break;
        ui_round_rect(cx, y, cw, ch, compact ? 8 : 17, compact ? 0xD90A150Fu : 0x2A101E16u);
        ui_round_rect_outline(cx, y, cw, ch, compact ? 8 : 17, 1, compact ? 0x99C9F531u : 0xB0C9F531u);
        if (compact) {
            ui_circle((float)(cx + 9), (float)(y + ch / 2), 2.6f, C_RED);
            ui_text(style, cx + 15, y + (ch - ui_text_h(style)) / 2 - 1, lbl, C_RED2);
        } else {
            ui_circle((float)(cx + 14), (float)(y + ch / 2), 3.6f, C_RED);
            ui_text(style, cx + 25, y + (ch - ui_text_h(style)) / 2 - 1, lbl, C_TEXT);
        }
        cx += cw + (compact ? 6 : 10);
    }
    return cx - x;
}

/* left rail: brand, Store / Library / Downloads, category list, status */
static void draw_topbar(void) {
    ui_gradient_v(0, 0, RAIL_W, 1080, 0xFF101C15u, 0xFF070C09u);
    ui_rect(RAIL_W, 0, 1, 1080, 0x22FFFFFFu);
    ui_gradient_v(RAIL_W, 0, 3, 240, 0xFFC9F531u, 0x00C9F531u);

    draw_brand_mark(26, 30, 54);
    ui_text(F_TITLE, 94, 30, "PSPKG", C_TEXT);
    ui_text(F_TINY, 96, 70, "GAME STORE", C_RED);

    const int nx = 18, nw = RAIL_W - 36;
    const char* names[3] = {"STORE", "LIBRARY", "DOWNLOADS"};
    int screens[3] = {SCR_CATALOG, SCR_LIBRARY, SCR_DOWNLOADS};
    int badges[3];
    badges[0] = 0;
    badges[1] = app.installed_count;
    badges[2] = app.ndl_active;
    if (job_active_now() && badges[2] < 1) badges[2] = 1;
    int store_active = (app.screen == SCR_CATALOG || app.screen == SCR_DETAIL);
    int ny = 136;
    for (int i = 0; i < 3; i++) {
        int active = (i == 0) ? store_active : (app.screen == screens[i]);
        if (active) ui_round_rect(nx, ny, nw, 56, 16, C_RED);
        char b[16] = "";
        int bw = 0;
        if (badges[i] > 0) {
            snprintf(b, sizeof b, "%d", badges[i]);
            bw = ui_text_w(F_TINY, b) + 16;
        }
        int tw = ui_text_w(F_MED, names[i]);
        int tx = nx + 42;
        int badge_x = tx + tw + 8;
        if (bw > 0 && badge_x + bw > nx + nw - 6) {
            badge_x = nx + nw - 6 - bw;
            tx = badge_x - 8 - tw;
            if (tx < nx + 32) tx = nx + 32;
        }
        ui_circle((float)(tx - 16), (float)(ny + 28), 4.2f, active ? C_DARK : C_TEXT3);
        ui_text_clip(F_MED, tx, ny + (56 - ui_text_h(F_MED)) / 2 - 1, nx + nw - tx - (bw ? bw + 12 : 6), names[i],
                     active ? C_DARK : C_TEXT2);
        if (bw > 0) {
            ui_round_rect(badge_x, ny + 16, bw, 24, 12, active ? 0x2E08100Bu : 0x22FFFFFFu);
            ui_text_center(F_TINY, badge_x + bw / 2, ny + 16 + (24 - ui_text_h(F_TINY)) / 2 - 1, b, active ? C_DARK : C_TEXT);
        }
        ny += 64;
    }

    /* categories */
    int cy = 364;
    ui_rect(nx, cy, nw, 1, C_LINE2);
    ui_text(F_TINY, nx + 6, cy + 18, "CATEGORIES", C_TEXT3);
    cy += 46;
    int maxrows = (984 - cy) / 40;
    if (maxrows < 4) maxrows = 4;
    int top = 0;
    if (app.cat_sel >= maxrows) top = app.cat_sel - maxrows + 1;
    if (top > app.ncats - maxrows) top = app.ncats - maxrows;
    if (top < 0) top = 0;
    for (int r = 0; r < maxrows && top + r < app.ncats; r++) {
        int i = top + r;
        int sel = (i == app.cat_sel);
        int y = cy + r * 40;
        if (sel) {
            ui_round_rect(nx, y, nw, 36, 10, 0x24C9F531u);
            ui_round_rect(nx + 8, y + 9, 3, 18, 2, C_RED);
        }
        ui_text_clip(F_SM, nx + 20, y + (36 - ui_text_h(F_SM)) / 2 - 1, nw - 80, app.cats[i].name,
                     sel ? C_RED2 : C_TEXT2);
        char cnt[16];
        snprintf(cnt, sizeof cnt, "%d", app.cats[i].count);
        ui_text_right(F_TINY, nx + nw - 12, y + (36 - ui_text_h(F_TINY)) / 2, cnt, sel ? C_RED : C_MUTED);
    }

    /* bottom status */
    int sy = 1012;
    ui_rect(nx, sy - 14, nw, 1, C_LINE2);
    if (app.online) {
        ui_circle(26.0f, (float)(sy + 6), 4.5f, C_RED);
        char num[32], out[140];
        fmt_int_commas(app.catalog_count, num, sizeof num);
        snprintf(out, sizeof out, "ONLINE  ·  %s games", num);
        ui_text(F_TINY, nx + 24, sy, out, C_TEXT2);
        char sub[80];
        if (job_active_now()) {
            if (!strcmp(app.job_state, "downloading")) {
                int pct = app.job_total > 0 ? (int)(100.0 * app.job_got / app.job_total) : 0;
                snprintf(sub, sizeof sub, "Downloading  ·  %d%%", pct);
            } else if (!strcmp(app.job_state, "installing")) snprintf(sub, sizeof sub, "Installing on PS5");
            else if (!strcmp(app.job_state, "extracting")) snprintf(sub, sizeof sub, "Unpacking archive");
            else snprintf(sub, sizeof sub, "Resolving link");
        } else snprintf(sub, sizeof sub, "v%s  ·  PS5 native", APP_VERSION);
        ui_text(F_TINY, nx, sy + 24, sub, C_TEXT3);
    } else {
        ui_circle(26.0f, (float)(sy + 6), 4.5f, C_AMBER);
        ui_text(F_TINY, nx + 24, sy, "STARTING SERVICE", C_AMBER);
        ui_text(F_TINY, nx, sy + 24, "pspkgd  ·  port 34280", C_TEXT3);
    }
}

/* ------------------------------------------------------------------ catalog screen */

static void draw_catalog_sidebar(int x, int y, int w) {
    ui_text(F_TINY, x + 6, y, "BROWSE", C_TEXT3);
    int iy = y + 32;
    for (int i = 0; i < app.ncats; i++) {
        if (iy + 44 > 990) break;
        int sel = (i == app.cat_sel);
        if (sel) {
            /* soft accent halo behind the active pill, then a small accent tick */
            ui_round_rect(x - 6, iy - 4, w + 12, 50, 25, 0x1F5FE02Au);
            ui_round_rect(x, iy, w, 42, 21, C_WHITE);
            ui_round_rect(x + 9, iy + 13, 3, 16, 2, C_RED);
        }
        ui_text_clip(F_MED, x + (sel ? 24 : 22), iy + (42 - ui_text_h(F_MED)) / 2 - 1, w - 22 - 62, app.cats[i].name,
                     sel ? C_DARK : C_TEXT2);
        char cnt[24];
        snprintf(cnt, sizeof cnt, "%d", app.cats[i].count);
        ui_text_right(F_SMALL, x + w - 22, iy + (42 - ui_text_h(F_SMALL)) / 2 - 1, cnt,
                      sel ? 0xB3080808u : C_TEXT3);
        iy += 46;
    }
}

static void draw_cover_art(int media, const char* title, int x, int y, int w, int h, int sel) {
    cover_entry_t* ce = media > 0 ? cover_find(media) : NULL;
    if (ce && ce->tex) {
        /* covers fade in over ~240 ms instead of popping in at full brightness */
        unsigned int age = SDL_GetTicks() - ce->born;
        if (ce->born && age < 240u) {
            int a = (int)(255u * age / 240u);
            if (a < 0) a = 0;
            ui_img_draw_cover_alpha(ce->tex, ce->w, ce->h, x, y, w, h, a);
        } else {
            ui_img_draw_cover(ce->tex, ce->w, ce->h, x, y, w, h);
        }
        ui_rect(x, y, w, 1, 0x1FFFFFFFu);
        ui_rect(x, y + h - 1, w, 1, 0x1FFFFFFFu);
        ui_rect(x, y, 1, h, 0x1FFFFFFFu);
        ui_rect(x + w - 1, y, 1, h, 0x1FFFFFFFu);
    } else {
        draw_cover_placeholder(x, y, w, h, title);
    }
    if (!sel) ui_rect(x, y, w, h, 0x1A000000u);
}

static void draw_format_badge(int x, int y, const char* fmt, int reserve_top_right) {
    char fshort[8];
    const char* src = fmt[0] ? fmt : "FPKG";
    size_t n = 0;
    while (src[n] && src[n] != ' ' && n + 1 < sizeof fshort) {
        fshort[n] = src[n];
        n++;
    }
    fshort[n] = 0;
    int fw = ui_text_w(F_TINY, fshort) + 18;
    int bx = reserve_top_right ? x - fw : x;
    ui_round_rect(bx, y, fw, 26, 8, 0xCC08080Au);
    ui_text(F_TINY, bx + (fw - ui_text_w(F_TINY, fshort)) / 2,
            y + (26 - ui_text_h(F_TINY)) / 2 - 1, fshort, C_TEXT);
}

static void draw_skeleton_catalog(void) {
    const int mx = CX, mw = CW;
    const int gap_x = 20;
    const int card_w = (mw - gap_x * (COLS - 1)) / COLS;
    const int cover_h = 392;
    double t = fmod(now_sec(), 1.2) / 1.2;
    double pulse = sin(t * 3.14159265);
    uint32_t a_top = (uint32_t)(0x12 + (int)(0x0A * pulse)) << 24 | 0xC9F531u;
    uint32_t a_bot = (uint32_t)(0x08 + (int)(0x05 * pulse)) << 24 | 0xC9F531u;
    for (int r = 0; r < VIS_ROWS; r++) {
        for (int c = 0; c < COLS; c++) {
            int x = mx + c * (card_w + gap_x);
            int y = 164 + r * (cover_h + 16);
            ui_round_rect_grad(x, y, card_w, cover_h, 14, a_top, a_bot);
            ui_round_rect(x + 12, y + cover_h - 46, card_w * 3 / 4, 14, 7, a_bot);
            ui_round_rect(x + 12, y + cover_h - 24, card_w / 2, 11, 5, a_bot);
        }
    }
}

static void draw_service_starting(void) {
    double t = now_sec();
    float cx = 960.0f, cy = 330.0f, r = 38.0f;
    ui_ring(cx, cy, r, 4.0f, 0x24FFFFFFu);
    for (int i = 0; i < 10; i++) {
        double a = t * 4.2 + (double)i * 0.45;
        float px = cx + (float)cos(a) * r;
        float py = cy + (float)sin(a) * r;
        int alpha = 35 + (225 * i) / 9;
        uint32_t col = ((uint32_t)alpha << 24) | 0xFFFFFFu;
        ui_circle(px, py, 3.6f, col);
    }
    ui_text_center(F_H1, 960, 408, app.inproc_started ? "Starting the store service on this console" : "Starting the store service", C_TEXT);
    if (app.svc_err[0]) {
        ui_text_center(F_SM, 960, 482, app.svc_err, C_AMBER);
        ui_text_center(F_SMALL, 960, 518,
                       "nexHEN/etaHEN: keep ELF Loader (elfldr, port 9021) enabled, or add pspkgd.elf to autoload.",
                       C_TEXT3);
    } else {
        ui_text_center(F_SM, 960, 482, "The console-side service is launched automatically on this console.", C_TEXT2);
    }
    if (app.svc_msg[0]) ui_text_center(F_SMALL, 960, app.svc_err[0] ? 550 : 528, app.svc_msg, C_GREEN);
    if (app.conn_err[0] && strcmp(app.conn_err, app.svc_err) != 0)
        ui_text_center(F_SMALL, 960, app.svc_err[0] ? 578 : 560, app.conn_err, C_TEXT3);
    {
        char lb[420];
        snprintf(lb, sizeof lb, "app log: %s  ·  service log: /data/pspkgstore/service.log", log_path());
        ui_text_center(F_SMALL, 960, 640, lb, C_MUTED);
    }
    hint_t hints[] = {
        {BTN_CROSS, BTN_NONE, "Retry"},
        {BTN_OPTIONS, BTN_NONE, "Library"},
        {BTN_SQUARE, BTN_NONE, "Downloads"},
    };
    draw_hints(hints, 3);
}

static void draw_catalog(void) {
    draw_background();
    /* selected poster washes the whole backdrop */
    if (app.online && app.n > 0 && app.sel >= 0 && app.sel < app.n)
        draw_ambient_cover(app.items[app.sel].media, 0x44, 0xA8060A08u, 0xE80E1913u);
    draw_topbar();

    if (!app.online) {
        draw_service_starting();
        return;
    }

    const int mx = CX, mw = CW;
    const char* cat_name = app.cat_sel < app.ncats ? app.cats[app.cat_sel].name : "All Games";
    char heading[160];
    if (app.search[0]) snprintf(heading, sizeof heading, "Search: %s", app.search);
    else snprintf(heading, sizeof heading, "%s", cat_name);
    ui_text_clip(F_HERO, mx, 30, 1040, heading, C_TEXT);

    char num[32], sub[220];
    fmt_int_commas(app.total, num, sizeof num);
    if (app.search[0]) snprintf(sub, sizeof sub, "%s result%s for \"%s\"", num, app.total == 1 ? "" : "s", app.search);
    else if (app.n > 0 && app.n < app.total) {
        char loaded[32];
        fmt_int_commas(app.n, loaded, sizeof loaded);
        snprintf(sub, sizeof sub, "%s games  ·  %s loaded so far", num, loaded);
    } else snprintf(sub, sizeof sub, "%s games", num);
    ui_text(F_TINY, mx + 2, 114, "PSPKG GAME CATALOGUE", C_RED);
    ui_text_clip(F_SMALL, mx + 2 + ui_text_w(F_TINY, "PSPKG GAME CATALOGUE") + 16, 112, 700, sub, C_TEXT3);

    /* sort pill (Triangle cycles) + search pill (L3) top-right */
    const int ph = 52, py = 44;
    const char* sort_lbl = app.sort_idx == 1 ? "Z – A" : app.sort_idx == 2 ? "NEWEST" : "A – Z";
    int pw = 228, px = CR - pw;
    ui_round_rect(px, py, pw, ph, 14, C_PANEL);
    ui_round_rect_outline(px, py, pw, ph, 14, 1, C_LINE);
    ui_circle((float)(px + 22), (float)(py + ph / 2), 4.0f, C_RED);
    ui_text(F_TINY, px + 36, py + (ph - ui_text_h(F_TINY)) / 2 - 1, "SORT", C_TEXT3);
    ui_text(F_MED, px + 88, py + (ph - ui_text_h(F_MED)) / 2 - 1, sort_lbl, C_TEXT);
    {
        float cx2 = (float)(px + pw - 26), cy2 = (float)(py + ph / 2);
        ui_line(cx2 - 6.0f, cy2 - 3.0f, cx2, cy2 + 3.0f, 2.0f, C_TEXT2);
        ui_line(cx2, cy2 + 3.0f, cx2 + 6.0f, cy2 - 3.0f, 2.0f, C_TEXT2);
    }
    {
        int qw = 330, qx = px - qw - 14;
        ui_round_rect(qx, py, qw, ph, 14, C_PANEL);
        ui_round_rect_outline(qx, py, qw, ph, 14, 1, C_LINE);
        ui_ring((float)(qx + 28), (float)(py + ph / 2 - 1), 7.0f, 2.0f, C_RED);
        ui_line((float)(qx + 33), (float)(py + ph / 2 + 4), (float)(qx + 39), (float)(py + ph / 2 + 10), 2.0f, C_RED);
        if (app.search[0]) ui_text_clip(F_MED, qx + 54, py + (ph - ui_text_h(F_MED)) / 2 - 1, qw - 72, app.search, C_TEXT);
        else ui_text(F_SM, qx + 54, py + (ph - ui_text_h(F_SM)) / 2 - 1, "Search games  ·  L3", C_TEXT3);
    }
    if (app.cat_pending && app.n > 0)
        ui_text_right(F_SMALL, CR, 106, "Loading more…", C_TEXT3);

    hint_t hints[8];
    int nh = 0;

    if (app.n == 0) {
        const int cxm = mx + mw / 2;
        if (app.cat_err[0]) {
            ui_text_center(F_TITLE, cxm, 430, "Could not load the catalogue", C_TEXT);
            ui_text_center(F_SM, cxm, 478, app.cat_err, C_TEXT3);
        } else if (app.search[0] && app.gen_loaded == app.gen && !app.cat_pending) {
            ui_text_center(F_HERO, cxm, 420, "No games match", C_TEXT);
            ui_text_center(F_SM, cxm, 498, "Press L3 to change or clear the search.", C_TEXT3);
        } else if (app.catalog_count == 0 && app.crawling) {
            ui_text_center(F_H1, cxm, 410, "Building the console catalogue", C_TEXT);
            if (app.crawl_retrying) {
                ui_text_center(F_SM, cxm, 480, app.crawl_err[0] ? "Connection problem - retrying automatically" : "Retrying…", C_TEXT2);
                draw_progress_indeterminate(cxm - 300, 560, 600, 10, C_RED);
                ui_text_center(F_SMALL, cxm, 600, "The store retries by itself - no need to restart the app.", C_TEXT3);
            } else if (app.crawl_pages > 0 && app.crawl_page < app.crawl_pages) {
                char line[128];
                snprintf(line, sizeof line, "page %d / %d", app.crawl_page, app.crawl_pages);
                ui_text_center(F_SM, cxm, 480, line, C_TEXT2);
                draw_progress_pill(cxm - 300, 530, 600, 10, (double)app.crawl_page / app.crawl_pages, C_RED);
                ui_text_center(F_SMALL, cxm, 564, "Games and cover art are fetched directly on the console.", C_TEXT3);
            } else {
                ui_text_center(F_SM, cxm, 480, "starting the sources…", C_TEXT2);
                draw_progress_indeterminate(cxm - 300, 530, 600, 10, C_RED);
                ui_text_center(F_SMALL, cxm, 564, "Games and cover art are fetched directly on the console.", C_TEXT3);
            }
        } else if (app.catalog_count == 0 && (app.verifying || app.verify_pending > 0)) {
            ui_text_center(F_H1, cxm, 410, "Checking game links on console", C_TEXT);
            char line[128];
            snprintf(line, sizeof line, "%d games still being checked", app.verify_pending);
            ui_text_center(F_SM, cxm, 480, line, C_TEXT2);
            draw_progress_pill(cxm - 300, 530, 600, 10,
                               app.catalog_total > 0 ? (double)(app.catalog_total - app.verify_pending) / app.catalog_total : 0,
                               C_RED);
            ui_text_center(F_SMALL, cxm, 564, "Only games with an automatic console download are kept.", C_TEXT3);
        } else if (app.catalog_count == 0 && app.crawl_err[0]) {
            ui_text_center(F_H1, cxm, 410, "Catalogue could not refresh", C_TEXT);
            ui_text_center(F_SM, cxm, 480, app.crawl_err, C_TEXT3);
            ui_text_center(F_SMALL, cxm, 540, "The store retries automatically - check the console's internet connection.", C_TEXT3);
        } else if (app.gen_loaded == app.gen) {
            ui_text_center(F_H1, cxm, 430, "Nothing in this category yet", C_TEXT);
            ui_text_center(F_SM, cxm, 498, "Pick another category on the left.", C_TEXT3);
        } else {
            draw_skeleton_catalog();
        }
        hints[nh++] = (hint_t){BTN_CROSS, BTN_NONE, "Open game"};
        hints[nh++] = (hint_t){BTN_L1, BTN_R1, "Category"};
        hints[nh++] = (hint_t){BTN_TRIANGLE, BTN_NONE, "Sort"};
        hints[nh++] = (hint_t){BTN_L3, BTN_NONE, "Search"};
        hints[nh++] = (hint_t){BTN_R3, BTN_NONE, "Refresh"};
        hints[nh++] = (hint_t){BTN_OPTIONS, BTN_NONE, "Library"};
        hints[nh++] = (hint_t){BTN_SQUARE, BTN_NONE, "Downloads"};
        draw_hints(hints, nh);
        return;
    }

    /* poster wall: 5 x 2 tall posters */
    const int gap_x = 20;
    const int card_w = (mw - gap_x * (COLS - 1)) / COLS;
    const int cover_h = 392;
    const int row_gap = 16;
    const int gy0 = 164;

    for (int r = 0; r < VIS_ROWS; r++) {
        for (int c = 0; c < COLS; c++) {
            int idx = (app.top_row + r) * COLS + c;
            if (idx >= app.n) break;
            cat_item_t* it = &app.items[idx];
            int sel = (idx == app.sel);
            int x = mx + c * (card_w + gap_x);
            int y = gy0 + r * (cover_h + row_gap);
            int lift = sel ? 5 : 0;
            int px = x, py2 = y - lift;
            if (sel) {
                ui_round_rect(px + 4, py2 + cover_h - 6, card_w - 8, 26, 13, 0x66000000u);
                ui_round_rect_outline(px - 9, py2 - 9, card_w + 18, cover_h + 18, 24, 7, 0x30C9F531u);
                ui_round_rect_outline(px - 4, py2 - 4, card_w + 8, cover_h + 8, 20, 3, C_RED);
            }
            cover_entry_t* ce = it->media > 0 ? cover_find(it->media) : NULL;
            if (ce && ce->tex) {
                unsigned int age = SDL_GetTicks() - ce->born;
                if (ce->born && age < 240u) {
                    int a = (int)(255u * age / 240u);
                    if (a < 0) a = 0;
                    ui_img_draw_cover_alpha(ce->tex, ce->w, ce->h, px, py2, card_w, cover_h, a);
                } else {
                    ui_img_draw_cover(ce->tex, ce->w, ce->h, px, py2, card_w, cover_h);
                }
            } else {
                draw_cover_placeholder(px, py2, card_w, cover_h, it->title);
            }
            if (!sel) ui_rect(px, py2, card_w, cover_h, 0x22000000u);
            ui_gradient_v(px, py2 + cover_h - 138, card_w, 138, 0x00000000u, 0xF2070C09u);
            ui_rect(px, py2, card_w, 1, 0x22FFFFFFu);
            ui_rect(px, py2, 1, cover_h, 0x22FFFFFFu);
            ui_rect(px + card_w - 1, py2, 1, cover_h, 0x22FFFFFFu);

            int chip_left = px + card_w - 10;
            {
                char fshort[10];
                const char* src = it->fmt[0] ? it->fmt : "FPKG";
                size_t n = 0;
                while (src[n] && src[n] != ' ' && n + 1 < sizeof fshort) { fshort[n] = src[n]; n++; }
                fshort[n] = 0;
                int w2 = ui_text_w(F_TINY, fshort) + 18;
                int bx = chip_left - w2;
                ui_round_rect(bx, py2 + 10, w2, 26, 8, 0xCC07100Bu);
                ui_round_rect_outline(bx, py2 + 10, w2, 26, 8, 1, 0x30FFFFFFu);
                ui_text(F_TINY, bx + 9, py2 + 10 + (26 - ui_text_h(F_TINY)) / 2 - 1, fshort, C_TEXT);
                chip_left = bx - 6;
            }
            {
                int ps4 = it->id >= 10000000;
                const char* pl = ps4 ? "PS4" : "PS5";
                int w2 = ui_text_w(F_TINY, pl) + 18;
                int bx = chip_left - w2;
                ui_round_rect(bx, py2 + 10, w2, 26, 8, ps4 ? 0xFFE7E2CFu : C_RED);
                ui_text(F_TINY, bx + 9, py2 + 10 + (26 - ui_text_h(F_TINY)) / 2 - 1, pl, C_DARK);
            }
            if (it->hosts[0]) draw_host_chips(it->hosts, px + 10, py2 + 44, 1, px + card_w - 10);

            ui_text_clip(F_SM, px + 12, py2 + cover_h - 64, card_w - 24, it->title, sel ? C_TEXT : 0xFFE4ECE5u);
            char line2[96] = {0};
            uint32_t l2col = C_TEXT3;
            if (app.job_id > 0 && app.job_wp == it->id && app.job_state[0] && !job_terminal(app.job_state)) {
                if (!strcmp(app.job_state, "browser"))
                    snprintf(line2, sizeof line2, "Resolving link…");
                else if (!strcmp(app.job_state, "downloading")) {
                    int pct = app.job_total > 0 ? (int)(100.0 * app.job_got / app.job_total) : 0;
                    char eta[32] = "";
                    fmt_eta(app.job_total - app.job_got, app.job_speed, eta, sizeof eta);
                    if (eta[0]) snprintf(line2, sizeof line2, "Downloading  %d%%  ·  %s", pct, eta);
                    else snprintf(line2, sizeof line2, "Downloading  %d%%", pct);
                } else if (!strcmp(app.job_state, "extracting"))
                    snprintf(line2, sizeof line2, "Unpacking…");
                else if (!strcmp(app.job_state, "installing"))
                    snprintf(line2, sizeof line2, "Installing on PS5…");
                else if (!strcmp(app.job_state, "paused"))
                    snprintf(line2, sizeof line2, "Paused");
                l2col = C_RED2;
            } else if (it->ready) {
                snprintf(line2, sizeof line2, "Installed");
                l2col = C_GREEN;
            } else if (it->date[0]) {
                pretty_date(it->date, line2, sizeof line2);
            }
            if (line2[0]) {
                if (l2col == C_GREEN) {
                    ui_circle((float)(px + 17), (float)(py2 + cover_h - 26), 3.5f, C_GREEN);
                    ui_text(F_TINY, px + 26, py2 + cover_h - 36, line2, l2col);
                } else {
                    ui_text(F_TINY, px + 12, py2 + cover_h - 36, line2, l2col);
                }
            }
        }
    }

    /* thin position rail on the right edge */
    if (app.total > VIS_ROWS * COLS) {
        const int rx = CR + 10, rw = 4;
        const int ry = gy0, rh = cover_h + row_gap + cover_h;
        int rows_total = (app.total + COLS - 1) / COLS;
        if (rows_total < VIS_ROWS) rows_total = VIS_ROWS;
        ui_round_rect(rx, ry, rw, rh, 2, 0x1AFFFFFFu);
        int loaded_h = (int)((double)rh * (double)app.n / (double)app.total);
        if (loaded_h > rh) loaded_h = rh;
        if (loaded_h > 6) ui_round_rect(rx, ry, rw, loaded_h, 2, 0x2EFFFFFFu);
        int thumb_h = (int)((double)rh * (double)VIS_ROWS / (double)rows_total);
        if (thumb_h < 34) thumb_h = 34;
        if (thumb_h > rh) thumb_h = rh;
        int max_top = rows_total - VIS_ROWS;
        if (max_top < 1) max_top = 1;
        int tr = app.top_row;
        if (tr < 0) tr = 0;
        if (tr > max_top) tr = max_top;
        int ty = ry + (int)((double)(rh - thumb_h) * (double)tr / (double)max_top);
        ui_round_rect(rx - 2, ty, rw + 4, thumb_h, 3, C_RED);
    }

    hints[nh++] = (hint_t){BTN_CROSS, BTN_NONE, "Open game"};
    hints[nh++] = (hint_t){BTN_DPAD, BTN_NONE, "Navigate"};
    hints[nh++] = (hint_t){BTN_L1, BTN_R1, "Category"};
    hints[nh++] = (hint_t){BTN_TRIANGLE, BTN_NONE, "Sort"};
    hints[nh++] = (hint_t){BTN_L3, BTN_NONE, "Search"};
    hints[nh++] = (hint_t){BTN_R3, BTN_NONE, "Refresh"};
    hints[nh++] = (hint_t){BTN_OPTIONS, BTN_NONE, "Library"};
    hints[nh++] = (hint_t){BTN_SQUARE, BTN_NONE, "Downloads"};
    draw_hints(hints, nh);
}

static void draw_search_overlay(void) {
    ui_rect(0, 0, 1920, 1080, 0xB8050506u);
    int px = 260, py = 170, pw = 1400, ph = 740;
    ui_round_rect_grad(px, py, pw, ph, 26, 0xFF1C1C20u, 0xFF101012u);
    ui_round_rect_outline(px, py, pw, ph, 26, 1, C_LINE);

    ui_text(F_TINY, px + 54, py + 32, "SEARCH GAMES", C_TEXT3);
    ui_text(F_TITLE, px + 54, py + 52, "Find a game", C_TEXT);

    const int fx = px + 54, fy = py + 102, fw = pw - 108, fh = 64;
    ui_round_rect(fx, fy, fw, fh, 18, C_FIELD_OPEN);
    ui_round_rect_outline(fx, fy, fw, fh, 18, 1, 0x30FFFFFFu);
    if (app.search_edit[0]) {
        ui_text_clip(F_TITLE, fx + 26, fy + (fh - ui_text_h(F_TITLE)) / 2 - 1, fw - 60, app.search_edit, C_TEXT);
    } else {
        ui_text(F_MED, fx + 26, fy + (fh - ui_text_h(F_MED)) / 2 - 1, "Type a game name below", C_MUTED);
    }
    if ((SDL_GetTicks() / 500) % 2 == 0 || !app.search_edit[0]) {
        int qw = app.search_edit[0] ? ui_text_w(F_TITLE, app.search_edit) : 0;
        int cx = fx + 26 + qw + 3;
        if (cx > fx + fw - 26) cx = fx + fw - 26;
        ui_rect(cx, fy + 14, 2, fh - 28, C_WHITE);
    }

    const int kw = 120, kh = 66, gx = 10, gy = 10;
    const int grid_w = 10 * kw + 9 * gx;
    const int kx0 = px + (pw - grid_w) / 2;
    const int ky0 = py + 196;
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 10; c++) {
            const char* k = KB_ROWS[r][c];
            int x = kx0 + c * (kw + gx);
            int y = ky0 + r * (kh + gy);
            int sel = (app.search_kr == r && app.search_kc == c);
            int is_del = !strcmp(k, "DEL");
            if (sel) ui_round_rect(x - 3, y - 3, kw + 6, kh + 6, 18, 0xFFFFFFFFu);
            ui_round_rect(x, y, kw, kh, 15, sel ? C_RED : (is_del ? 0x22C9F531u : C_FIELD));
            if (!sel) ui_round_rect_outline(x, y, kw, kh, 15, 1, 0x22FFFFFFu);
            uint32_t col = sel ? C_DARK : (is_del ? C_RED2 : C_TEXT);
            int tw = ui_text_w(F_MED, k);
            ui_text(F_MED, x + (kw - tw) / 2, y + (kh - ui_text_h(F_MED)) / 2 - 1, k, col);
        }
    }

    const int by = ky0 + 4 * (kh + gy) + 8;
    const int bw[3] = {600, 290, 380};
    int bx = kx0;
    for (int c = 0; c < 3; c++) {
        int sel = (app.search_kr == 4 && app.search_kc == c);
        if (sel) ui_round_rect(bx - 3, by - 3, bw[c] + 6, kh + 6, 18, 0xFFFFFFFFu);
        ui_round_rect(bx, by, bw[c], kh, 15, sel ? C_RED : (c == 2 ? 0x2B4FE3B0u : C_FIELD));
        if (!sel) ui_round_rect_outline(bx, by, bw[c], kh, 15, 1, c == 2 ? 0x804FE3B0u : 0x22FFFFFFu);
        uint32_t col = sel ? C_DARK : (c == 2 ? C_GREEN : C_TEXT);
        int tw = ui_text_w(F_MED, KB_BOTTOM[c]);
        ui_text(F_MED, bx + (bw[c] - tw) / 2, by + (kh - ui_text_h(F_MED)) / 2 - 1, KB_BOTTOM[c], col);
        bx += bw[c] + gx;
    }

    hint_t hints[] = {
        {BTN_CROSS, BTN_NONE, "Select"},
        {BTN_SQUARE, BTN_NONE, "Delete"},
        {BTN_TRIANGLE, BTN_NONE, "Space"},
        {BTN_CIRCLE, BTN_NONE, "Close"},
    };
    draw_hints(hints, 4);
}

/* ------------------------------------------------------------------ detail screen */

static void draw_option_row(int x, int y, int w, int h, option_t* o, int sel, int idx) {
    if (sel) ui_round_rect_outline(x - 5, y - 5, w + 10, h + 10, 17, 5, 0x22C9F531u);
    ui_round_rect_grad(x, y, w, h, 14, sel ? 0xFF1D2D20u : 0xFF13201A, sel ? 0xFF101C14u : 0xFF0C1510u);
    ui_round_rect_outline(x, y, w, h, 14, sel ? 2 : 1, sel ? C_RED : 0x1FFFFFFFu);

    char num[8];
    snprintf(num, sizeof num, "%02d", idx + 1);
    ui_text(F_MED, x + 18, y + (h - ui_text_h(F_MED)) / 2 - 1, num, sel ? C_RED : C_MUTED);

    int tx = x + 66;
    int pill_w = sel ? 150 : 0;
    int avail = w - (tx - x) - 22 - pill_w;
    if (avail < 120) avail = 120;
    ui_text_clip(F_MED, tx, y + 9, avail, o->label[0] ? o->label : "Download", C_TEXT);

    char sub[280] = "";
    {
        size_t n = 0;
        const char* add = o->fmt[0] ? o->fmt : "";
        if (add[0]) { n += (size_t)snprintf(sub + n, sizeof sub - n, "%s", add); }
        if (o->version[0] && n + 3 < sizeof sub) n += (size_t)snprintf(sub + n, sizeof sub - n, "%sv%s", n ? "  ·  " : "", o->version);
        if (o->region[0] && n + 3 < sizeof sub) n += (size_t)snprintf(sub + n, sizeof sub - n, "%s%s", n ? "  ·  " : "", o->region);
        if (o->tid[0] && n + 3 < sizeof sub) n += (size_t)snprintf(sub + n, sizeof sub - n, "%s%s", n ? "  ·  " : "", o->tid);
        if (o->size[0] && n + 3 < sizeof sub) n += (size_t)snprintf(sub + n, sizeof sub - n, "%s%s", n ? "  ·  " : "", o->size);
    }
    if (sub[0]) ui_text_clip(F_TINY, tx, y + 38, avail, sub, C_TEXT3);

    if (sel) {
        const char* lbl = "DOWNLOAD";
        int pw = ui_text_w(F_TINY, lbl) + 36;
        if (pw < 118) pw = 118;
        int px = x + w - 18 - pw, py = y + (h - 30) / 2;
        ui_round_rect(px, py, pw, 30, 15, C_RED);
        ui_text_center(F_TINY, px + pw / 2, py + (30 - ui_text_h(F_TINY)) / 2 - 1, lbl, C_DARK);
    }
}

static void draw_job_panel(int x, int y, int w, int h) {
    const char* st = app.job_state;
    uint32_t accent = C_TEXT;
    if (!strcmp(st, "browser")) accent = C_BLUE;
    else if (!strcmp(st, "downloading")) accent = C_RED;
    else if (!strcmp(st, "extracting")) accent = C_AMBER;
    else if (!strcmp(st, "installing")) accent = C_GREEN;
    else if (!strcmp(st, "paused")) accent = C_AMBER;
    else if (!strcmp(st, "done")) accent = C_GREEN;
    else if (!strcmp(st, "failed")) accent = 0xFFFF8A8Au;
    else if (!strcmp(st, "cancelled")) accent = C_MUTED;

    ui_round_rect_grad(x, y, w, h, 18, 0xFF15241Bu, 0xFF0C1510u);
    ui_round_rect_outline(x, y, w, h, 18, 1, C_LINE);
    ui_round_rect(x + 16, y + 20, 5, h - 40, 2, accent);

    int tx = x + 46, ty = y + 20;
    int innerw = w - 46 - 32;
    char line[512];

    if (!strcmp(st, "browser")) {
        ui_text(F_TITLE, tx, ty, "Resolving link", C_TEXT);
        ui_text_clip(F_SM, tx, ty + 44, innerw, app.job_msg[0] ? app.job_msg : "Resolving the download link automatically — no input needed.", C_TEXT2);
        ui_text_clip(F_SMALL, tx, ty + 82, innerw, "The signed download link is being fetched now; the download starts by itself.", C_TEXT3);
        if (app.dialog_failed)
            ui_text_clip(F_SMALL, tx, ty + 110, innerw, "The browser window could not open on this console.", C_RED2);
    } else if (!strcmp(st, "downloading")) {
        ui_text(F_TITLE, tx, ty, "Downloading on console", C_TEXT);
        if (app.job_host[0] && strcmp(app.job_host, "pspkg.com")) {
            char vb[80];
            snprintf(vb, sizeof vb, "via %s", app.job_host);
            ui_text(F_SMALL, tx + ui_text_w(F_TITLE, "Downloading on console") + 18, ty + 12, vb, C_RED2);
        }
        int pct = app.job_total > 0 ? (int)(100.0 * app.job_got / app.job_total) : 0;
        char pb[32];
        snprintf(pb, sizeof pb, "%d%%", pct);
        ui_text_right(F_TITLE, x + w - 32, ty, pb, C_RED);
        draw_progress_pill(tx, y + 106, innerw, 12, app.job_total > 0 ? app.job_got / app.job_total : 0, C_RED);
        char a[32], b[32];
        fmt_bytes(app.job_got, a, sizeof a);
        fmt_bytes(app.job_total, b, sizeof b);
        if (app.job_speed > 0) {
            char sp[32], eta[32] = "";
            fmt_bytes(app.job_speed, sp, sizeof sp);
            fmt_eta(app.job_total - app.job_got, app.job_speed, eta, sizeof eta);
            snprintf(line, sizeof line, "%s  ·  %s / %s  ·  %s/s%s%s", app.job_saved[0] ? app.job_saved : "Downloading",
                     a, b, sp, eta[0] ? "  ·  " : "", eta);
        } else {
            snprintf(line, sizeof line, "%s  ·  %s / %s", app.job_saved[0] ? app.job_saved : "Downloading", a, b);
        }
        ui_text_clip(F_SMALL, tx, y + 132, innerw, line, C_TEXT3);
    } else if (!strcmp(st, "extracting")) {
        ui_text(F_TITLE, tx, ty, "Unpacking archive", C_TEXT);
        double got = app.job_got, total = app.job_total;
        if (total > 0 && got >= total) got = total * 0.98;
        int pct = total > 0 ? (int)(100.0 * got / total) : 0;
        char pb[32];
        snprintf(pb, sizeof pb, "%d%%", pct);
        ui_text_right(F_TITLE, x + w - 32, ty, pb, C_TEXT);
        draw_progress_pill(tx, y + 106, innerw, 12, total > 0 ? got / total : 0, C_AMBER);
        char a[32], b[32];
        fmt_bytes(app.job_got, a, sizeof a);
        fmt_bytes(app.job_total, b, sizeof b);
        char eta[32] = "";
        fmt_eta(app.job_total - app.job_got, app.job_speed, eta, sizeof eta);
        snprintf(line, sizeof line, "%s  ·  %s / %s%s%s", app.job_saved[0] ? app.job_saved : "Unpacking", a, b,
                 eta[0] ? "  ·  " : "", eta);
        ui_text_clip(F_SMALL, tx, y + 132, innerw, line, C_TEXT3);
    } else if (!strcmp(st, "installing")) {
        ui_text(F_TITLE, tx, ty, "Installing on the PS5", C_TEXT);
        double frac = app.job_total > 0 ? app.job_got / app.job_total : 0;
        if (frac < 0) frac = 0;
        if (frac > 1) frac = 1;
        int pct = (int)(frac * 100.0 + 0.5);
        char pb[32];
        snprintf(pb, sizeof pb, "%d%%", pct);
        if (app.job_total > 0) ui_text_right(F_TITLE, x + w - 32, ty, pb, C_GREEN);
        if (app.job_total > 0) draw_progress_pill(tx, y + 106, innerw, 12, frac, C_GREEN);
        else draw_progress_indeterminate(tx, y + 106, innerw, 12, C_GREEN);
        char a[32], b[32];
        fmt_bytes(app.job_got, a, sizeof a);
        fmt_bytes(app.job_total, b, sizeof b);
        if (app.job_total > 0)
            snprintf(line, sizeof line, "%s  ·  %s / %s", app.job_saved[0] ? app.job_saved : "Installing", a, b);
        else
            snprintf(line, sizeof line, "%s", app.job_msg[0] ? app.job_msg : "Preparing the install on the PS5...");
        ui_text_clip(F_SMALL, tx, y + 132, innerw, line, C_TEXT3);
    } else if (!strcmp(st, "paused")) {
        ui_text(F_TITLE, tx, ty, "Paused", C_AMBER);
        int pct = app.job_total > 0 ? (int)(100.0 * app.job_got / app.job_total) : 0;
        char pb[32];
        snprintf(pb, sizeof pb, "%d%%", pct);
        ui_text_right(F_TITLE, x + w - 32, ty, pb, C_AMBER);
        draw_progress_pill(tx, y + 106, innerw, 12, app.job_total > 0 ? app.job_got / app.job_total : 0, C_AMBER);
        char a[32], b[32];
        fmt_bytes(app.job_got, a, sizeof a);
        fmt_bytes(app.job_total, b, sizeof b);
        snprintf(line, sizeof line, "%s  ·  %s / %s  ·  Cross to resume  ·  Square to cancel",
                 app.job_saved[0] ? app.job_saved : "Download", a, b);
        ui_text_clip(F_SMALL, tx, y + 132, innerw, line, C_TEXT3);
    } else if (!strcmp(st, "done")) {
        ui_text(F_TITLE, tx, ty, "Installed", C_GREEN);
        ui_text(F_SM, tx, ty + 44, "The game is on your PS5 - look in your Game Library.", C_TEXT2);
        if (app.job_saved[0]) ui_text_clip(F_SMALL, tx, ty + 86, innerw, app.job_saved, C_TEXT3);
        ui_text(F_SMALL, tx, ty + 116, "If it is not in the Game Library yet, give the PS5 a moment to finish.", C_TEXT3);
    } else if (!strcmp(st, "failed")) {
        ui_text(F_TITLE, tx, ty, "Failed", 0xFFFF8A8Au);
        ui_text_wrap(F_SM, tx, ty + 44, innerw, 2, app.job_err[0] ? app.job_err : app.job_msg, C_TEXT2);
        ui_text(F_SMALL, tx, ty + 126, "Press Cross on a download option to try again.", C_AMBER);
    } else if (!strcmp(st, "cancelled")) {
        ui_text(F_TITLE, tx, ty, "Cancelled", C_TEXT2);
        ui_text(F_SM, tx, ty + 44, "Press Cross on a download option to start again.", C_TEXT3);
    } else {
        ui_text(F_SM, tx, ty + 16, app.job_msg[0] ? app.job_msg : "Starting…", C_TEXT3);
    }

    if ((app.job_fmt[0] || app.job_total > 0) && h >= 170) {
        char meta[128];
        char sz[32] = "";
        if (app.job_total > 0) fmt_bytes(app.job_total, sz, sizeof sz);
        if (app.job_fmt[0] && sz[0]) snprintf(meta, sizeof meta, "%s  ·  %s", app.job_fmt, sz);
        else snprintf(meta, sizeof meta, "%s%s", app.job_fmt[0] ? app.job_fmt : "", sz);
        ui_text_clip(F_TINY, tx, y + 152, innerw, meta, app.job_fmt[0] ? C_TEXT2 : C_TEXT3);
    }
}

static int draw_chip(int x, int y, const char* text, uint32_t fg) {
    int tw = ui_text_w(F_SMALL, text);
    int w = tw + 40, h = 34;
    ui_round_rect(x, y, w, h, 10, 0x1CFFFFFFu);
    ui_round_rect_outline(x, y, w, h, 10, 1, 0x26FFFFFFu);
    ui_circle((float)(x + 15), (float)(y + h / 2), 3.2f, C_RED);
    ui_text(F_SMALL, x + 26, y + (h - ui_text_h(F_SMALL)) / 2 - 1, text, fg);
    return w;
}

static void draw_detail(void) {
    detail_t* d = &app.d;
    draw_background();
    draw_ambient_cover(d->media, 0x4C, 0xA8060A08u, 0xEE0E1913u);
    draw_topbar();

    /* poster on the left, framed in lime */
    const int px = CX + 6, py = 150, pw = 430, ph = 616;
    ui_round_rect(px - 14, py + 12, pw + 28, ph + 22, 26, 0x66000000u);
    ui_round_rect_outline(px - 7, py - 7, pw + 14, ph + 14, 22, 2, 0x55C9F531u);
    draw_cover_art(d->media, d->title, px, py, pw, ph, 0);
    if (d->installed) {
        const char* lbl = "INSTALLED";
        int lw = ui_text_w(F_TINY, lbl) + 54;
        int lx = px, ly = py + ph + 24;
        ui_round_rect(lx, ly, lw, 36, 18, 0x264FE3B0u);
        ui_round_rect_outline(lx, ly, lw, 36, 18, 1, 0x884FE3B0u);
        ui_circle((float)(lx + 19), (float)(ly + 18), 4.0f, C_GREEN);
        ui_text(F_TINY, lx + 32, ly + (36 - ui_text_h(F_TINY)) / 2 - 1, lbl, C_GREEN);
    }

    /* right column */
    const int x = 790, w = 1046;
    ui_text(F_TINY, x, 146, "PSPKG  ·  GAME DETAILS", C_RED);
    int ty = 166;
    int th = ui_text_wrap(F_H1, x, ty, w, 2, d->title, C_TEXT);
    int my = ty + th + 10;

    /* meta chips */
    {
        char pd[32];
        pretty_date(d->date, pd, sizeof pd);
        int ccx = x;
        ccx += draw_chip(ccx, my, d->id >= 10000000 ? "PS4" : "PS5", C_RED) + 10;
        if (pd[0]) ccx += draw_chip(ccx, my, pd, C_TEXT2) + 10;
        ccx += draw_chip(ccx, my, d->formats[0] ? d->formats : (d->id >= 10000000 ? "PKG" : "FPKG"), C_TEXT2) + 10;
        if (d->size[0]) ccx += draw_chip(ccx, my, d->size, C_TEXT2) + 10;
        draw_chip(ccx, my, d->source[0] ? d->source : "pspkg.com", C_TEXT2);
    }

    /* kept host sites (if known) */
    int hy = my + 46;
    ui_text(F_TINY, x, hy + 10, "HOSTED ON", C_TEXT3);
    if (d->hosts[0]) {
        int hw = draw_host_chips(d->hosts, x + 108, hy, 0, x + w - 10);
        if (hw <= 0) ui_text(F_SMALL, x + 108, hy + 6, "detected when you press Download", C_MUTED);
    } else {
        ui_text(F_SMALL, x + 108, hy + 6, "detected when you press Download", C_MUTED);
    }

    int div_y = hy + 46;
    ui_rect(x, div_y, w, 1, C_LINE2);
    int oy = div_y + 16;
    ui_text(F_TINY, x, oy, "DOWNLOAD OPTIONS", C_RED);
    {
        char obuf[64];
        snprintf(obuf, sizeof obuf, "%d edition%s", d->nopts, d->nopts == 1 ? "" : "s");
        ui_text_right(F_TINY, x + w, oy, obuf, C_TEXT3);
    }
    int list_y = oy + 28;

    if (d->nopts == 0) {
        int p_h = 84;
        ui_round_rect(x, list_y, w, p_h, 14, C_PANEL);
        ui_round_rect_outline(x, list_y, w, p_h, 14, 1, C_LINE);
        int loading = (app.detail_pending == d->id || app.detail_need == d->id);
        const char* msg = loading ? "Loading the download links…"
                          : d->err[0] ? d->err
                                      : "No console-downloadable links on this game's page.";
        uint32_t mc = (d->err[0] && !loading) ? C_AMBER : C_TEXT2;
        ui_text(F_SM, x + 28, list_y + (p_h - ui_text_h(F_SM)) / 2 - 1, msg, mc);
        if (loading) {
            double t = now_sec();
            for (int i = 0; i < 3; i++) {
                int a = 70 + (int)(185.0 * (0.5 + 0.5 * sin(t * 6.0 - (double)i * 0.8)));
                ui_circle((float)(x + w - 52 + i * 12), (float)(list_y + p_h / 2), 3.2f,
                          ((uint32_t)a << 24) | 0xC9F531u);
            }
        }
    } else {
        const int max_show = 5;
        const int row_h = 64, row_gap = 8;
        int first = 0;
        if (app.opt_sel >= max_show) first = app.opt_sel - max_show + 1;
        for (int r = 0; r < max_show && first + r < d->nopts; r++) {
            draw_option_row(x, list_y + r * (row_h + row_gap), w, row_h, &d->opts[first + r],
                            first + r == app.opt_sel, first + r);
        }
    }

    if (app.job_state[0]) {
        draw_job_panel(x, 814, w, 170);
    } else {
        int rows = d->nopts > 0 ? (d->nopts < 5 ? d->nopts : 5) : 1;
        int by = list_y + rows * 72 + 26;
        if (by < 560) by = 560;
        if (by < 920) {
            ui_text(F_TINY, x, by, "ABOUT THIS GAME", C_TEXT3);
            char info[320] = "";
            size_t n = 0;
            if (d->dev[0]) n += (size_t)snprintf(info + n, sizeof info - n, "%s", d->dev);
            if (d->pub[0] && strcmp(d->pub, d->dev) != 0 && n + 4 < sizeof info)
                n += (size_t)snprintf(info + n, sizeof info - n, "%s%s", n ? "  ·  " : "", d->pub);
            if (d->genres[0] && n + 4 < sizeof info)
                n += (size_t)snprintf(info + n, sizeof info - n, "%s%s", n ? "  ·  " : "", d->genres);
            if (info[0]) ui_text_clip(F_SMALL, x, by + 24, w, info, C_TEXT3);
            if (d->desc[0]) ui_text_wrap(F_SM, x, by + 56, w, 6, d->desc, C_TEXT2);
        }
    }

    if (app.dialog_active) return;

    hint_t hints[6];
    int nh = 0;
    int active_job = job_active_now();
    if (active_job) {
        if (!strcmp(app.job_state, "paused")) hints[nh++] = (hint_t){BTN_CROSS, BTN_NONE, "Resume"};
        else if (!strcmp(app.job_state, "failed")) hints[nh++] = (hint_t){BTN_CROSS, BTN_NONE, "Retry"};
        hints[nh++] = (hint_t){BTN_SQUARE, BTN_NONE, "Cancel job"};
        hints[nh++] = (hint_t){BTN_CIRCLE, BTN_NONE, "Downloads"};
        hints[nh++] = (hint_t){BTN_OPTIONS, BTN_NONE, "Library"};
    } else {
        int loading_opts = (app.detail_pending == d->id || app.detail_need == d->id);
        const char* cross_lbl = (app.start_dl_queued || app.job_post_pending)
                                    ? "Starting…"
                                    : (d->nopts == 0 && !loading_opts ? "Retry" : "Download");
        hints[nh++] = (hint_t){BTN_CROSS, BTN_NONE, cross_lbl};
        if (d->nopts > 0) hints[nh++] = (hint_t){BTN_DPAD, BTN_NONE, "Choose edition"};
        hints[nh++] = (hint_t){BTN_CIRCLE, BTN_NONE, "Back"};
        hints[nh++] = (hint_t){BTN_OPTIONS, BTN_NONE, "Library"};
        hints[nh++] = (hint_t){BTN_SQUARE, BTN_NONE, "Downloads"};
    }
    draw_hints(hints, nh);
}

/* ------------------------------------------------------------------ library screen */

static int scan_dir(const char* dir, egl_entry_t* out, int max) {
    int n = 0;
    DIR* d = opendir(dir);
    if (!d) return 0;
    struct dirent* e;
    while ((e = readdir(d)) && n < max) {
        if (e->d_name[0] == '.') continue;
        char path[600];
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        snprintf(out[n].name, sizeof out[n].name, "%s", e->d_name);
        out[n].size = (long long)st.st_size;
        n++;
    }
    closedir(d);
    for (int i = 1; i < n; i++) {
        egl_entry_t key = out[i];
        int k = i - 1;
        while (k >= 0 && strcasecmp(out[k].name, key.name) > 0) { out[k + 1] = out[k]; k--; }
        out[k + 1] = key;
    }
    return n;
}

static void rescan_egl(void) {
    g_egl_roms_n = scan_dir(EGL_ROMS, g_egl_roms, 120);
    g_egl_upd_n = scan_dir(EGL_UPD, g_egl_upd, 120);
}

static void open_library(void) {
    app.screen = SCR_LIBRARY;
    app.lib_confirm = 0;
    rescan_egl();
    app.lib_last_poll = 0; /* force a fresh /api/library request */
}

static int draw_lib_segment(int x, int y, int h, const char* label, int count, int active) {
    char cnt[24];
    snprintf(cnt, sizeof cnt, "%d", count);
    int tw = ui_text_w(F_MED, label);
    int cw = ui_text_w(F_TINY, cnt) + 20;
    int w = 26 + tw + 12 + cw + 24;
    if (active) {
        ui_round_rect(x - 4, y - 4, w + 8, h + 8, (h + 8) / 2, 0x1FFFFFFFu);
        ui_round_rect(x, y, w, h, h / 2, C_WHITE);
    } else {
        ui_round_rect(x, y, w, h, h / 2, C_FIELD);
        ui_round_rect_outline(x, y, w, h, h / 2, 1, 0x26FFFFFFu);
    }
    ui_text(F_MED, x + 26, y + (h - ui_text_h(F_MED)) / 2 - 1, label, active ? C_DARK : C_TEXT2);
    int px = x + 26 + tw + 12;
    int py = y + (h - 24) / 2;
    ui_round_rect(px, py, cw, 24, 12, active ? C_DARK : 0x26FFFFFFu);
    ui_text_center(F_TINY, px + cw / 2, py + (24 - ui_text_h(F_TINY)) / 2 - 1, cnt, active ? C_WHITE : C_TEXT2);
    return w;
}

/* Delete confirmation for the Library tab: Cross deletes, Circle keeps it. */
static void draw_library_confirm(void) {
    ui_rect(0, 0, 1920, 1080, 0xD8060A08u);
    const int pw = 1000, ph = 430;
    const int px = (1920 - pw) / 2, py = 300;
    ui_round_rect_grad(px, py, pw, ph, 28, 0xFF1E1E23u, 0xFF0F0F12u);
    ui_round_rect_outline(px, py, pw, ph, 28, 1, 0x38FFFFFFu);
    const int ix = px + 56, iw = pw - 112;
    int deleting = app.lib_confirm == 2;
    ui_text(F_TINY, ix, py + 38, "LIBRARY  ·  DELETE FILE", C_RED2);
    ui_text(F_H1, ix, py + 60, deleting ? "Deleting…" : "Delete this file?", C_TEXT);

    ui_round_rect(ix, py + 146, iw, 88, 16, 0x14FFFFFFu);
    ui_round_rect_outline(ix, py + 146, iw, 88, 16, 1, 0x22FFFFFFu);
    ui_text_clip(F_MED, ix + 24, py + 146 + (88 - ui_text_h(F_MED)) / 2 - 1, iw - 48, app.lib_del_name, C_TEXT);

    char sub[300];
    const char* dir = !strcmp(app.lib_del_dir, "updates") ? "updates" : "roms";
    snprintf(sub, sizeof sub,
             "It will be removed from /data/pspkgstore/downloads. This cannot be undone.");
    (void)dir;
    ui_text_wrap(F_SM, ix, py + 252, iw, 2, sub, C_TEXT3);

    if (!deleting) {
        const char* lbl = "Delete file";
        int bw = ui_text_w(F_MED, lbl) + 76;
        if (bw < 280) bw = 280;
        const int bh = 56;
        int bx = px + pw - 56 - bw, by = py + ph - 92;
        ui_round_rect(bx, by, bw, bh, 28, C_WHITE);
        draw_glyph(BTN_CROSS, (float)(bx + 20), (float)(by + bh / 2), 30.0f);
        ui_text(F_MED, bx + 58, by + (bh - ui_text_h(F_MED)) / 2 - 1, lbl, C_DARK);
    } else {
        double t = now_sec();
        for (int i = 0; i < 3; i++) {
            int a = 70 + (int)(185.0 * (0.5 + 0.5 * sin(t * 6.0 - (double)i * 0.8)));
            ui_circle((float)(px + pw - 84 + i * 14), (float)(py + ph - 64), 4.0f,
                      ((uint32_t)a << 24) | 0xFFFFFFu);
        }
    }

    hint_t hints[2];
    int nh = 0;
    if (!deleting) {
        hints[nh++] = (hint_t){BTN_CROSS, BTN_NONE, "Delete file"};
        hints[nh++] = (hint_t){BTN_CIRCLE, BTN_NONE, "Keep it"};
    } else {
        hints[nh++] = (hint_t){BTN_DPAD, BTN_NONE, "Please wait"};
    }
    draw_hints(hints, nh);
}

static void draw_library(void) {
    draw_background();
    draw_topbar();
    ui_text(F_TINY, CX, 38, "ON DISK", C_RED);
    ui_text(F_HERO, CX, 52, "Library", C_TEXT);
    ui_text(F_SM, CX + 2, 130, "Files in /data/pspkgstore/downloads  ·  installs run automatically after a download",
            C_TEXT3);
    if (app.upd_apply_sent) {
        char up[220];
        snprintf(up, sizeof up, "Auto-update  ·  installing %s  ·  the app will restart",
                 app.upd_version[0] ? app.upd_version : "update");
        ui_text(F_SM, CX + 2, 160, up, C_GREEN);
    } else if (!strcmp(app.upd_state, "ready") || !strcmp(app.upd_state, "downloading") ||
               !strcmp(app.upd_state, "extracting") || !strcmp(app.upd_state, "checking") ||
               !strcmp(app.upd_state, "available")) {
        char up[220];
        if (app.upd_version[0])
            snprintf(up, sizeof up, "Auto-update  ·  %s  ·  %s", app.upd_msg[0] ? app.upd_msg : app.upd_state,
                     app.upd_version);
        else
            snprintf(up, sizeof up, "Auto-update  ·  %s", app.upd_msg[0] ? app.upd_msg : app.upd_state);
        ui_text(F_SM, CX + 2, 160, up, C_AMBER);
    }

    if (app.free_known && app.free_bytes > 0) {
        char tmp[32], fb[64];
        fmt_bytes(app.free_bytes, tmp, sizeof tmp);
        snprintf(fb, sizeof fb, "%s free", tmp);
        int w = ui_text_w(F_SM, fb) + 66;
        int x = CR - w, y = 58;
        ui_round_rect(x, y, w, 54, 14, C_PANEL);
        ui_round_rect_outline(x, y, w, 54, 14, 1, C_LINE);
        ui_circle((float)(x + 24), (float)(y + 27), 4.0f, C_RED);
        ui_text(F_SM, x + 40, y + (54 - ui_text_h(F_SM)) / 2 - 1, fb, C_TEXT);
        if (app.total_bytes > 0) {
            double used = (app.total_bytes - app.free_bytes) / app.total_bytes;
            if (used < 0) used = 0;
            if (used > 1) used = 1;
            int bw = w - 16;
            uint32_t ucol = used > 0.90 ? 0xFFFF6E6Eu : used > 0.75 ? C_AMBER : C_RED;
            ui_round_rect(x + 8, y + 66, bw, 8, 4, 0x24FFFFFFu);
            int fw = (int)((double)bw * used + 0.5);
            if (fw > 0) ui_round_rect(x + 8, y + 66, fw, 8, 4, ucol);
            char ub[64];
            snprintf(ub, sizeof ub, "%.0f%% of storage used", used * 100.0);
            ui_text_right(F_TINY, CR, y + 80, ub, C_TEXT3);
        }
    }

    /* one list: the files left in /data/pspkgstore/downloads */
    int sec = 0;
    egl_entry_t* list = g_egl_roms;
    int n = g_egl_roms_n;

    const int sy = 208, sh = 46;
    int sx = CX;
    draw_lib_segment(sx, sy, sh, "Files", g_egl_roms_n, 1);

    int trow = sy + (sh - ui_text_h(F_SM)) / 2 - 1;
    if (app.lib_note[0] && (unsigned int)(SDL_GetTicks() - app.lib_note_ms) < 5000u) {
        ui_text_right_clip(F_SM, CR, trow, 760, app.lib_note, app.lib_note_err ? C_AMBER : C_GREEN);
    } else {
        double total = 0;
        for (int i = 0; i < n; i++) total += (double)list[i].size;
        char tb[32];
        fmt_bytes(total, tb, sizeof tb);
        char line[96];
        snprintf(line, sizeof line, "%d file%s  ·  %s", n, n == 1 ? "" : "s", tb);
        ui_text_right(F_SM, CR, trow, line, C_TEXT3);
    }

    const int px = CX, py = 272, pw = CW, ph = 700;
    ui_round_rect_grad(px, py, pw, ph, 18, 0xFF13201Au, 0xFF0C1510u);
    ui_round_rect_outline(px, py, pw, ph, 18, 1, C_LINE);

    if (n == 0) {
        ui_circle((float)(px + pw / 2), (float)(py + ph / 2 - 60), 28.0f, 0x14C9F531u);
        ui_ring((float)(px + pw / 2), (float)(py + ph / 2 - 60), 28.0f, 2.0f, 0x66C9F531u);
        ui_text_center(F_TITLE, px + pw / 2, py + ph / 2 - 8, "No leftover files", C_TEXT);
        ui_text_center(F_SM, px + pw / 2, py + ph / 2 + 36,
                       "Installed games are removed from the downloads folder - they live in your PS5 Game Library.",
                       C_TEXT3);
    } else {
        int sel = app.lib_sel[sec];
        if (sel < 0) sel = 0;
        if (sel >= n) sel = n - 1;
        app.lib_sel[sec] = sel;
        int top = app.lib_top[sec];
        if (sel < top) top = sel;
        if (sel >= top + LIB_VIS_ROWS) top = sel - LIB_VIS_ROWS + 1;
        int max_top = n - LIB_VIS_ROWS;
        if (max_top < 0) max_top = 0;
        if (top > max_top) top = max_top;
        if (top < 0) top = 0;
        app.lib_top[sec] = top;

        const int rx = px + 14, rw = pw - 28, rh = 70, gap = 8;
        const int y0 = py + 12;
        for (int r = 0; r < LIB_VIS_ROWS; r++) {
            int i = top + r;
            if (i >= n) break;
            egl_entry_t* e = &list[i];
            int is_sel = (i == sel);
            int y = y0 + r * (rh + gap);
            if (is_sel) ui_round_rect_outline(rx - 4, y - 4, rw + 8, rh + 8, 16, 4, 0x22C9F531u);
            ui_round_rect_grad(rx, y, rw, rh, 14, is_sel ? 0xFF1D2D20u : 0xFF14211Au, is_sel ? 0xFF101C14u : 0xFF0E1813u);
            ui_round_rect_outline(rx, y, rw, rh, 14, is_sel ? 2 : 1, is_sel ? C_RED : 0x1AFFFFFFu);
            ui_round_rect(rx + 14, y + 14, 4, rh - 28, 2, is_sel ? C_RED : C_MUTED);

            char sz[32];
            fmt_bytes((double)e->size, sz, sizeof sz);
            int sw = ui_text_w(F_MED, sz);
            ui_text_right(F_MED, rx + rw - 24, y + (rh - ui_text_h(F_MED)) / 2 - 1, sz, is_sel ? C_RED2 : C_TEXT2);
            int name_w = rw - 40 - 24 - sw - 30;
            if (name_w < 120) name_w = 120;
            ui_text_clip(F_BODY, rx + 32, y + (rh - ui_text_h(F_BODY)) / 2 - 1, name_w, e->name, C_TEXT);
        }

        if (n > LIB_VIS_ROWS) {
            const int tx = CR - 4, tw = 4, ty0 = py + 16, th = ph - 32;
            ui_round_rect(tx, ty0, tw, th, 2, 0x1CFFFFFFu);
            int thumb_h = (int)((double)th * (double)LIB_VIS_ROWS / (double)n);
            if (thumb_h < 40) thumb_h = 40;
            if (thumb_h > th) thumb_h = th;
            int my = ty0 + (int)((double)(th - thumb_h) * (double)top / (double)max_top);
            ui_round_rect(tx - 2, my, tw + 4, thumb_h, 3, C_RED);
        }
    }

    if (app.lib_confirm) {
        draw_library_confirm();
        return;
    }

    hint_t hints[8];
    int nh = 0;
    hints[nh++] = (hint_t){BTN_CROSS, BTN_NONE, "Delete file"};
    if (n > 0) hints[nh++] = (hint_t){BTN_DPAD, BTN_NONE, "Select"};
    if (n > LIB_VIS_ROWS) hints[nh++] = (hint_t){BTN_L2, BTN_R2, "Page"};
    hints[nh++] = (hint_t){BTN_CIRCLE, BTN_NONE, "Back"};
    hints[nh++] = (hint_t){BTN_SQUARE, BTN_NONE, "Downloads"};
    hints[nh++] = (hint_t){BTN_OPTIONS, BTN_NONE, "Store"};
    draw_hints(hints, nh);
}

/* ------------------------------------------------------------------ update prompt */

static void draw_update_prompt(void) {
    ui_rect(0, 0, 1920, 1080, 0xD8060A08u);
    const int px = 300, py = 118, pw = 1320, ph = 840;
    ui_round_rect_grad(px, py, pw, ph, 28, 0xFF1E1E23u, 0xFF0F0F12u);
    ui_round_rect_outline(px, py, pw, ph, 28, 1, 0x38FFFFFFu);
    const int ix = px + 64, iw = pw - 128;

    ui_text(F_TINY, ix, py + 40, "SOFTWARE UPDATE", C_RED2);
    char vtag[96];
    snprintf(vtag, sizeof vtag, "%s",
             app.upd_prompt_version[0] ? app.upd_prompt_version : app.upd_version);
    if (!vtag[0]) snprintf(vtag, sizeof vtag, "new version");
    {
        int vw = ui_text_w(F_MED, vtag) + 44;
        int vx = px + pw - 64 - vw, vy = py + 56;
        ui_round_rect(vx, vy, vw, 44, 22, 0x1FFFFFFFu);
        ui_round_rect_outline(vx, vy, vw, 44, 22, 1, 0x38FFFFFFu);
        ui_text(F_MED, vx + 22, vy + (44 - ui_text_h(F_MED)) / 2 - 1, vtag, C_TEXT);
    }

    int ready = !strcmp(app.upd_state, "ready");

    if (app.upd_prompt_mode == 0) {
        const char* title = ready ? "Update ready to install" : "Update available";
        if (app.upd_action_err[0] && !ready) title = "Update failed";
        ui_text(F_H1, ix, py + 64, title, C_TEXT);

        char sub[240];
        if (ready)
            snprintf(sub, sizeof sub, "You are on v%s  ·  %s is downloaded and waiting to be installed",
                     APP_VERSION, vtag);
        else
            snprintf(sub, sizeof sub, "You are on v%s  ·  %s is available from GitHub", APP_VERSION, vtag);
        ui_text_clip(F_SM, ix, py + 134, iw, sub, C_TEXT3);
        ui_rect(ix, py + 176, iw, 1, C_LINE2);

        ui_text(F_TINY, ix, py + 196, "WHAT CHANGED", C_TEXT3);
        const int ny = py + 232, line_h = 34;
        int maxs = app.upd_nlines - UPD_VIS_LINES;
        if (maxs < 0) maxs = 0;
        int top = app.upd_notes_scroll;
        if (top > maxs) top = maxs;
        if (top < 0) top = 0;
        if (app.upd_nlines == 0) {
            ui_text(F_SM, ix, ny, "No release notes were published for this update.", C_TEXT3);
        } else {
            for (int i = 0; i < UPD_VIS_LINES && top + i < app.upd_nlines; i++) {
                const char* ln = app.upd_lines[top + i];
                if (!ln || !ln[0]) continue;
                int head = app.upd_line_head[top + i] ? 1 : 0;
                ui_text_clip(head ? F_MED : F_SM, ix, ny + i * line_h, iw - 26, ln,
                             head ? C_TEXT : C_TEXT2);
            }
            if (maxs > 0) {
                const int sbx = px + pw - 44;
                ui_round_rect(sbx, ny, 6, UPD_VIS_LINES * line_h, 3, 0x1AFFFFFFu);
                int thumb = (UPD_VIS_LINES * line_h) * UPD_VIS_LINES / app.upd_nlines;
                if (thumb < 34) thumb = 34;
                int ty = ny + ((UPD_VIS_LINES * line_h) - thumb) * top / maxs;
                ui_round_rect(sbx, ty, 6, thumb, 3, 0xB8FFFFFFu);
            }
        }
        if (app.upd_action_err[0])
            ui_text_clip(F_SM, ix, py + ph - 146, iw, app.upd_action_err, C_AMBER);
        if (maxs > 0)
            ui_text(F_SMALL, ix, py + ph - 62, "D-pad Up / Down scrolls the release notes", C_TEXT3);
        else if (ready)
            ui_text(F_SMALL, ix, py + ph - 62, "The console will restart into the new version", C_TEXT3);

        /* prominent in-panel install button */
        {
            const char* lbl = ready ? "Install update" : "Download & install";
            int bw = ui_text_w(F_MED, lbl) + 72;
            if (bw < 260) bw = 260;
            const int bh = 56;
            int bx = px + pw - 64 - bw, by = py + ph - 106;
            ui_round_rect(bx, by, bw, bh, 28, C_WHITE);
            draw_glyph(BTN_CROSS, (float)(bx + 20), (float)(by + bh / 2), 30.0f);
            ui_text(F_MED, bx + 58, by + (bh - ui_text_h(F_MED)) / 2 - 1, lbl, C_DARK);
        }

        hint_t hints[4];
        int nh = 0;
        hints[nh++] = (hint_t){BTN_CROSS, BTN_NONE, ready ? "Install update" : "Download & install"};
        hints[nh++] = (hint_t){BTN_CIRCLE, BTN_NONE, "Later"};
        if (maxs > 0) hints[nh++] = (hint_t){BTN_DPAD, BTN_NONE, "Scroll"};
        draw_hints(hints, nh);
        return;
    }

    /* ---- mode 1: installing ---- */
    const char* state = app.upd_state;
    const char* title = "Preparing update";
    if (app.upd_apply_sent) title = "Installing update";
    else if (!strcmp(state, "downloading")) title = "Downloading update";
    else if (!strcmp(state, "extracting")) title = "Unpacking update";
    else if (ready) title = "Installing update";
    ui_text(F_H1, ix, py + 64, title, C_TEXT);

    char sub[260];
    unsigned int apply_age = (app.upd_apply_sent && app.upd_apply_at)
                                 ? (unsigned int)(SDL_GetTicks() - app.upd_apply_at) : 0;
    if (app.upd_apply_sent && apply_age > 15000u)
        snprintf(sub, sizeof sub, "Update files are installed  ·  if pspkg didn't restart, close it and open it again");
    else if (app.upd_apply_sent)
        snprintf(sub, sizeof sub, "%s is installing  ·  pspkg will restart in a moment", vtag);
    else if (ready)
        snprintf(sub, sizeof sub, "%s is downloaded  ·  waiting for active downloads to finish, then installing", vtag);
    else if (!strcmp(state, "extracting"))
        snprintf(sub, sizeof sub, "Unpacking %s  ·  the app will restart automatically", vtag);
    else if (!strcmp(state, "downloading"))
        snprintf(sub, sizeof sub, "Fetching %s from GitHub  ·  the app will restart automatically", vtag);
    else if (!strcmp(state, "error"))
        snprintf(sub, sizeof sub, "%s could not be installed", vtag);
    else
        snprintf(sub, sizeof sub, "Starting the %s download…", vtag);
    ui_text_clip(F_SM, ix, py + 134, iw, sub, C_TEXT3);
    ui_rect(ix, py + 176, iw, 1, C_LINE2);

    const int bx = ix, bw = iw, by = py + 300;
    if (!strcmp(state, "error")) {
        ui_text_wrap(F_SM, bx, by, bw, 4,
                     app.upd_action_err[0] ? app.upd_action_err
                                           : (app.upd_msg[0] ? app.upd_msg : "The update could not be completed."),
                     C_AMBER);
    } else {
        double frac = 0.0;
        uint32_t col = C_WHITE;
        int pct = -1;
        if (app.upd_apply_sent || ready) {
            frac = 1.0;
            col = C_GREEN;
            pct = 100;
        } else if (!strcmp(state, "downloading")) {
            if (app.upd_total > 0) frac = app.upd_got / app.upd_total;
            if (frac < 0) frac = 0;
            if (frac > 1) frac = 1;
            pct = (int)(frac * 100.0 + 0.5);
        } else if (!strcmp(state, "extracting")) {
            frac = 0.2 + 0.6 * (0.5 + 0.5 * sin(now_sec() * 2.4));
            col = C_AMBER;
        }
        draw_progress_pill(bx, by, bw, 16, frac, col);
        char line[160];
        if (!strcmp(state, "downloading") && app.upd_total > 0) {
            char a[32], b[32];
            fmt_bytes(app.upd_got, a, sizeof a);
            fmt_bytes(app.upd_total, b, sizeof b);
            snprintf(line, sizeof line, "%s / %s  ·  %d%%", a, b, pct);
        } else if (app.upd_apply_sent) {
            snprintf(line, sizeof line, "%s", apply_age > 15000u ? "Close and reopen pspkg to finish"
                                                                  : "Launching the updater…");
        } else if (ready) {
            snprintf(line, sizeof line, "Ready to install — waiting for downloads to finish");
        } else if (!strcmp(state, "extracting")) {
            snprintf(line, sizeof line, "Unpacking the update package…");
        } else if (!strcmp(state, "downloading")) {
            snprintf(line, sizeof line, "%d%%", pct < 0 ? 0 : pct);
        } else {
            snprintf(line, sizeof line, "Starting download…");
        }
        ui_text(F_SM, bx, by + 36, line, C_TEXT2);
    }

    hint_t hints[2];
    int nh = 0;
    if (!strcmp(state, "error")) hints[nh++] = (hint_t){BTN_CROSS, BTN_NONE, "Back"};
    if (!app.upd_apply_sent && !ready) hints[nh++] = (hint_t){BTN_CIRCLE, BTN_NONE, "Hide"};
    draw_hints(hints, nh);
}

/* ------------------------------------------------------------------ downloads screen */

static uint32_t dl_state_color(const char* st) {
    if (!strcmp(st, "downloading")) return C_WHITE;
    if (!strcmp(st, "extracting")) return C_AMBER;
    if (!strcmp(st, "installing")) return C_GREEN;
    if (!strcmp(st, "paused")) return C_AMBER;
    if (!strcmp(st, "done")) return C_GREEN;
    if (!strcmp(st, "failed")) return C_RED2;
    if (!strcmp(st, "cancelled")) return C_MUTED;
    if (!strcmp(st, "browser")) return C_BLUE;
    return C_TEXT2;
}

static const char* dl_state_label(const char* st) {
    if (!strcmp(st, "browser")) return "Resolving link";
    if (!strcmp(st, "downloading")) return "Downloading";
    if (!strcmp(st, "extracting")) return "Unpacking";
    if (!strcmp(st, "installing")) return "Installing";
    if (!strcmp(st, "paused")) return "Paused";
    if (!strcmp(st, "done")) return "Installed";
    if (!strcmp(st, "failed")) return "Failed";
    if (!strcmp(st, "cancelled")) return "Cancelled";
    return "Queued";
}

static void draw_downloads(void) {
    draw_background();
    draw_topbar();
    ui_text(F_TINY, CX, 38, "TRANSFERS", C_RED);
    ui_text(F_HERO, CX, 52, "Downloads", C_TEXT);
    char sub[220];
    if (app.ndl_active > 0)
        snprintf(sub, sizeof sub, "%d active  ·  %d in this session  ·  resolved and installed straight on the console",
                 app.ndl_active, app.ndl);
    else
        snprintf(sub, sizeof sub, "%d in this session  ·  resolved and installed straight on the console", app.ndl);
    ui_text_clip(F_SM, CX + 2, 130, CW - 520, sub, C_TEXT3);
    if (app.ndl > 0) {
        int nact = 0, npause = 0, ndone = 0, nfail = 0;
        for (int i = 0; i < app.ndl; i++) {
            const char* st = app.dl[i].state;
            if (!strcmp(st, "done")) ndone++;
            else if (!strcmp(st, "failed")) nfail++;
            else if (!strcmp(st, "cancelled")) continue;
            else if (!strcmp(st, "paused")) npause++;
            else nact++;
        }
        char sm[160];
        snprintf(sm, sizeof sm, "%d active  ·  %d paused  ·  %d done  ·  %d failed", nact, npause, ndone, nfail);
        ui_text_right(F_SM, CR, 100, sm, C_TEXT3);
    }

    if (app.ndl == 0) {
        const int x = CX, y = 252, w = CW, h = 660;
        ui_round_rect_grad(x, y, w, h, 20, 0xFF13201Au, 0xFF0C1510u);
        ui_round_rect_outline(x, y, w, h, 20, 1, C_LINE);
        ui_circle((float)(x + w / 2), (float)(y + h / 2 - 70), 28.0f, 0x14C9F531u);
        ui_ring((float)(x + w / 2), (float)(y + h / 2 - 70), 28.0f, 2.0f, 0x66C9F531u);
        ui_text_center(F_TITLE, x + w / 2, y + h / 2 - 16, "No downloads yet", C_TEXT);
        ui_text_center(F_SM, x + w / 2, y + h / 2 + 30, "Open a game in the Store, pick an edition and press Cross.", C_TEXT3);
    } else {
        const int x = CX, w = CW, row_h = 96, gap = 10, y0 = 198;
        const int max_rows = 7;
        int sel = 0;
        for (int i = 0; i < app.ndl; i++) {
            if (app.dl[i].id == app.dl_sel_id) { sel = i; break; }
        }
        if (sel >= app.ndl) sel = app.ndl - 1;
        if (sel < 0) sel = 0;
        if (app.dl_sel_id != app.dl[sel].id) app.dl_sel_id = app.dl[sel].id;
        int first = 0;
        if (sel >= max_rows) first = sel - max_rows + 1;
        int n = max_rows;
        if (first + n > app.ndl) n = app.ndl - first;
        for (int r = 0; r < n; r++) {
            int i = first + r;
            dl_item_t* d = &app.dl[i];
            int is_sel = (i == sel);
            int y = y0 + r * (row_h + gap);
            uint32_t accent = dl_state_color(d->state);
            if (is_sel) ui_round_rect_outline(x - 4, y - 4, w + 8, row_h + 8, 17, 4, 0x22C9F531u);
            ui_round_rect_grad(x, y, w, row_h, 15, is_sel ? 0xFF1D2D20u : 0xFF14211Au,
                               is_sel ? 0xFF101C14u : 0xFF0E1813u);
            ui_round_rect_outline(x, y, w, row_h, 15, is_sel ? 2 : 1, is_sel ? C_RED : 0x1AFFFFFFu);
            ui_round_rect(x + 16, y + 16, 5, row_h - 32, 2, accent);

            const char* klabel = "GAME";
            uint32_t kcol = C_RED;
            if (!strcmp(d->kind, "update")) { klabel = "UPDATE"; kcol = C_AMBER; }
            else if (!strcmp(d->kind, "dlc")) { klabel = "DLC"; kcol = C_GREEN; }
            int tx = x + 38, ty = y + 14;
            int kw = ui_text_w(F_TINY, klabel) + 20;
            ui_round_rect(tx, ty + 4, kw, 26, 8, (kcol & 0x00FFFFFFu) | 0x26000000u);
            ui_round_rect_outline(tx, ty + 4, kw, 26, 8, 1, (kcol & 0x00FFFFFFu) | 0x80000000u);
            ui_text(F_TINY, tx + (kw - ui_text_w(F_TINY, klabel)) / 2, ty + 4 + (26 - ui_text_h(F_TINY)) / 2 - 1, klabel, kcol);

            char title[200];
            if (d->title[0]) snprintf(title, sizeof title, "%s", d->title);
            else if (d->saved[0]) snprintf(title, sizeof title, "%s", d->saved);
            else snprintf(title, sizeof title, "Download #%d", d->id);

            double frac = d->total > 0 ? d->got / d->total : 0;
            if (frac < 0) frac = 0;
            if (frac > 1) frac = 1;
            int pct = (int)(frac * 100.0 + 0.5);
            char right[96];
            if (!strcmp(d->state, "downloading") || !strcmp(d->state, "extracting") || !strcmp(d->state, "paused") ||
                (!strcmp(d->state, "installing") && d->total > 0))
                snprintf(right, sizeof right, "%d%%", pct);
            else if (!strcmp(d->state, "done")) snprintf(right, sizeof right, "Installed");
            else snprintf(right, sizeof right, "%s", dl_state_label(d->state));
            int rw = ui_text_w(F_MED, right);
            ui_text_right(F_MED, x + w - 30, ty + 2, right, accent);

            int avail = (x + w - 30 - rw - 26) - (tx + kw + 14);
            if (avail < 60) avail = 60;
            ui_text_clip(F_TITLE, tx + kw + 14, ty, avail, title, C_TEXT);

            int bx = x + 38, bw = w - 74, by = y + 60;
            if (!strcmp(d->state, "downloading") || !strcmp(d->state, "extracting") ||
                (!strcmp(d->state, "installing") && d->total > 0)) {
                uint32_t pc = !strcmp(d->state, "extracting") ? C_AMBER : (!strcmp(d->state, "installing") ? C_GREEN : C_RED);
                draw_progress_pill(bx, by, bw, 8, frac, pc);
            } else if (!strcmp(d->state, "installing")) {
                draw_progress_indeterminate(bx, by, bw, 8, C_GREEN);
            } else if (!strcmp(d->state, "paused")) {
                ui_round_rect(bx, by, bw, 8, 4, 0x24FFFFFFu);
                int fw = (int)((double)bw * frac + 0.5);
                if (fw > 0) ui_round_rect(bx, by, fw, 8, 4, C_AMBER);
            } else if (!strcmp(d->state, "done")) {
                draw_progress_pill(bx, by, bw, 8, 1.0, C_GREEN);
            } else {
                ui_round_rect(bx, by, bw, 8, 4, 0x1AFFFFFFu);
                if (strcmp(d->state, "failed") && strcmp(d->state, "cancelled")) {
                    double t = fmod(now_sec() * 0.35 + (double)i * 0.13, 1.0);
                    int sw = 160;
                    int sx = bx + (int)((double)(bw - sw) * t);
                    ui_round_rect(sx, by, sw, 8, 4, 0x66C9F531u);
                }
            }

            char line[1200];
            line[0] = 0;
            const char* dfmt = d->fmt[0] ? d->fmt : "FPKG";
            char szb[32] = "";
            if (d->total > 0) fmt_bytes(d->total, szb, sizeof szb);
            const char* via = (d->host[0] && strcmp(d->host, "pspkg.com")) ? d->host : "";
            if (!strcmp(d->state, "downloading")) {
                char a[32], b[32], eta[32] = "";
                fmt_bytes(d->got, a, sizeof a);
                fmt_bytes(d->total, b, sizeof b);
                fmt_eta(d->total - d->got, d->speed, eta, sizeof eta);
                if (d->total > 0 && d->speed > 0) {
                    char sp[32];
                    fmt_bytes(d->speed, sp, sizeof sp);
                    snprintf(line, sizeof line, "%s  ·  %s  ·  %s / %s  ·  %s/s%s%s%s%s", dfmt,
                             d->saved[0] ? d->saved : "Downloading", a, b, sp, eta[0] ? "  ·  " : "", eta,
                             via[0] ? "  ·  via " : "", via);
                } else {
                    snprintf(line, sizeof line, "%s  ·  %s  ·  %s / %s%s%s", dfmt,
                             d->saved[0] ? d->saved : "Downloading", a, b, via[0] ? "  ·  via " : "", via);
                }
            } else if (!strcmp(d->state, "extracting")) {
                char a[32], b[32], eta[32] = "";
                fmt_bytes(d->got, a, sizeof a);
                fmt_bytes(d->total, b, sizeof b);
                fmt_eta(d->total - d->got, d->speed, eta, sizeof eta);
                snprintf(line, sizeof line, "%s  ·  Unpacking %s  ·  %s / %s%s%s", dfmt,
                         d->saved[0] ? d->saved : "archive", a, b, eta[0] ? "  ·  " : "", eta);
            } else if (!strcmp(d->state, "installing")) {
                if (d->total > 0) {
                    char a[32], b[32];
                    fmt_bytes(d->got, a, sizeof a);
                    fmt_bytes(d->total, b, sizeof b);
                    snprintf(line, sizeof line, "%s  ·  Installing on the PS5  ·  %s / %s", dfmt, a, b);
                } else {
                    snprintf(line, sizeof line, "%s  ·  %s", dfmt,
                             d->message[0] ? d->message : "Preparing the install on the PS5...");
                }
            } else if (!strcmp(d->state, "paused")) {
                char a[32], b[32];
                fmt_bytes(d->got, a, sizeof a);
                fmt_bytes(d->total, b, sizeof b);
                snprintf(line, sizeof line, "%s  ·  Paused  ·  %s / %s%s%s  ·  Cross to resume  ·  Square to cancel", dfmt, a, b,
                         via[0] ? "  ·  via " : "", via);
            } else if (!strcmp(d->state, "done")) {
                snprintf(line, sizeof line, "%s%s%s  ·  %s  ·  installed on the PS5 - look in your Game Library", dfmt,
                         szb[0] ? "  ·  " : "", szb, d->saved[0] ? d->saved : "Saved");
            } else if (!strcmp(d->state, "failed")) {
                snprintf(line, sizeof line, "%s%s%s  ·  %s", dfmt, szb[0] ? "  ·  " : "", szb,
                         d->error[0] ? d->error : (d->message[0] ? d->message : "Download failed"));
            } else if (!strcmp(d->state, "cancelled")) {
                snprintf(line, sizeof line, "%s%s%s  ·  Cancelled", dfmt, szb[0] ? "  ·  " : "", szb);
            } else {
                snprintf(line, sizeof line, "%s%s%s  ·  %s%s%s", dfmt, szb[0] ? "  ·  " : "", szb,
                         d->message[0] ? d->message : dl_state_label(d->state), via[0] ? "  ·  via " : "", via);
            }
            uint32_t lcol = !strcmp(d->state, "failed") ? 0xFFFF9A9Au : C_TEXT3;
            if (line[0]) ui_text_clip(F_SMALL, bx, y + 72, bw, line, lcol);
        }
        if (app.ndl > n || first > 0) {
            char more[96];
            snprintf(more, sizeof more, "%d more  ·  D-pad to scroll the list", app.ndl - n);
            ui_text(F_SMALL, x + 8, y0 + n * (row_h + gap) + 2, more, C_TEXT3);
        }
    }

    hint_t hints[6];
    int nh = 0;
    hints[nh++] = (hint_t){BTN_CIRCLE, BTN_NONE, "Back"};
    if (app.ndl > 0) {
        int sel = 0;
        for (int i = 0; i < app.ndl; i++)
            if (app.dl[i].id == app.dl_sel_id) { sel = i; break; }
        const char* st = app.dl[sel].state;
        if (!strcmp(st, "downloading") || !strcmp(st, "browser"))
            hints[nh++] = (hint_t){BTN_CROSS, BTN_NONE, "Pause"};
        else if (!strcmp(st, "paused"))
            hints[nh++] = (hint_t){BTN_CROSS, BTN_NONE, "Resume"};
        else if (!strcmp(st, "failed") && app.dl[sel].saved[0])
            hints[nh++] = (hint_t){BTN_CROSS, BTN_NONE, "Install again"};
        if (strcmp(st, "done") && strcmp(st, "failed") && strcmp(st, "cancelled"))
            hints[nh++] = (hint_t){BTN_TRIANGLE, BTN_NONE, "Cancel"};
        if (app.ndl > 1) hints[nh++] = (hint_t){BTN_DPAD, BTN_NONE, "Select"};
    }
    hints[nh++] = (hint_t){BTN_OPTIONS, BTN_NONE, "Library"};
    draw_hints(hints, nh);
}

/* ------------------------------------------------------------------ library / dialog / input logic */

static void start_job_for_selected_option(void) {
    if (g_job) return;
    if (app.job_state[0] && !job_terminal(app.job_state) && !app.autotest_mode) return;
    if (app.autotest_mode) return;
    if (app.opt_sel < 0 || app.opt_sel >= app.d.nopts) return;
    app.job_id = 0;
    app.job_poll_fails = 0;
    app.job_state[0] = 0;
    app.job_err[0] = 0;
    app.job_msg[0] = 0;
    app.job_saved[0] = 0;
    app.job_fmt[0] = 0;
    app.job_link[0] = 0;
    app.job_browser[0] = 0;
    app.dialog_active = 0;
    app.dialog_running = 0;
    app.dialog_close_requested = 0;
    app.dialog_close_attempts = 0;
    app.job_dialog_attempted = 0;
    app.dialog_cancel_sent = 0;
    app.dialog_failed = 0;
    send_start_download();
}

static void handle_catalog_input(void) {
    if (!app.online) {
        if (g_hits[PB_A] && !g_status_job) request_status();
        if (g_hits[PB_START]) { open_library(); }
        if (g_hits[PB_X]) { app.screen = SCR_DOWNLOADS; app.dl_last_poll = 0; }
        return;
    }
    if (g_hits[PB_L3]) { search_open_overlay(); return; }
    if (g_hits[PB_R3]) { request_catalog_refresh(); return; }
    int n = app.n;
    if (n > 0) {
        if (g_hits[PB_RIGHT]) { if (app.sel < n - 1) app.sel++; }
        if (g_hits[PB_LEFT]) { if (app.sel > 0) app.sel--; }
        if (g_hits[PB_DOWN]) {
            int ns = app.sel + COLS;
            if (ns < n) app.sel = ns;
            else if (app.sel < n - 1) app.sel = n - 1;
        }
        if (g_hits[PB_UP]) {
            int ns = app.sel - COLS;
            if (ns >= 0) app.sel = ns;
        }
        if (g_hits[PB_R2]) { int ns = app.sel + COLS * VIS_ROWS; if (ns < n) app.sel = ns; else if (n > 0) app.sel = n - 1; }
        if (g_hits[PB_L2]) { int ns = app.sel - COLS * VIS_ROWS; if (ns >= 0) app.sel = ns; }
        int nr = app.sel / COLS;
        if (nr < app.top_row) app.top_row = nr;
        if (nr >= app.top_row + VIS_ROWS) app.top_row = nr - VIS_ROWS + 1;
        if (app.top_row < 0) app.top_row = 0;
        int max_top = n > 0 ? (n - 1) / COLS - VIS_ROWS + 1 : 0;
        if (max_top < 0) max_top = 0;
        if (app.top_row > max_top) app.top_row = max_top;

        if (g_hits[PB_A]) {
            cat_item_t* it = &app.items[app.sel];
            app.screen = SCR_DETAIL;
            memset(&app.d, 0, sizeof app.d);
            app.d.id = it->id;
            app.d.media = it->media;
            snprintf(app.d.title, sizeof app.d.title, "%s", it->title);
            snprintf(app.d.date, sizeof app.d.date, "%s", it->date);
            snprintf(app.d.formats, sizeof app.d.formats, "%s", it->fmt);
            app.d.installed = it->ready;
            app.detail_id = it->id;
            app.opt_sel = 0;
            app.autotest_mode = 0;
            app.start_dl_queued = 0;
            app.job_poll_fails = 0;
            app.job_id = 0;
            app.job_state[0] = 0;
            app.job_err[0] = 0;
            app.job_msg[0] = 0;
            app.job_saved[0] = 0;
            app.dialog_active = 0;
            app.dialog_running = 0;
            app.dialog_close_requested = 0;
            app.dialog_close_attempts = 0;
            app.job_dialog_attempted = 0;
    app.dialog_cancel_sent = 0;
            app.dialog_failed = 0;
            request_detail(it->id);
            if (!cover_find(it->media)) request_cover(it->media);
        }
        if (app.n > 0 && app.n < app.total && app.n < MAX_ITEMS && !app.cat_done &&
            app.sel >= app.n - PREFETCH_ITEMS && !app.cat_pending && !g_job && app.gen_loaded == app.gen) {
            request_catalog(app.n, 1);
        }
    }
    if (g_hits[PB_R1] || g_hits[PB_L1]) {
        if (app.ncats > 0) {
            app.cat_sel = (app.cat_sel + (g_hits[PB_R1] ? 1 : app.ncats - 1)) % app.ncats;
            app.reload_keep_id = 0;
            trigger_catalog_reload();
        }
    }
    if (g_hits[PB_Y]) {
        app.sort_idx = (app.sort_idx + 1) % 3;
        app.reload_keep_id = 0;
        trigger_catalog_reload();
    }
    if (g_hits[PB_START]) {
        open_library();
    }
    if (g_hits[PB_X]) {
        app.screen = SCR_DOWNLOADS;
        app.dl_last_poll = 0;
    }
}

static void handle_search_input(void) {
    int r = app.search_kr, c = app.search_kc;
    if (g_hits[PB_LEFT]) { if (c > 0) c--; }
    if (g_hits[PB_RIGHT]) { int maxc = r < 4 ? 10 : 3; if (c < maxc - 1) c++; }
    if (g_hits[PB_DOWN]) {
        if (r < 3) r++;
        else if (r == 3) { r = 4; c = (c <= 4) ? 0 : (c <= 7) ? 1 : 2; }
    }
    if (g_hits[PB_UP]) {
        if (r == 4) { r = 3; c = (c == 0) ? 2 : (c == 1) ? 6 : 9; }
        else if (r > 0) r--;
    }
    int maxc = r < 4 ? 10 : 3;
    if (c >= maxc) c = maxc - 1;
    if (c < 0) c = 0;
    app.search_kr = r;
    app.search_kc = c;

    if (g_hits[PB_B]) { search_close(); return; }
    if (g_hits[PB_X]) { search_backspace(); return; }
    if (g_hits[PB_Y]) { search_append(" "); return; }
    if (g_hits[PB_A]) {
        if (r < 4) {
            const char* k = KB_ROWS[r][c];
            if (!strcmp(k, "DEL")) search_backspace();
            else search_append(k);
        } else {
            const char* k = KB_BOTTOM[c];
            if (!strcmp(k, "SPACE")) search_append(" ");
            else if (!strcmp(k, "CLEAR")) app.search_edit[0] = 0;
            else if (!strcmp(k, "SEARCH")) search_apply();
        }
    }
}

static int dl_selected_index(void) {
    for (int i = 0; i < app.ndl; i++)
        if (app.dl[i].id == app.dl_sel_id) return i;
    if (app.ndl > 0) {
        app.dl_sel_id = app.dl[0].id;
        return 0;
    }
    return -1;
}

static void handle_downloads_input(void) {
    if (g_hits[PB_B]) { app.screen = SCR_CATALOG; return; }
    if (g_hits[PB_START]) { open_library(); return; }
    if (app.ndl <= 0) return;
    int sel = dl_selected_index();
    if (sel < 0) return;
    if (g_hits[PB_UP] && sel > 0) { sel--; app.dl_sel_id = app.dl[sel].id; }
    if (g_hits[PB_DOWN] && sel < app.ndl - 1) { sel++; app.dl_sel_id = app.dl[sel].id; }
    if (sel < 0 || sel >= app.ndl) return;
    dl_item_t* d = &app.dl[sel];
    if (g_hits[PB_A]) {
        if (!strcmp(d->state, "downloading") || !strcmp(d->state, "browser"))
            request_pause_job(d->id);
        else if (!strcmp(d->state, "paused"))
            request_resume_job(d->id);
        else if (!strcmp(d->state, "failed") && d->saved[0])
            request_install_saved(d->saved, d->title);
    }
    /* Triangle cancels the selected job; Square stays the global Downloads
       shortcut. (Double-tapping Square from the catalogue used to land here
       as a second Square press and cancel the download by accident.) */
    if (g_hits[PB_Y]) {
        if (strcmp(d->state, "done") && strcmp(d->state, "failed") && strcmp(d->state, "cancelled"))
            request_job_ctl(J_CANCEL, d->id);
    }
}

static void handle_detail_input(void) {
    if (app.dialog_active) return; /* the browser overlay owns the controller */
    /* Swapped on request: Square cancels an active job, Circle opens Downloads
       while a job is running (and stays Back when nothing is downloading). */
    if (g_hits[PB_X]) {
        if (job_active_now()) request_cancel_job();
        else {
            app.screen = SCR_DOWNLOADS;
            app.dl_last_poll = 0;
        }
        return;
    }
    if (g_hits[PB_B]) {
        if (job_active_now()) {
            app.screen = SCR_DOWNLOADS;
            app.dl_last_poll = 0;
            return;
        }
        app.start_dl_queued = 0;
        app.screen = SCR_CATALOG;
        app.detail_need = 0;
        return;
    }
    if (g_hits[PB_START]) { open_library(); return; }
    if (g_hits[PB_DOWN] || g_hits[PB_UP]) app.start_dl_queued = 0;
    if (app.d.nopts > 0 && !job_active_now()) {
        if (g_hits[PB_DOWN]) { if (app.opt_sel < app.d.nopts - 1) app.opt_sel++; }
        if (g_hits[PB_UP]) { if (app.opt_sel > 0) app.opt_sel--; }
    }
    if (g_hits[PB_A]) {
        if (app.autotest_mode) return;
        if (job_active_now()) {
            if (!strcmp(app.job_state, "paused")) request_resume_job(app.job_id);
            return;
        }
        if (app.job_state[0] && !job_terminal(app.job_state)) return;
        if (app.d.nopts == 0) {
            /* Retry bypasses the service's detail cache: otherwise a cached
               0-option answer (transient source failure at first open) is
               served forever and the screen never recovers. */
            if (!app.detail_pending) {
                request_detail_ex(app.detail_id, 1);
            } else {
                app.detail_need = app.detail_id;
                app.detail_need_refresh = 1;
            }
            return;
        }
        if (app.opt_sel < 0 || app.opt_sel >= app.d.nopts) return;
        /* Never drop the press just because a background status/job/cover
           request currently owns the single request slot (or because a status
           poll briefly flagged the service offline): queue it and the main loop
           starts the download the moment the slot frees. */
        app.start_dl_queued = 1;
        logmsg("download requested (wp=%d opt=%d %s) - queued", app.detail_id, app.opt_sel,
               app.d.opts[app.opt_sel].kind);
    }
}

static void handle_library_input(void) {
    /* delete confirmation overlay owns the controller while it is open */
    if (app.lib_confirm == 2) return; /* waiting for the service reply */
    if (app.lib_confirm == 1) {
        if (g_hits[PB_A]) { request_library_delete(); return; }
        if (g_hits[PB_B] || g_hits[PB_START]) { app.lib_confirm = 0; return; }
        return;
    }
    if (g_hits[PB_X]) { app.screen = SCR_DOWNLOADS; app.dl_last_poll = 0; return; }
    if (g_hits[PB_B] || g_hits[PB_START]) { app.screen = SCR_CATALOG; return; }
    int sec = 0;
    int n = g_egl_roms_n;
    if (n <= 0) return;
    int sel = app.lib_sel[sec];
    if (sel < 0) sel = 0;
    if (sel >= n) sel = n - 1;
    if (g_hits[PB_UP] && sel > 0) sel--;
    if (g_hits[PB_DOWN] && sel < n - 1) sel++;
    if (g_hits[PB_L2]) sel -= LIB_VIS_ROWS;
    if (g_hits[PB_R2]) sel += LIB_VIS_ROWS;
    if (sel < 0) sel = 0;
    if (sel > n - 1) sel = n - 1;
    app.lib_sel[sec] = sel;
    if (g_hits[PB_A]) {
        egl_entry_t* e = sec ? &g_egl_upd[sel] : &g_egl_roms[sel];
        snprintf(app.lib_del_dir, sizeof app.lib_del_dir, "%s", sec ? "updates" : "roms");
        snprintf(app.lib_del_name, sizeof app.lib_del_name, "%s", e->name);
        app.lib_confirm = 1;
    }
}

/* Self-update prompt: Cross confirms the install, Circle (or Start) skips it
   for this version, D-pad Up/Down scrolls the release notes. */
static void handle_update_prompt_input(void) {
    if (app.upd_prompt_mode == 1) {
        if (!strcmp(app.upd_state, "error")) {
            /* the install attempt failed before the app could react in J_STATUS */
            if (g_hits[PB_A]) {
                app.upd_consent = 0;
                app.upd_install_sent = 0;
                app.upd_install_seen_active = 0;
                app.upd_prompt_mode = 0;
                snprintf(app.upd_action_err, sizeof app.upd_action_err, "%s",
                         app.upd_msg[0] ? app.upd_msg : "Update failed");
            } else if (g_hits[PB_B] || g_hits[PB_START]) {
                app.upd_prompt_open = 0;
                app.upd_consent = 0;
                app.upd_install_sent = 0;
                app.upd_install_seen_active = 0;
                app.upd_prompt_mode = 0;
            }
            return;
        }
        if (g_hits[PB_B] || g_hits[PB_START]) {
            app.upd_prompt_open = 0;
            logmsg("update: install overlay hidden (install continues)");
        }
        return;
    }
    int maxs = app.upd_nlines - UPD_VIS_LINES;
    if (maxs < 0) maxs = 0;
    if (g_hits[PB_DOWN] && app.upd_notes_scroll < maxs) app.upd_notes_scroll++;
    if (g_hits[PB_UP] && app.upd_notes_scroll > 0) app.upd_notes_scroll--;
    if (g_hits[PB_R2]) {
        app.upd_notes_scroll += UPD_VIS_LINES;
        if (app.upd_notes_scroll > maxs) app.upd_notes_scroll = maxs;
    }
    if (g_hits[PB_L2]) {
        app.upd_notes_scroll -= UPD_VIS_LINES;
        if (app.upd_notes_scroll < 0) app.upd_notes_scroll = 0;
    }
    if (g_hits[PB_B] || g_hits[PB_START]) {
        snprintf(app.upd_dismissed_version, sizeof app.upd_dismissed_version, "%s",
                 app.upd_prompt_version[0] ? app.upd_prompt_version : app.upd_version);
        app.upd_prompt_open = 0;
        logmsg("update: prompt dismissed for %s", app.upd_dismissed_version);
        return;
    }
    if (g_hits[PB_A]) {
        if (!app.online) {
            logmsg("update: install ignored, service offline");
            return;
        }
        app.upd_action_err[0] = 0;
        app.upd_install_seen_active = 0;
        if (!strcmp(app.upd_state, "ready")) {
            app.upd_consent = 1;
            app.upd_prompt_mode = 1;
            logmsg("update: user confirmed install of staged %s", app.upd_prompt_version);
        } else {
            app.upd_consent = 1;
            app.upd_install_sent = 0;
            app.upd_prompt_mode = 1;
            logmsg("update: user confirmed download+install of %s", app.upd_prompt_version);
        }
    }
}

/* ------------------------------------------------------------------ dialog + polling orchestration */

static void update_download_flow(void) {
    unsigned int now = SDL_GetTicks();
    int in_browser = app.job_state[0] && !strcmp(app.job_state, "browser");

    if (app.job_id > 0 && !job_terminal(app.job_state) && !g_jobpoll_job) {
        if (now - app.job_last_poll > 450) {
            app.job_last_poll = now;
            request_job_poll();
        }
    }

    /* open the provider page in the in-app browser dialog - once per browser
       stage (the service bumps browserNonce for every new page it wants shown) */
    if (in_browser && !app.dialog_active && app.job_browser_nonce != app.job_dialog_attempted && !g_job) {
        if (app.job_browser[0]) {
            app.job_dialog_attempted = app.job_browser_nonce;
            if (browser_dialog_init() != 0) {
                app.dialog_failed = 1;
                logmsg("dialog init failed");
            } else if (browser_dialog_open(app.job_browser) != 0) {
                app.dialog_failed = 1;
                logmsg("dialog open failed for %.100s err=0x%x", app.job_browser, (unsigned)browser_dialog_error());
            } else {
                app.dialog_active = 1;
                app.dialog_running = 0;
                app.dialog_close_requested = 0;
                app.dialog_close_attempts = 0;
                app.dialog_opened_ms = now;
                request_opened(app.job_id);
                logmsg("dialog opened for job %d: %.100s", app.job_id, app.job_browser);
            }
        }
    }

    if (app.dialog_active) {
        int st = browser_dialog_status();
        if (st == 2) app.dialog_running = 1;
        int finished = (st <= 0 || st == 3 || (st == 1 && (app.dialog_running || now - app.dialog_opened_ms > 5000)));
        if (finished) {
            app.dialog_active = 0;
            app.dialog_running = 0;
            app.dialog_close_requested = 0;
            app.dialog_close_attempts = 0;
            int code = browser_dialog_error();
            logmsg("dialog closed (status %d err=0x%x)", st, (unsigned)code);
            if (in_browser && app.job_id > 0 && !g_job && !app.dialog_cancel_sent) {
                if (app.job_browser_nonce != app.job_dialog_attempted) {
                    /* the service already moved on to the next browser stage:
                       this dialog closing is the handover, not the user closing
                       the provider page */
                    logmsg("dialog closed for an old stage (nonce %d -> %d)", app.job_dialog_attempted,
                           app.job_browser_nonce);
                } else {
                    app.dialog_cancel_sent = 1;
                    request_cancel_job();
                }
            }
        } else if (!in_browser) {
            /* the link was captured (or the job ended): close the dialog and
               wait for the common dialog to report FINISHED before releasing input */
            if (app.job_id > 0 && app.dialog_close_attempts < 3 &&
                (!app.dialog_close_requested || (int)(now - app.dialog_close_next_ms) >= 0)) {
                int rc = browser_dialog_close();
                app.dialog_close_requested = 1;
                app.dialog_close_attempts++;
                app.dialog_close_next_ms = now + 2000;
                logmsg("dialog close request %d rc=0x%x", app.dialog_close_attempts, (unsigned)rc);
            } else if (app.dialog_close_attempts >= 3 && (int)(now - app.dialog_close_next_ms) >= 0) {
                logmsg("dialog close timed out; releasing input");
                app.dialog_active = 0;
                app.dialog_close_requested = 0;
                app.dialog_close_attempts = 0;
            }
        }
    }

    /* if the browser closed before the job finished (or failed to open), cancel
       the waiting job once — not on every frame while the stale poll catches up */
    if (in_browser && !app.dialog_active && app.job_dialog_attempted && app.job_id > 0 && !g_job &&
        !app.dialog_cancel_sent && app.job_browser_nonce == app.job_dialog_attempted) {
        app.dialog_cancel_sent = 1;
        request_cancel_job();
    }
}

static void update_cover_prefetch(void) {
    if (!app.online || g_cover_job || app.cover_pending_media || job_active_now() || app.upd_apply_sent) return;
    if (app.screen == SCR_DETAIL) {
        if (app.d.media > 0 && !cover_find(app.d.media) && !cover_is_bad(app.d.media)) {
            request_cover(app.d.media);
            return;
        }
    }
    if (app.screen != SCR_CATALOG || app.n == 0) return;
    /* selected tile first */
    if (app.sel >= 0 && app.sel < app.n) {
        cat_item_t* sel = &app.items[app.sel];
        if (sel->media > 0 && !cover_find(sel->media) && !cover_is_bad(sel->media)) {
            request_cover(sel->media);
            return;
        }
    }
    for (int r = 0; r < VIS_ROWS; r++) {
        for (int c = 0; c < COLS; c++) {
            int idx = (app.top_row + r) * COLS + c;
            if (idx >= app.n) break;
            cat_item_t* it = &app.items[idx];
            if (it->media > 0 && !cover_find(it->media) && !cover_is_bad(it->media)) {
                request_cover(it->media);
                return;
            }
        }
    }
}

/* A fresh console install has no /data/pspkgstore/catalog.jsonl yet. The
   bundled copy lives in the title package (/app0), which the app can read
   but the elfldr-spawned pspkgd may not see, so seed the live copy before
   the service starts. */
static void seed_catalog_if_needed(void) {
    const char* dst = "/data/pspkgstore/catalog.jsonl";
    struct stat st;
    if (stat(dst, &st) == 0 && st.st_size > 1000) return;
    const char* srcs[2] = {"/app0/catalog.jsonl", "/data/homebrew/PPSA99423/catalog.jsonl"};
    for (int i = 0; i < 2; i++) {
        FILE* in = fopen(srcs[i], "rb");
        if (!in) continue;
        char tmp[400];
        snprintf(tmp, sizeof tmp, "%s.tmp", dst);
        FILE* out = fopen(tmp, "wb");
        if (!out) {
            fclose(in);
            logmsg("catalog seed: cannot write %s (errno %d)", tmp, errno);
            return;
        }
        char* buf = malloc(65536);
        size_t n;
        long long total = 0;
        int bad = buf == NULL;
        while (!bad && (n = fread(buf, 1, 65536, in)) > 0) {
            if (fwrite(buf, 1, n, out) != n) bad = 1;
            else total += (long long)n;
        }
        free(buf);
        fclose(in);
        if (fclose(out) != 0) bad = 1;
        if (bad || total < 1000) {
            remove(tmp);
            logmsg("catalog seed: copy from %s failed (got %lld bytes)", srcs[i], total);
            return;
        }
        if (rename(tmp, dst) != 0) {
            remove(tmp);
            logmsg("catalog seed: rename to %s failed (errno %d)", dst, errno);
            return;
        }
        logmsg("catalog seed: copied %s -> %s (%lld bytes)", srcs[i], dst, total);
        return;
    }
    logmsg("catalog seed: no bundled catalogue at /app0/catalog.jsonl or /data/homebrew/PPSA99423/catalog.jsonl");
}

/* ------------------------------------------------------------------ main */

int main(void) {
    mkdir_p_simple(EGL_ROOT);
    mkdir_p_simple(EGL_ROMS);
    mkdir_p_simple(EGL_UPD);
    mkdir_p_simple("/data/pspkgstore");
    mkdir_p_simple(LOG_FALLBACK_DIR);
    {
        char old[256];
        snprintf(old, sizeof old, "%s.old", LOG_FILE);
        rename(LOG_FILE, old);
        snprintf(old, sizeof old, "%s.old", LOG_FALLBACK_FILE);
        rename(LOG_FALLBACK_FILE, old);
    }
    logmsg("pspkg %s booting", APP_VERSION);
    seed_catalog_if_needed();
    memset(&app, 0, sizeof app);
    app.gen = 1;
    app.sort_idx = 0;
    load_conf();
    if (app.autotest_url[0]) logmsg("autotest url: %s", app.autotest_url);

    if (ui_init() != 0) { logmsg("ui_init failed"); return 1; }
    g_brand_tex = ui_img_load(brand_pspkg_png, brand_pspkg_png_len, &g_brand_w, &g_brand_h);
    logmsg("brand mark: %s (%dx%d)", g_brand_tex ? "loaded" : "missing", g_brand_w, g_brand_h);
    if (audio_init() != 0) logmsg("audio: disabled (%s)", SDL_GetError());
    else logmsg("audio: doomerwave soundtrack playing");
    pad_open();
    logmsg("entering main loop");

    unsigned int last_status_ms = 0;
    unsigned int frames = 0;
    unsigned int start_ms = SDL_GetTicks();
    last_status_ms = start_ms - 30000;
    int fade_screen = -1;
    double fade_t0 = 0.0;

    while (g_running) {
        Uint32 now = SDL_GetTicks();
        for (int b = 0; b < PB_COUNT; b++) g_hits[b] = 0;
        pump_events();
        input_update(now);

        if (g_job && g_job->done) {
            job_t* done_job = g_job;
            g_job = NULL;
            __sync_synchronize();
            consume_job(done_job);
            free(done_job);
        }
        if (g_status_job && g_status_job->done) {
            job_t* done_job = g_status_job;
            g_status_job = NULL;
            __sync_synchronize();
            consume_job(done_job);
            free(done_job);
        }
        if (g_cover_job && g_cover_job->done) {
            job_t* done_job = g_cover_job;
            g_cover_job = NULL;
            __sync_synchronize();
            consume_job(done_job);
            free(done_job);
        }
        if (g_jobs_job && g_jobs_job->done) {
            job_t* done_job = g_jobs_job;
            g_jobs_job = NULL;
            __sync_synchronize();
            consume_job(done_job);
            free(done_job);
        }
        if (g_lib_job && g_lib_job->done) {
            job_t* done_job = g_lib_job;
            g_lib_job = NULL;
            __sync_synchronize();
            consume_job(done_job);
            free(done_job);
        }
        if (g_jobpoll_job && g_jobpoll_job->done) {
            job_t* done_job = g_jobpoll_job;
            g_jobpoll_job = NULL;
            __sync_synchronize();
            consume_job(done_job);
            free(done_job);
        }
        if (g_diag_job && g_diag_job->done) {
            job_t* done_job = g_diag_job;
            g_diag_job = NULL;
            __sync_synchronize();
            consume_job(done_job);
            free(done_job);
        }

        /* ---- queued pause/resume/cancel actions ---- */
        while (!g_job && app.ctl_q_head != app.ctl_q_tail) {
            int k = app.ctl_q_kind[app.ctl_q_head];
            int id = app.ctl_q_id[app.ctl_q_head];
            app.ctl_q_head = (app.ctl_q_head + 1) % 8;
            dispatch_job_ctl(k, id);
        }

        /* ---- queued Cross-on-download press: run it before any poll can grab
           the request slot, so a button press is never lost ---- */
        if (app.start_dl_queued && !g_job && !app.dialog_active) {
            app.start_dl_queued = 0;
            if (app.screen == SCR_DETAIL && !job_active_now() && app.d.nopts > 0 &&
                app.opt_sel >= 0 && app.opt_sel < app.d.nopts) {
                start_job_for_selected_option();
            } else if (app.screen == SCR_DETAIL && app.d.nopts > 0) {
                logmsg("queued download ignored: job %d active (%s)", app.job_id, app.job_state);
            }
        }

        /* ---- a service version mismatch was stopped: bring the new payload up ---- */
        if (app.svc_restart_pending && !g_job && (unsigned int)(now - app.svc_restart_at) >= 500) {
            app.svc_restart_pending = 0;
            app.last_svc_try = 0;
            last_status_ms = now - 30000; /* status poll immediately */
            request_start_service();
        }

        /* ---- check GitHub as soon as the service is online (on app open), and
           keep retrying while a check is failing so a flaky boot-time network
           / a busy service check can never leave the app silent about a new
           release ---- */
        if (app.online && !g_job && !app.svc_restart_pending && !app.upd_apply_sent) {
            int due = 0;
            if (!app.upd_check_sent) due = 1;
            else if (!strcmp(app.upd_state, "error") && app.upd_retry_at &&
                     (int)(now - app.upd_retry_at) >= 0) due = 1;
            else if (!strcmp(app.upd_state, "checking") && app.upd_check_at &&
                     (unsigned int)(now - app.upd_check_at) > 120000u) due = 1;
            if (due && request_update_check()) {
                app.upd_check_sent = 1;
                app.upd_check_at = now;
                if (!strcmp(app.upd_state, "error")) {
                    if (app.upd_check_retries < 5) app.upd_check_retries++;
                    unsigned int delay = upd_retry_delay(app.upd_check_retries);
                    app.upd_retry_at = now + delay;
                    logmsg("update: retrying the update check in %us", delay / 1000u);
                } else {
                    app.upd_retry_at = 0;
                }
            }
        }

        /* ---- service heartbeat + auto start ---- */
        if (!g_status_job) {
            int upd_polling = app.upd_prompt_mode == 1 || !strcmp(app.upd_state, "checking") ||
                              !strcmp(app.upd_state, "downloading") || !strcmp(app.upd_state, "extracting");
            unsigned int status_interval = upd_polling ? 700u : (app.online ? 4000u : 2200u);
            if (now - last_status_ms > status_interval) {
                last_status_ms = now;
                request_status();
            }
        }
        /* one automatic diagnostic report shortly after the app has data, so
           the owner can see real user logs without anyone pressing anything */
        if (app.online && app.cats_loaded && !g_diag_ready_sent) {
            g_diag_ready_sent = 1;
            request_diag_upload("app-ready");
        }
        /* if the service is down, push the bundled service to elfldr.
           While the updater payload is being applied the service is supposed
           to be down (the updater shuts it down) - starting it again here
           raced the update and wiped the staged release on old builds. */
        if (!g_job && app.online == 0 && app.status_fails >= 1 && !app.force_inproc &&
            !app.inproc_started && !app.inproc_tried && !app.upd_apply_sent &&
            (app.last_svc_try == 0 || now - app.last_svc_try > 6000)) {
            request_start_service();
        }
        /* diagnostics hook: /data/pspkgstore.conf "inproc=1" runs the bundled
           service in-process instead of using elfldr */
        if (app.force_inproc && !app.inproc_tried && !app.upd_apply_sent) try_start_inproc_service();
        /* the loader took the payload but no service came up: fall back to the
           in-process copy (only when /data is writable from the sandbox) */
        if (!g_job && app.online == 0 && !app.inproc_tried && app.svc_sent_ms &&
            !app.upd_apply_sent && (unsigned int)(now - app.svc_sent_ms) > 10000) {
            try_start_inproc_service();
        }

        /* ---- adopt a catalogue refresh started outside the app (API / phone):
           the service needs the app to open the browser dialog for the pspkg
           list page, so follow that job the same way as a local one ---- */
        if (app.online && app.crawling && app.crawl_job_id > 0 && !app.crawl_adopted && !app.upd_apply_sent &&
            !(app.job_id > 0 && app.job_state[0] && !job_terminal(app.job_state))) {
            app.crawl_adopted = 1;
            app.job_id = app.crawl_job_id;
            app.job_wp = 0;
            app.job_state[0] = 0;
            app.job_msg[0] = 0;
            app.job_err[0] = 0;
            app.job_browser[0] = 0;
            app.job_browser_nonce = 0;
            app.job_dialog_attempted = 0;
            app.job_poll_fails = 0;
            app.job_last_poll = 0;
            app.dialog_cancel_sent = 0;
            app.dialog_failed = 0;
            logmsg("adopted catalogue refresh job %d", app.job_id);
        }

        /* ---- first data loads ---- */
        if (app.online && !app.cats_loaded && !g_job &&
            (app.cats_last_try == 0 || (unsigned int)(now - app.cats_last_try) > 2000)) {
            app.cats_last_try = now ? now : 1;
            request_categories();
        }
        if (app.detail_need && app.screen == SCR_DETAIL && !app.detail_pending && !g_job) {
            int want = app.detail_need;
            int wrefresh = app.detail_need_refresh;
            app.detail_need = 0;
            app.detail_need_refresh = 0;
            request_detail_ex(want, wrefresh);
        }

        /* ---- catalogue loading ---- */
        if (app.online && app.screen == SCR_CATALOG && app.cats_loaded && !g_job && !app.cat_pending) {
            if (app.gen_loaded != app.gen) {
                request_catalog(0, 0);
            } else if (app.n > 0 && app.n < app.total && app.n < MAX_ITEMS && !app.cat_done &&
                       app.sel >= app.n - PREFETCH_ITEMS) {
                request_catalog(app.n, 1);
            }
        }

        /* ---- autotest (only when /data/pspkgstore.conf has autotest=) ---- */
        if (app.autotest_url[0] && app.online && !app.autotest_started && !g_job && !app.job_post_pending) {
            app.autotest_started = 1;
            app.autotest_mode = 1;
            memset(&app.d, 0, sizeof app.d);
            app.d.id = 900000;
            snprintf(app.d.title, sizeof app.d.title, "Capture test");
            snprintf(app.d.date, sizeof app.d.date, "2026-01-01");
            snprintf(app.d.formats, sizeof app.d.formats, "FPKG");
            app.screen = SCR_DETAIL;
            app.detail_id = 900000;
            app.job_id = 0;
            app.job_state[0] = 0;
            app.job_err[0] = 0;
            app.job_msg[0] = 0;
            app.job_saved[0] = 0;
            app.dialog_active = 0;
            app.dialog_running = 0;
            app.dialog_close_requested = 0;
            app.dialog_close_attempts = 0;
            app.job_dialog_attempted = 0;
            app.job_browser_nonce = 0;
            app.dialog_cancel_sent = 0;
            app.dialog_failed = 0;
            send_start_download();
        }

        /* ---- downloads list poll (feeds the Downloads tab + window) ---- */
        if (app.online && !app.dl_pending) {
            unsigned int dl_interval = app.screen == SCR_DOWNLOADS
                                           ? 700u
                                           : ((app.ndl_active > 0 || job_active_now()) ? 1200u : 6000u);
            if (app.dl_last_poll == 0 || now - app.dl_last_poll >= dl_interval) request_jobs();
        }

        /* ---- library listing (authoritative scan done by the service) ---- */
        if (app.online && !app.lib_pending) {
            int due = app.lib_last_poll == 0;
            if (app.screen == SCR_LIBRARY && now - app.lib_last_poll >= 1500) due = 1;
            if (due) request_library();
        }

        /* ---- user accepted the update: ask the service to download + stage it.
           If the state returns to "available" after the request (e.g. the POST
           landed while a periodic check was running) ask again - but at most
           once every 2.5 s, never on every loop iteration. The successful
           response switches the local state to "downloading", which also stops
           the old every-frame "install requested" flood in the app log. ---- */
        if (app.online && app.upd_consent && app.upd_prompt_mode == 1 &&
            !app.upd_install_pending && !g_job &&
            (!app.upd_install_sent || !strcmp(app.upd_state, "available")) &&
            strcmp(app.upd_state, "ready") != 0 &&
            strcmp(app.upd_state, "downloading") != 0 && strcmp(app.upd_state, "extracting") != 0 &&
            (app.upd_install_at == 0 || (unsigned int)(now - app.upd_install_at) >= 2500u)) {
            request_update_install();
        }

        /* ---- auto-update: install a staged release once the user confirmed and downloads are idle ---- */
        if (app.online && !g_job && !app.upd_apply_sent && !app.autotest_mode &&
            app.upd_consent &&
            !strcmp(app.upd_state, "ready") && app.busy_jobs == 0 && !job_active_now() &&
            app.ndl_active == 0 && (app.upd_apply_last == 0 || now - app.upd_apply_last >= 15000)) {
            request_apply_update();
        }

        /* ---- input ---- */
        if (app.upd_prompt_open) {
            handle_update_prompt_input();
        } else if (!app.dialog_active) {
            if (app.search_open) handle_search_input();
            else if (app.screen == SCR_CATALOG) handle_catalog_input();
            else if (app.screen == SCR_DETAIL) handle_detail_input();
            else if (app.screen == SCR_DOWNLOADS) handle_downloads_input();
            else handle_library_input();
        }

        update_download_flow();
        update_cover_prefetch();

        /* ---- draw ---- */
        ui_begin();
        if (app.screen != fade_screen) {
            fade_screen = app.screen;
            fade_t0 = now_sec();
        }
        if (app.screen == SCR_CATALOG) draw_catalog();
        else if (app.screen == SCR_DETAIL) draw_detail();
        else if (app.screen == SCR_DOWNLOADS) draw_downloads();
        else draw_library();
        if (app.search_open) draw_search_overlay();
        if (app.upd_prompt_open) draw_update_prompt();
        {
            /* quick fade-in when the screen changes */
            double fdt = now_sec() - fade_t0;
            if (fdt >= 0.0 && fdt < 0.22) {
                int fa = (int)(215.0 * (1.0 - fdt / 0.22));
                if (fa > 0) ui_rect(0, 0, 1920, 1080, ((uint32_t)fa << 24));
            }
        }
        if (!frames) SDL_ClearError();
        ui_end();
        if (++frames == 1) logmsg("first frame presented (sdl error='%s')", SDL_GetError());
        SDL_Delay(16);
    }

    logmsg("shutting down");
    cover_clear_all();
    audio_shutdown();
    ui_shutdown();
    return 0;
}
