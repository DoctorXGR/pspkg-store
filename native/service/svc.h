// Pspkg Store console service (pspkgd) - shared declarations.
// Forked from the Switch Store service; this build serves the pspkg.com
// PS4/PS5 catalogue and resolves download links on the console with the
// in-app browser dialog + memory capture (Orbit Store / BlackBox style).
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#ifndef SVC_PORT
#define SVC_PORT 34280
#endif
#ifndef DATA_ROOT
#define DATA_ROOT "/data/pspkgstore"
#endif
#ifndef CATALOG_FILE
#define CATALOG_FILE DATA_ROOT "/catalog.jsonl"
#endif
#ifndef APP0_CATALOG
#define APP0_CATALOG "/app0/catalog.jsonl"
#endif
/* The elfldr-spawned service may not see the app's /app0 mount; the package
   folder on the data partition is always there. */
#ifndef HOMEBREW_CATALOG
#define HOMEBREW_CATALOG "/data/homebrew/PPSA99423/catalog.jsonl"
#endif
#ifndef COVERS_DIR
#define COVERS_DIR DATA_ROOT "/covers"
#endif
#ifndef DL_DIR
#define DL_DIR DATA_ROOT "/downloads"
#endif
#ifndef UPDATE_DIR
#define UPDATE_DIR DATA_ROOT "/update"
#endif
#ifndef LOG_FILE
#define LOG_FILE DATA_ROOT "/service.log"
#endif

void slog(const char* fmt, ...);
void mkdir_p(const char* path);
void safe_filename(const char* in, char* out, size_t cap);
void url_encode(const char* in, char* out, size_t cap);
void url_decode(const char* in, char* out, size_t cap);
int ends_ci(const char* s, const char* suf);
int contains_ci(const char* hay, const char* needle);
void json_escape(const char* in, char* out, size_t cap);
long long now_ms(void);

/* Cookies from the PS5 browser (NKCookie.jar.db) */
void cookies_apply_host(void* curl_handle, const char* host);
void cookies_apply_browser(void* curl_handle, const char* url);
void cookies_debug_dump(const char* host, char* out, size_t cap);
/* Value of one browser cookie (e.g. gofile's accountToken); 1 when found. */
int cookies_get_value(const char* host, const char* name, char* out, size_t cap);

/* ------------------------------------------------------------------ browser capture (capture.c)
   Read-only scan of the WebKit network process memory while the in-app
   WebServerDialog is showing a page (the same technique Orbit Store / BlackBox
   use). Each function loops until it finds something or times out. */

#define PKG_MAX_LINKS 48
typedef struct {
    char url[512];        /* absolute https://pspkg.com/... download.php URL */
    char group[120];      /* e.g. "Game (v01.003.001) (FPKG)" */
    char host[32];        /* button label: FileK / Viki / Data / Akira ... */
    int game_id;
    int edition_id;
    int link_id;
} pkg_link_t;

/* Find the download.php links pspkg's download page renders after its
   Turnstile passes. Returns 0 if at least one link was captured. */
int capture_pspkg_links(const char* page_url, volatile int* cancel, int timeout_sec, pkg_link_t* out, int max,
                        int* n_out);

/* One row of pspkg's games-list page (<a href="/ps5/slug-123.html"> …
   <span class="gl-t">Real Name</span> …), captured from renderer memory. */
typedef struct {
    int id;
    char slug[80];
    char name[180];
} pkg_list_row_t;
int capture_games_list(const char* page_url, volatile int* cancel, int timeout_sec, int ps4, pkg_list_row_t* out,
                       int max, int* n_out);

/* Find the file-host mirror pages on link-vault's mirror list (filekeeper /
   vikingfile / datanodes / ...). Returns 0 if at least one was captured. */
int capture_vault_mirrors(const char* page_url, volatile int* cancel, int timeout_sec, char out[][1024], int max,
                          int* n_out);

/* Generic direct-link capture with a 16-byte ranged validation probe. */
typedef struct {
    const char* page_url;        /* current dialog page (ignored candidates) */
    const char* expected_filename; /* optional filename hint */
    const char* provider_host;   /* optional file-host hostname */
    volatile int* cancel;
    int timeout_sec;
    char out_url[2048];
    char out_filename[260];
    long long out_size;
} capture_req_t;
int capture_find_url(capture_req_t* req);

/* Grab the User-Agent string the in-app browser is sending ("" if none seen
   yet). Used so libcurl's requests match the session's cf_clearance cookie. */
const char* capture_browser_ua(void);

/* Update the browser UA hint from the last scan's memory (cheap, called
   whenever a capture scan runs). */
void capture_note_ua(const char* ua);

/* DNS-over-HTTPS pin list for url's host (pspkgd.c); NULL when DoH found
   nothing. Used when the console resolver cannot resolve a host. */
struct curl_slist;
struct curl_slist* pkg_doh_pin(const char* url, int* out_n);
