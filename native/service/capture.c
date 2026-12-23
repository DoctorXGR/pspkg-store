// Browser memory capture for the pspkg store service (pspkgd).
//
// While the in-app PS5 WebBrowserDialog shows a page, the WebKit network
// process holds the page's DOM / JSON responses in its heap. Scanning that
// memory (read-only, via the jailbreak's kernel copyout - the same technique
// Orbit Store / BlackBox use for their provider windows) gives us:
//
//   capture_pspkg_links  - the download.php?game_id=&edition_id=&link_id=
//                          links pspkg renders after its Turnstile passes
//   capture_vault_mirrors- the file-host mirror pages link-vault renders
//   capture_find_url     - a validated direct download URL on a host page
//
// Structure follows the Switch Store capture.c (adapted from Orbit Store's
// browser_platform.c / browser_scan.c).
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "svc.h"
#include "ca.h"
#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <time.h>
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <ps5/kernel.h>

#define PROBE_CHUNK 65536u
#define PROBE_OVERLAP 8192u
#define PROBE_MATCH_MAX 2048u
#define SCAN_SLEEP_NS 1000000L
#define SLICE_BUDGET (24u * 1024u * 1024u)

/* ------------------------------------------------------------------ ua hint */

static pthread_mutex_t g_ua_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_browser_ua[256];

void capture_note_ua(const char* ua) {
    if (!ua || !*ua) return;
    size_t n = strlen(ua);
    if (n > 200) n = 200;
    pthread_mutex_lock(&g_ua_lock);
    if (!strncasecmp(ua, g_browser_ua, n) && strlen(g_browser_ua) >= n) {
        pthread_mutex_unlock(&g_ua_lock);
        return;
    }
    /* prefer the real console WebKit UA over anything else */
    if (!g_browser_ua[0] || (strcasestr(ua, "PlayStation") && n >= strlen(g_browser_ua))) {
        snprintf(g_browser_ua, sizeof g_browser_ua, "%.*s", (int)n, ua);
        slog("capture: browser UA seen: %.120s", g_browser_ua);
    }
    pthread_mutex_unlock(&g_ua_lock);
}

const char* capture_browser_ua(void) {
    static char out[256];
    pthread_mutex_lock(&g_ua_lock);
    snprintf(out, sizeof out, "%s", g_browser_ua);
    pthread_mutex_unlock(&g_ua_lock);
    return out;
}

/* ------------------------------------------------------------------ targets */

typedef struct {
    int pid;
    uint64_t cursor;
} target_t;

static int is_net_name(const char* name) {
    return !strcmp(name, "SceNKNetworkProcess") || !strcmp(name, "SceNKNetworkProc");
}

/* The dialog's page (DOM / HTML) lives in the WebKit UI process; its network
   process holds responses and request URLs. DOM-level captures scan both. */
static int is_ui_name(const char* name) {
    return !strcmp(name, "SceNKUIProcess") || !strcmp(name, "SceCdlgApp");
}

static int find_targets(target_t* out, int cap, int wide) {
    size_t size = 0;
    int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    if (sysctl(mib, 4, NULL, &size, NULL, 0) || !size || size > 8u * 1024u * 1024u) return -1;
    unsigned char* mem = calloc(1, size);
    if (!mem) return -1;
    size_t got = size;
    if (sysctl(mib, 4, mem, &got, NULL, 0)) { free(mem); return -1; }
    int n = 0;
    for (size_t off = 0; off < got;) {
        int len = 0;
        memcpy(&len, mem + off, 4);
        if (len < 4 || (size_t)len > got - off) break;
        struct kinfo_proc kp;
        memset(&kp, 0, sizeof kp);
        size_t cp = (size_t)len < sizeof kp ? (size_t)len : sizeof kp;
        memcpy(&kp, mem + off, cp);
        if (kp.ki_pid > 0 && kp.ki_pid != getpid() &&
            (is_net_name(kp.ki_comm) || (wide && is_ui_name(kp.ki_comm)))) {
            if (n < cap) { out[n].pid = kp.ki_pid; out[n].cursor = 0; n++; }
        }
        off += (size_t)len;
    }
    free(mem);
    return n;
}

/* The in-app WebBrowserDialog uses its own WebKit store (common_dialog/webbrowser);
   prefer the network process that owns those maps so stale URLs in the system
   browser's process are not captured. */
static int pid_has_dialog_maps(int pid) {
    size_t size = 0;
    int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, pid};
    if (sysctl(mib, 4, NULL, &size, NULL, 0) || !size || size > 4u * 1024u * 1024u) return 0;
    unsigned char* mem = calloc(1, size);
    if (!mem) return 0;
    size_t got = size;
    if (sysctl(mib, 4, mem, &got, NULL, 0)) { free(mem); return 0; }
    int found = 0;
    for (size_t off = 0; off < got;) {
        int len = 0;
        memcpy(&len, mem + off, 4);
        if (len < 4 || (size_t)len > got - off) break;
        struct kinfo_vmentry ev;
        memset(&ev, 0, sizeof ev);
        size_t cp = (size_t)len < sizeof ev ? (size_t)len : sizeof ev;
        memcpy(&ev, mem + off, cp);
        if (ev.kve_path[0] && strstr(ev.kve_path, "common_dialog/webbrowser")) { found = 1; break; }
        off += (size_t)len;
    }
    free(mem);
    return found;
}

/* ------------------------------------------------------------------ generic memory scan

   chunk_fn is called for every 64KB chunk (with an 8KB carry-over so patterns
   crossing a chunk boundary still match). It returns 0 to continue, nonzero to
   stop the scan with that code. */

typedef int (*chunk_fn)(void* ctx, const unsigned char* buf, size_t len);

static int scan_pid_slice(target_t* t, chunk_fn fn, void* ctx, uint64_t* budget_p) {
    uint64_t budget = *budget_p;
    size_t size = 0;
    int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, t->pid};
    if (sysctl(mib, 4, NULL, &size, NULL, 0) || !size || size > 4u * 1024u * 1024u) return 0;
    unsigned char* mem = calloc(1, size);
    if (!mem) return 0;
    size_t got = size;
    if (sysctl(mib, 4, mem, &got, NULL, 0)) { free(mem); return 0; }
    unsigned char* buf = malloc(PROBE_CHUNK + PROBE_OVERLAP);
    if (!buf) { free(mem); return 0; }
    int result = 0;
    int any_after = 0;
    for (size_t off = 0; off < got && budget > 0 && !result;) {
        int len = 0;
        memcpy(&len, mem + off, 4);
        if (len < 4 || (size_t)len > got - off) break;
        struct kinfo_vmentry ev;
        memset(&ev, 0, sizeof ev);
        size_t cp = (size_t)len < sizeof ev ? (size_t)len : sizeof ev;
        memcpy(&ev, mem + off, cp);
        off += (size_t)len;
        int eligible = (ev.kve_type == KVME_TYPE_DEFAULT || ev.kve_type == KVME_TYPE_SWAP) &&
                       (ev.kve_protection & (KVME_PROT_READ | KVME_PROT_WRITE)) == (KVME_PROT_READ | KVME_PROT_WRITE) &&
                       !(ev.kve_protection & KVME_PROT_EXEC) &&
                       !(ev.kve_flags & KVME_FLAG_NOCOREDUMP) &&
                       !ev.kve_path[0] &&
                       ev.kve_start >= 0x4000 && ev.kve_start < ev.kve_end;
        if (!eligible) continue;
        if (ev.kve_end <= t->cursor) continue;
        any_after = 1;
        uint64_t pos = t->cursor > ev.kve_start ? t->cursor : ev.kve_start;
        size_t carried = 0;
        while (pos < ev.kve_end && budget > 0 && !result) {
            uint64_t left = ev.kve_end - pos;
            size_t take = left < PROBE_CHUNK ? (size_t)left : PROBE_CHUNK;
            if (take > budget) take = (size_t)budget;
            budget -= take;
            if (kernel_proc_copyout(t->pid, (intptr_t)pos, buf + carried, take) != 0) {
                carried = 0;
            } else {
                size_t avail = carried + take;
                result = fn(ctx, buf, avail);
                carried = avail < PROBE_OVERLAP ? avail : PROBE_OVERLAP;
                memmove(buf, buf + avail - carried, carried);
            }
            pos += take;
            t->cursor = pos;
            if (SCAN_SLEEP_NS) {
                struct timespec ts = {0, SCAN_SLEEP_NS};
                nanosleep(&ts, NULL);
            }
        }
        if (result) break;
    }
    if (result) t->cursor = 0; /* found: restart next time (or stop) */
    else if (!any_after) t->cursor = 0;
    else {
        /* reached the end of the last region -> next slice starts from 0 */
        size_t last_end = 0;
        for (size_t off = 0; off < got;) {
            int len = 0;
            memcpy(&len, mem + off, 4);
            if (len < 4 || (size_t)len > got - off) break;
            struct kinfo_vmentry ev;
            memset(&ev, 0, sizeof ev);
            size_t cp = (size_t)len < sizeof ev ? (size_t)len : sizeof ev;
            memcpy(&ev, mem + off, cp);
            if (ev.kve_start >= 0x4000 && ev.kve_end > last_end) last_end = ev.kve_end;
            off += (size_t)len;
        }
        if (t->cursor >= last_end) t->cursor = 0;
    }
    free(buf);
    free(mem);
    *budget_p = budget;
    return result;
}

/* Refresh the target list (preferring the dialog's processes) and keep each
   target's scan cursor across refreshes. */
static int refresh_targets(target_t* targets, int ntargets, time_t* last_find, int wide) {
    target_t all[8];
    int nall = find_targets(all, 8, wide);
    if (nall < 0) nall = 0;
    target_t fresh[8];
    int nf = 0;
    if (wide) {
        /* The dialog is several processes (network + UI/renderer + dialog app);
           the page DOM lives in the UI process, which does not own the cookie
           maps — scan every matching candidate, dialog-owned ones first. */
        for (int i = 0; i < nall; i++)
            if (pid_has_dialog_maps(all[i].pid)) fresh[nf++] = all[i];
        for (int i = 0; i < nall; i++)
            if (!pid_has_dialog_maps(all[i].pid)) fresh[nf++] = all[i];
    } else {
        for (int i = 0; i < nall; i++)
            if (pid_has_dialog_maps(all[i].pid)) fresh[nf++] = all[i];
        if (nf == 0) {
            nf = nall;
            memcpy(fresh, all, sizeof(target_t) * (size_t)nall);
        }
    }
    for (int i = 0; i < nf; i++)
        for (int k = 0; k < ntargets; k++)
            if (targets[k].pid == fresh[i].pid) { fresh[i].cursor = targets[k].cursor; break; }
    if (nf > 0) memcpy(targets, fresh, sizeof(target_t) * (size_t)nf);
    *last_find = time(NULL);
    return nf;
}

static pthread_mutex_t g_capture_lock = PTHREAD_MUTEX_INITIALIZER;

/* Run a chunk_fn against the browser process memory until it returns nonzero
   (stopped=1) or timeout/cancel. Returns the chunk_fn's result (0 = nothing). */
static int scan_loop(chunk_fn fn, void* ctx, const char* page_url, volatile int* cancel, int timeout_sec,
                     const char* what, int wide) {
    target_t targets[8];
    int ntargets = 0;
    time_t last_find = 0;
    time_t last_log = 0;
    int rc = 0;
    unsigned long long scanned = 0;
    time_t deadline = time(NULL) + (timeout_sec > 0 ? timeout_sec : 90);
    slog("capture: %s scanning starts (page=%.100s)", what, page_url ? page_url : "");
    while (time(NULL) < deadline) {
        if (cancel && *cancel) { rc = -2; break; }
        time_t now = time(NULL);
        if (now - last_log >= 5) {
            last_log = now;
            slog("capture: %s scanned %.1f MB (targets=%d)", what, (double)scanned / 1048576.0, ntargets);
        }
        if (now - last_find >= 2 || ntargets == 0) ntargets = refresh_targets(targets, ntargets, &last_find, wide);
        for (int i = 0; i < ntargets; i++) {
            if (cancel && *cancel) { rc = -2; break; }
            uint64_t budget = SLICE_BUDGET;
            int r = scan_pid_slice(&targets[i], fn, ctx, &budget);
            scanned += SLICE_BUDGET - budget;
            if (r) { rc = r; break; }
        }
        if (rc) break;
        usleep(20000);
    }
    slog("capture: %s scan end rc=%d scanned %.1f MB", what, rc, (double)scanned / 1048576.0);
    return rc;
}

/* ------------------------------------------------------------------ UA sniffing in chunks */

static void sniff_ua(const unsigned char* buf, size_t len) {
    static const char pat[] = "Mozilla/5.0";
    size_t pl = sizeof pat - 1;
    for (size_t i = 0; i + pl < len; i++) {
        if (buf[i] != 'M') continue;
        if (memcmp(buf + i, pat, pl) != 0) continue;
        if (i > 0 && buf[i - 1] > 0x20 && buf[i - 1] < 0x7f) continue;
        char ua[240];
        size_t n = 0;
        for (size_t k = 0; k < sizeof ua - 1 && i + k < len; k++) {
            unsigned char c = buf[i + k];
            if (c < 0x20 || c > 0x7e || c == '"' || c == '\'' || c == '<' || c == '>') break;
            ua[n++] = (char)c;
        }
        ua[n] = 0;
        if (n > 30 && strcasestr(ua, "PlayStation")) {
            capture_note_ua(ua);
            return;
        }
    }
}

/* ------------------------------------------------------------------ pspkg download links */

typedef struct {
    const char* page_url;
    volatile int* cancel;
    pkg_link_t* out;
    int max, n;
    int stop_after_found; /* once true: collect only for a short grace period */
    time_t grace_until;
    unsigned long long hits;
} links_ctx_t;

static int parse_num(const unsigned char* buf, size_t len, size_t* i) {
    int v = 0;
    int digits = 0;
    while (*i < len && buf[*i] >= '0' && buf[*i] <= '9' && digits < 9) {
        v = v * 10 + (buf[*i] - '0');
        (*i)++;
        digits++;
    }
    return digits ? v : -1;
}

/* at = offset just AFTER the '>' that closes the <a ...> tag. Collects the
   anchor's visible text (skipping nested tags like <i ...></i>) up to </a>. */
static void extract_label(const unsigned char* buf, size_t len, size_t at, char* out, size_t cap) {
    out[0] = 0;
    if (at >= len) return;
    size_t take = 320;
    if (at + take > len) take = len - at;
    int in_tag = 0;
    size_t o = 0;
    for (size_t k = 0; k < take && o + 1 < cap; k++) {
        unsigned char c = buf[at + k];
        if (in_tag) {
            if (c == '>') in_tag = 0;
            continue;
        }
        if (c == '<') {
            if (k + 1 < take && buf[at + k + 1] == '/') break; /* </a> */
            in_tag = 1;
            continue;
        }
        if (c == '\r' || c == '\n' || c == '\t') c = ' ';
        out[o++] = (char)c;
    }
    out[o] = 0;
    char* s = out;
    while (*s == ' ') s++;
    size_t l = strlen(s);
    while (l > 0 && s[l - 1] == ' ') s[--l] = 0;
    memmove(out, s, l + 1);
}

static void extract_group_back(const unsigned char* buf, size_t len, size_t at, char* out, size_t cap) {
    out[0] = 0;
    static const char key[] = "dpx-group-label";
    size_t kl = sizeof key - 1;
    size_t start = at > 2400 ? at - 2400 : 0;
    size_t best = (size_t)-1;
    for (size_t p = start; p + kl <= at; p++) {
        if (memcmp(buf + p, key, kl) == 0) best = p;
    }
    if (best == (size_t)-1) return;
    size_t i = best + kl;
    for (; i < len && i < at + 400; i++)
        if (buf[i] == '>') break;
    if (i >= len) return;
    i++;
    size_t o = 0;
    for (; i < len && o + 1 < cap; i++) {
        unsigned char c = buf[i];
        if (c == '<') break;
        if (c == '\r' || c == '\n' || c == '\t') c = ' ';
        out[o++] = (char)c;
    }
    out[o] = 0;
    char* s = out;
    while (*s == ' ') s++;
    size_t l = strlen(s);
    while (l > 0 && s[l - 1] == ' ') s[--l] = 0;
    memmove(out, s, l + 1);
}

static int links_chunk(void* vctx, const unsigned char* buf, size_t len) {
    links_ctx_t* c = (links_ctx_t*)vctx;
    sniff_ua(buf, len);
    static const char pat[] = "download.php?game_id=";
    size_t pl = sizeof pat - 1;
    const char* plat = (c->page_url && strstr(c->page_url, "/ps4/")) ? "ps4" : "ps5";
    for (size_t i = 0; i + pl + 8 < len; i++) {
        if (buf[i] != 'd') continue;
        if (memcmp(buf + i, pat, pl) != 0) continue;
        size_t k = i + pl;
        int gid = parse_num(buf, len, &k);
        if (gid < 0) continue;
        /* expect  &  or  &amp;  then edition_id= */
        if (k < len && buf[k] == '&') k++;
        if (k + 4 <= len && memcmp(buf + k, "amp;", 4) == 0) k += 4;
        if (k + 11 > len || memcmp(buf + k, "edition_id=", 11) != 0) continue;
        k += 11;
        int eid = parse_num(buf, len, &k);
        if (eid < 0) continue;
        if (k < len && buf[k] == '&') k++;
        if (k + 4 <= len && memcmp(buf + k, "amp;", 4) == 0) k += 4;
        if (k + 8 > len || memcmp(buf + k, "link_id=", 8) != 0) continue;
        k += 8;
        int lid = parse_num(buf, len, &k);
        if (lid < 0) continue;
        int dup = 0;
        for (int n = 0; n < c->n; n++)
            if (c->out[n].link_id == lid) { dup = 1; break; }
        if (dup) { i = k; continue; }
        if (c->n >= c->max) return 1;
        pkg_link_t* l = &c->out[c->n];
        memset(l, 0, sizeof *l);
        l->game_id = gid;
        l->edition_id = eid;
        l->link_id = lid;
        snprintf(l->url, sizeof l->url, "https://pspkg.com/%s/download.php?game_id=%d&edition_id=%d&link_id=%d", plat,
                 gid, eid, lid);
        /* labels: host button text (after the <a> tag) and the group heading before it */
        size_t close = k;
        while (close < len && close < i + 320 && buf[close] != '>') close++;
        if (close < len && buf[close] == '>') extract_label(buf, len, close + 1, l->host, sizeof l->host);
        extract_group_back(buf, len, i, l->group, sizeof l->group);
        c->n++;
        c->hits++;
        slog("capture: pspkg link #%d id=%d ed=%d gid=%d host=\"%s\" group=\"%s\"", c->n, lid, eid, gid, l->host,
             l->group);
        if (!c->stop_after_found) {
            c->stop_after_found = 1;
            c->grace_until = time(NULL) + 2;
        }
        i = k;
    }
    if (c->stop_after_found && time(NULL) >= c->grace_until) return 1;
    return 0;
}

int capture_pspkg_links(const char* page_url, volatile int* cancel, int timeout_sec, pkg_link_t* out, int max,
                        int* n_out) {
    if (n_out) *n_out = 0;
    links_ctx_t c;
    memset(&c, 0, sizeof c);
    c.page_url = page_url;
    c.cancel = cancel;
    c.out = out;
    c.max = max;
    pthread_mutex_lock(&g_capture_lock);
    scan_loop(links_chunk, &c, page_url, cancel, timeout_sec, "links", 0);
    pthread_mutex_unlock(&g_capture_lock);
    if (n_out) *n_out = c.n;
    if (c.n > 0) {
        slog("capture: pspkg links found: %d (hits=%llu)", c.n, c.hits);
        return 0;
    }
    return -1;
}

/* ------------------------------------------------------------------ games list rows
   The pspkg games-list page renders every game as
     <a href="/ps5/slug-123.html"><span class="gl-n">1</span>
        <span class="gl-t" dir="auto">Real Game Name</span><span class="gl-m">2026/12/22</span></a>
   Strings live in WebKit memory as UTF-8 or UTF-16LE, so every match is tried
   with both 1-byte and 2-byte strides (same as the URL scanner below). */

typedef struct {
    const char* page_url;
    pkg_list_row_t* out;
    int max, n, ps4;
    volatile int* cancel;
    time_t last_new;
    unsigned long long hits;
    unsigned long long seen_glt;
    unsigned long long seen_pspkg;
    int dumped;
} glist_ctx_t;

static void glist_decode_entities(char* s) {
    struct { const char* e; char c; } tab[] = {{"&amp;", '&'}, {"&quot;", '"'}, {"&#039;", '\''}, {"&#39;", '\''},
                                               {"&apos;", '\''}, {"&lt;", '<'}, {"&gt;", '>'}, {"&nbsp;", ' '}};
    for (size_t i = 0; s[i]; i++) {
        if (s[i] != '&') continue;
        for (size_t k = 0; k < sizeof tab / sizeof tab[0]; k++) {
            size_t l = strlen(tab[k].e);
            if (!strncmp(s + i, tab[k].e, l)) {
                s[i] = tab[k].c;
                memmove(s + i + 1, s + i + l, strlen(s + i + l) + 1);
                break;
            }
        }
    }
}

static void glist_name_at(const unsigned char* buf, size_t len, size_t from, size_t step, char* out, size_t cap) {
    out[0] = 0;
    size_t lim = from + 700 * step;
    if (lim > len) lim = len;
    for (size_t p = from; p + 5 * step < lim; p += step) {
        if (buf[p] != 'g' || buf[p + step] != 'l' || buf[p + 2 * step] != '-' || buf[p + 3 * step] != 't') continue;
        size_t q = p + 4 * step;
        size_t qlim = q + 70 * step;
        if (qlim > lim) qlim = lim;
        int found = 0;
        for (; q < qlim; q += step) {
            if (buf[q] == '>') { found = 1; break; }
        }
        if (!found) continue;
        q += step;
        size_t o = 0;
        for (; q < lim && o + 1 < cap; q += step) {
            if (step == 2 && (q + 1 >= len || buf[q + 1] != 0)) break;
            unsigned char c = buf[q];
            if (c == '<') break;
            if (c == '\r' || c == '\n' || c == '\t') c = ' ';
            if (c < 0x20 || c >= 0x7f) break;
            out[o++] = (char)c;
        }
        out[o] = 0;
        char* s = out;
        while (*s == ' ') s++;
        size_t l = strlen(s);
        while (l > 0 && s[l - 1] == ' ') s[--l] = 0;
        memmove(out, s, l + 1);
        glist_decode_entities(out);
        if (out[0]) return;
    }
}

static int glist_chunk(void* vctx, const unsigned char* buf, size_t len) {
    glist_ctx_t* c = (glist_ctx_t*)vctx;
    pkg_list_row_t* rows = c->out;
    sniff_ua(buf, len);
    for (size_t q = 0; q + 4 < len; q++) {
        if (buf[q] == 'g' && buf[q + 1] == 'l' && buf[q + 2] == '-' && buf[q + 3] == 't') c->seen_glt++;
        if (buf[q] == 'p' && buf[q + 1] == 's' && buf[q + 2] == 'p' && buf[q + 3] == 'k') c->seen_pspkg++;
    }
    if (!c->dumped) {
        for (size_t q = 0; q + 8 < len && !c->dumped; q++) {
            int hit = (buf[q] == 'g' && buf[q + 1] == 'l' && buf[q + 2] == '-');
            if (!hit) continue;
            char sn[300];
            size_t o = 0;
            for (size_t k = 0; k < 220 && q + k < len && o + 1 < sizeof sn; k++) {
                unsigned char ch = buf[q + k];
                sn[o++] = (ch >= 0x20 && ch < 0x7f) ? (char)ch : '.';
            }
            sn[o] = 0;
            slog("capture: list memory sample: %.230s", sn);
            c->dumped = 1;
        }
    }
    const unsigned char plat = c->ps4 ? '4' : '5';
    for (size_t step = 1; step <= 2; step++) {
        for (size_t i = 0; i + 22 * step < len; i++) {
            if (buf[i] != '/') continue;
            if (buf[i + step] != 'p') continue;
            if (buf[i + 2 * step] != 's') continue;
            if (buf[i + 3 * step] != plat) continue;
            if (buf[i + 4 * step] != '/') continue;
            size_t pos = i + 5 * step;
            char run[96];
            int rn = 0;
            while (pos < len && rn < 90) {
                if (step == 2 && (pos + 1 >= len || buf[pos + 1] != 0)) break;
                unsigned char ch = buf[pos];
                if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_')) break;
                run[rn++] = (char)ch;
                pos += step;
            }
            if (rn < 4) continue;
            run[rn] = 0;
            static const char ext[] = ".html";
            int okext = 1;
            for (int k = 0; k < 5; k++) {
                size_t q = pos + (size_t)k * step;
                if (q + (step == 2 ? 1u : 0u) >= len) { okext = 0; break; }
                if (buf[q] != (unsigned char)ext[k]) { okext = 0; break; }
                if (step == 2 && buf[q + 1] != 0) { okext = 0; break; }
            }
            if (!okext) continue;
            int k = rn;
            while (k > 0 && run[k - 1] >= '0' && run[k - 1] <= '9') k--;
            if (k == rn || k < 2 || run[k - 1] != '-') continue;
            int id = atoi(run + k);
            int slen = k - 1;
            if (id <= 0 || slen <= 0 || slen >= 79) continue;
            int found = -1;
            for (int n = 0; n < c->n; n++)
                if (rows[n].id == id) { found = n; break; }
            if (found >= 0) {
                /* a bare URL (e.g. in a script blob) was seen before the row:
                   take the display name from whichever copy has the markup */
                if (!rows[found].name[0]) {
                    char nm[180];
                    glist_name_at(buf, len, pos + 5 * step, step, nm, sizeof nm);
                    if (nm[0]) {
                        snprintf(rows[found].name, sizeof rows[found].name, "%s", nm);
                        c->last_new = time(NULL);
                    }
                }
            } else if (c->n < c->max) {
                pkg_list_row_t* r = &rows[c->n];
                memset(r, 0, sizeof *r);
                r->id = id;
                memcpy(r->slug, run, (size_t)slen);
                r->slug[slen] = 0;
                glist_name_at(buf, len, pos + 5 * step, step, r->name, sizeof r->name);
                c->n++;
                c->hits++;
                c->last_new = time(NULL);
            }
            i = pos;
        }
    }
    /* stop once the list has stopped growing for a few seconds */
    if (c->n > 0 && time(NULL) - c->last_new > 4) return 1;
    return 0;
}

int capture_games_list(const char* page_url, volatile int* cancel, int timeout_sec, int ps4, pkg_list_row_t* out,
                       int max, int* n_out) {
    if (n_out) *n_out = 0;
    glist_ctx_t c;
    memset(&c, 0, sizeof c);
    c.page_url = page_url;
    c.cancel = cancel;
    c.out = out;
    c.max = max;
    c.ps4 = ps4;
    c.last_new = time(NULL);
    pthread_mutex_lock(&g_capture_lock);
    scan_loop(glist_chunk, &c, page_url, cancel, timeout_sec, ps4 ? "ps4-list" : "ps5-list", 1);
    pthread_mutex_unlock(&g_capture_lock);
    if (n_out) *n_out = c.n;
    slog("capture: games list (%s) rows captured: %d (gl-t hits=%llu pspkg hits=%llu)", ps4 ? "ps4" : "ps5", c.n,
         c.seen_glt, c.seen_pspkg);
    return c.n > 0 ? 0 : -1;
}

/* ------------------------------------------------------------------ vault mirrors */

typedef struct {
    const char* page_url;
    char (*out)[1024];
    int max, n;
    int stop_after_found;
    time_t grace_until;
} mirrors_ctx_t;

static int mirror_host_ok(const char* url) {
    /* Only the three supported hosts: AkiraBox, DataNodes, Vikingfile. */
    if (!(strcasestr(url, "vikingfile.") || strcasestr(url, "vik1ngf1le.") || strcasestr(url, "datanodes.to") ||
          strcasestr(url, "akirabox.")))
        return 0;
    const char* p = strstr(url, "://");
    if (!p) return 0;
    p = strchr(p + 3, '/');
    if (!p || strlen(p) < 4) return 0;
    /* static site assets / junk are not mirror pages */
    static const char* const bad[] = {".js",      ".css",     ".woff",  ".woff2", ".ttf",   ".png",
                                      ".jpg",     ".jpeg",    ".svg",   ".ico",   ".json",  ".map",
                                      "/_next/",  "/static/", "/cors",  "/date",  "/favicon", "opengraph",
                                      "/ata",     "/*",       "//",     " ",       "\"",     "'",
                                      NULL};
    for (int i = 0; bad[i]; i++)
        if (strcasestr(url, bad[i])) return 0;
    return 1;
}

static int mirrors_chunk(void* vctx, const unsigned char* buf, size_t len) {
    mirrors_ctx_t* c = (mirrors_ctx_t*)vctx;
    sniff_ua(buf, len);
    for (size_t i = 0; i + 16 < len; i++) {
        unsigned char ch = buf[i];
        if (ch != 'h') continue; /* every mirror URL starts with http */
        if (i + 4 > len || memcmp(buf + i, "http", 4) != 0) continue;
        /* build the URL candidate, turning JSON-escaped "\\/" back into "/" */
        char cand[1024];
        size_t o = 0;
        size_t k = i;
        while (k < len && o + 2 < sizeof cand) {
            unsigned char d = buf[k];
            if (d == '\\' && k + 1 < len && buf[k + 1] == '/') { cand[o++] = '/'; k += 2; continue; }
            if (d <= 0x20 || d == '"' || d == '\'' || d == '<' || d == '>' || d == '(' || d == ')' || d == '\\') break;
            cand[o++] = (char)d;
            k++;
        }
        cand[o] = 0;
        if (o < 24) continue;
        if (c->page_url && !strcmp(cand, c->page_url)) continue;
        if (!mirror_host_ok(cand)) continue;
        /* skip the truncated/odd ones: need a path after the host */
        const char* p = strstr(cand, "://");
        if (!p) continue;
        p = strchr(p + 3, '/');
        if (!p || strlen(p) < 4) continue;
        int dup = 0;
        for (int n = 0; n < c->n; n++)
            if (!strcmp(c->out[n], cand)) { dup = 1; break; }
        if (dup) continue;
        if (c->n >= c->max) return 1;
        snprintf(c->out[c->n], 1024, "%s", cand);
        c->n++;
        slog("capture: mirror #%d %s", c->n, cand);
        if (!c->stop_after_found) {
            c->stop_after_found = 1;
            c->grace_until = time(NULL) + 2;
        }
    }
    if (c->stop_after_found && time(NULL) >= c->grace_until) return 1;
    return 0;
}

int capture_vault_mirrors(const char* page_url, volatile int* cancel, int timeout_sec, char out[][1024], int max,
                          int* n_out) {
    if (n_out) *n_out = 0;
    mirrors_ctx_t c;
    memset(&c, 0, sizeof c);
    c.page_url = page_url;
    c.out = out;
    c.max = max;
    pthread_mutex_lock(&g_capture_lock);
    scan_loop(mirrors_chunk, &c, page_url, cancel, timeout_sec, "mirrors", 0);
    pthread_mutex_unlock(&g_capture_lock);
    if (n_out) *n_out = c.n;
    if (c.n > 0) {
        slog("capture: mirrors found: %d", c.n);
        return 0;
    }
    return -1;
}

/* ------------------------------------------------------------------ direct URL capture */

typedef struct {
    char type[160];
    char disposition[512];
    char etag[256];
    char lastmod[160];
    char content_range[160];
    long long clength;
    unsigned char head[64];
    size_t head_len;
    size_t received;
    int aborted;
} val_t;

static size_t val_head(char* data, size_t size, size_t n, void* ud) {
    val_t* v = (val_t*)ud;
    size_t len = size * n;
    char line[1200];
    size_t take = len < sizeof line - 1 ? len : sizeof line - 1;
    memcpy(line, data, take);
    line[take] = 0;
    char* colon = strchr(line, ':');
    if (colon) {
        *colon = 0;
        char* val = colon + 1;
        while (*val == ' ' || *val == '\t') val++;
        char* end = val + strlen(val);
        while (end > val && (end[-1] == '\r' || end[-1] == '\n' || end[-1] == ' ')) *--end = 0;
        if (!strcasecmp(line, "Content-Type")) snprintf(v->type, sizeof v->type, "%s", val);
        else if (!strcasecmp(line, "Content-Disposition")) snprintf(v->disposition, sizeof v->disposition, "%s", val);
        else if (!strcasecmp(line, "Content-Length")) v->clength = atoll(val);
        else if (!strcasecmp(line, "Content-Range")) snprintf(v->content_range, sizeof v->content_range, "%s", val);
        else if (!strcasecmp(line, "ETag")) snprintf(v->etag, sizeof v->etag, "%s", val);
        else if (!strcasecmp(line, "Last-Modified")) snprintf(v->lastmod, sizeof v->lastmod, "%s", val);
    }
    return len;
}

static size_t val_write(char* data, size_t size, size_t n, void* ud) {
    val_t* v = (val_t*)ud;
    size_t len = size * n;
    if (v->head_len < sizeof v->head) {
        size_t room = sizeof v->head - v->head_len;
        size_t take = len < room ? len : room;
        memcpy(v->head + v->head_len, data, take);
        v->head_len += take;
    }
    v->received += len;
    if (v->received > 512 * 1024) { /* never stream a whole game during validation */
        v->aborted = 1;
        return 0;
    }
    return len;
}

static int magic_ok(const unsigned char* b, size_t n, const char* name) {
    if (n >= 8 && !memcmp(b, "Rar!\x1a\x07\x00", 7)) return 1;
    if (n >= 8 && !memcmp(b, "Rar!\x1a\x07\x01\x00", 8)) return 1;
    if (n >= 4 && b[0] == 'P' && b[1] == 'K' && (b[2] == 3 || b[2] == 5 || b[2] == 7)) return 1;
    if (n >= 6 && !memcmp(b, "7z\xbc\xaf\x27\x1c", 6)) return 1;
    /* PS5/PS4 packages: look for a pkg magic-ish header or a namespaced entry */
    if (n >= 4 && !memcmp(b, "\x7fPKG", 4)) return 1;
    if (n >= 8 && !memcmp(b + 0x10, "PS5", 3)) return 1;
    if (name && (ends_ci(name, ".pkg") || ends_ci(name, ".7z") || ends_ci(name, ".rar") || ends_ci(name, ".zip")))
        return 1;
    return 0;
}

static void disposition_name(const char* disp, char* out, size_t cap) {
    out[0] = 0;
    if (!disp || !*disp) return;
    const char* p = NULL;
    for (const char* s = disp; *s; s++) {
        if (!strncasecmp(s, "filename*=", 10)) { p = s; break; }
    }
    if (p) {
        p += 10;
        const char* q = strstr(p, "''");
        if (q) {
            q += 2;
            size_t n = strcspn(q, ";");
            char tmp[600];
            size_t t = n < sizeof tmp - 1 ? n : sizeof tmp - 1;
            memcpy(tmp, q, t);
            tmp[t] = 0;
            url_decode(tmp, out, cap);
            if (out[0]) return;
        }
    }
    p = NULL;
    for (const char* s = disp; *s; s++) {
        if (!strncasecmp(s, "filename=", 9)) { p = s; break; }
    }
    if (!p) return;
    p += 9;
    if (*p == '"') {
        p++;
        const char* e = strchr(p, '"');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n >= cap) n = cap - 1;
        memcpy(out, p, n);
        out[n] = 0;
    } else {
        size_t n = strcspn(p, "; ");
        if (n >= cap) n = cap - 1;
        memcpy(out, p, n);
        out[n] = 0;
    }
}

/* Returns 1 when url is a real binary download; fills effective url/filename/size. */
static int validate_candidate(const char* url, const char* referer, const char* expected, char* out_url,
                              size_t out_cap, char* out_name, size_t name_cap, long long* out_size) {
    CURL* c = curl_easy_init();
    if (!c) return 0;

    val_t v;
    memset(&v, 0, sizeof v);
    v.clength = -1;
    struct curl_blob blob = {(void*)orbit_ca_pem, orbit_ca_pem_len, CURL_BLOB_COPY};
    struct curl_slist* vhdr = NULL;
    if (referer && *referer) {
        char rh[1600];
        snprintf(rh, sizeof rh, "Referer: %s", referer);
        vhdr = curl_slist_append(vhdr, rh);
        vhdr = curl_slist_append(vhdr, "Accept: */*");
        curl_easy_setopt(c, CURLOPT_HTTPHEADER, vhdr);
    }
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_CAINFO_BLOB, &blob);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
    const char* ua = capture_browser_ua();
    curl_easy_setopt(c, CURLOPT_USERAGENT, ua[0] ? ua : "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/140.0.0.0 Safari/537.36");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(c, CURLOPT_RANGE, "0-15");
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 15L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 6L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, val_head);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, &v);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, val_write);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &v);
    cookies_apply_browser(c, url);
    CURLcode rc = curl_easy_perform(c);
    if (rc == CURLE_COULDNT_RESOLVE_HOST) {
        struct curl_slist* pin = pkg_doh_pin(url, NULL);
        if (pin) {
            memset(&v, 0, sizeof v);
            v.clength = -1;
            curl_easy_setopt(c, CURLOPT_RESOLVE, pin);
            rc = curl_easy_perform(c);
            curl_slist_free_all(pin);
        }
    }
    long status = 0;
    char* eff = NULL;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &eff);
    int ok = 0;
    if ((rc == CURLE_OK || rc == CURLE_WRITE_ERROR) && (status == 200 || status == 206)) {
        int texty = 0;
        if (v.type[0] && (contains_ci(v.type, "text/") || contains_ci(v.type, "json") || contains_ci(v.type, "xml") ||
                          contains_ci(v.type, "html")))
            texty = 1;
        char fname[256];
        disposition_name(v.disposition, fname, sizeof fname);
        char urlbase[256] = {0};
        {
            const char* u = (eff && *eff) ? eff : url;
            const char* q = strchr(u, '?');
            const char* e = q ? q : u + strlen(u);
            const char* seg = e;
            while (seg > u && seg[-1] != '/') seg--;
            size_t sl = (size_t)(e - seg);
            if (sl > 0 && sl < sizeof urlbase) {
                memcpy(urlbase, seg, sl);
                urlbase[sl] = 0;
                if (strlen(urlbase) < 4) urlbase[0] = 0;
            }
            if (urlbase[0] && !strchr(urlbase, '.')) urlbase[0] = 0;
        }
        long long total = -1;
        if (status == 206) {
            const char* slash = strrchr(v.content_range, '/');
            if (slash && slash[1] && slash[1] != '*') total = atoll(slash + 1);
            else if (v.clength > 0) total = v.clength;
        } else if (v.clength > 0) {
            total = v.clength;
        } else {
            curl_off_t cl = 0;
            if (curl_easy_getinfo(c, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &cl) == CURLE_OK && cl > 0) total = (long long)cl;
        }
        int magic = magic_ok(v.head, v.head_len, fname[0] ? fname : urlbase);
        int type_binary = !texty && v.type[0] &&
                          (contains_ci(v.type, "rar") || contains_ci(v.type, "zip") || contains_ci(v.type, "7z") ||
                           contains_ci(v.type, "octet-stream") || contains_ci(v.type, "pkg") ||
                           contains_ci(v.type, "download"));
        int name_ok = 0;
        if (expected && *expected) {
            if (fname[0] && !strcasecmp(fname, expected)) name_ok = 1;
            if (urlbase[0] && !strcasecmp(urlbase, expected)) name_ok = 1;
        }
        if (name_ok) magic = 1; /* the expected filename is in the URL/headers: good enough */
        if (!texty && (magic || type_binary || total >= 1024 * 1024) && (total < 0 || total >= 100000)) {
            ok = 1;
            snprintf(out_url, out_cap, "%s", (eff && *eff) ? eff : url);
            if (fname[0]) snprintf(out_name, name_cap, "%s", fname);
            else if (urlbase[0]) url_decode(urlbase, out_name, name_cap);
            else if (expected && *expected) snprintf(out_name, name_cap, "%s", expected);
            else out_name[0] = 0;
            *out_size = total;
        }
    }

    /* A shared/CDN IP can get 503 SlowDown / 429 from the file CDN even when
       the URL is valid (vikingfile's OVH S3 gateway does this). Keep the
       candidate so the download can either succeed or fail fast and the job
       falls through to the next host, instead of scanning until timeout. */
    if (!ok && (status == 503 || status == 429) && (rc == CURLE_OK || rc == CURLE_WRITE_ERROR)) {
        int provider = strcasestr(url, "vikingfile.") || strcasestr(url, "vik1ngf1le.") ||
                       strcasestr(url, "datanodes.") || strcasestr(url, "akirabox.") || strcasestr(url, "dlproxy.") ||
                       strcasestr(url, "ovh.net") || strcasestr(url, "cloudflarestorage");
        int looks_file = contains_ci(url, ".pkg") || contains_ci(url, ".7z") || contains_ci(url, ".rar") ||
                         contains_ci(url, ".zip") || (expected && *expected && contains_ci(url, expected));
        if (provider && looks_file) {
            ok = 1;
            snprintf(out_url, out_cap, "%s", (eff && *eff) ? eff : url);
            char fname[256];
            disposition_name(v.disposition, fname, sizeof fname);
            if (fname[0]) snprintf(out_name, name_cap, "%s", fname);
            else if (expected && *expected) snprintf(out_name, name_cap, "%s", expected);
            else out_name[0] = 0;
            *out_size = -1;
            slog("capture: host throttled (HTTP %ld) - keeping candidate %.160s", status, url);
        }
    }

    if (vhdr) curl_slist_free_all(vhdr);
    curl_easy_cleanup(c);
    return ok;
}

typedef struct {
    capture_req_t* req;
    char rejected[48][2048];
    int nrejected;
    int tried;
    int found;
} match_t;

static int boundary(unsigned char c) {
    return c == 0 || c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '"' || c == '\'' || c == '<' ||
           c == '>' || c == ')' || c == '(';
}

static int asset_ext(const char* url) {
    const char* q = strchr(url, '?');
    size_t len = q ? (size_t)(q - url) : strlen(url);
    static const char* exts[] = {".js", ".css", ".png", ".jpg", ".jpeg", ".gif", ".webp", ".svg", ".ico",
                                 ".woff", ".woff2", ".ttf", ".json", ".html", ".htm", ".php", ".map", ".xml"};
    for (size_t i = 0; i < sizeof exts / sizeof exts[0]; i++) {
        size_t l = strlen(exts[i]);
        if (len > l && !strncasecmp(url + len - l, exts[i], l)) return 1;
    }
    return 0;
}

static int host_of(const char* url, char* out, size_t cap) {
    const char* p = strstr(url, "://");
    if (!p) return -1;
    p += 3;
    const char* e = p;
    while (*e && *e != '/' && *e != '?' && *e != '#' && *e != ':') e++;
    size_t n = (size_t)(e - p);
    if (!n || n >= cap) return -1;
    memcpy(out, p, n);
    out[n] = 0;
    return 0;
}

static int known_provider_host(const char* host) {
    /* Only AkiraBox, DataNodes and Vikingfile are kept - plus the CDN / tunnel
       endpoints those three actually serve the file from. */
    return strcasestr(host, "akirabox") || strcasestr(host, "datanodes") || strcasestr(host, "dlproxy") ||
           strcasestr(host, "tunnel") || strcasestr(host, "vikingfile") || strcasestr(host, "vik1ngf1le") ||
           strcasestr(host, "ovh.net") || strcasestr(host, "cloudflarestorage");
}

static int host_suffix_match(const char* host, const char* base) {
    size_t hl = strlen(host), bl = strlen(base);
    if (hl < bl || !bl) return 0;
    if (hl == bl) return !strcasecmp(host, base);
    return host[hl - bl - 1] == '.' && !strcasecmp(host + hl - bl, base);
}

static int score_candidate(match_t* m, const char* url) {
    capture_req_t* req = m->req;
    if (strncasecmp(url, "https://", 8) && strncasecmp(url, "http://", 7)) return 0;
    size_t ulen = strlen(url);
    if (ulen < 12 || ulen >= 2048) return 0;
    if (req->page_url && *req->page_url && !strcmp(url, req->page_url)) return 0;
    if (strcasestr(url, "google") || strcasestr(url, "facebook") || strcasestr(url, "gstatic") ||
        strcasestr(url, "challenges.cloudflare") || strcasestr(url, "doubleclick") ||
        strcasestr(url, "github.com") || strcasestr(url, "githubusercontent") || strcasestr(url, "discord") ||
        strcasestr(url, "cloudflareinsights") || strcasestr(url, "google-analytics"))
        return 0;
    if (asset_ext(url)) return 0;
    char host[160];
    if (host_of(url, host, sizeof host) != 0) return 0;
    int score = 0;
    char dec[2048];
    url_decode(url, dec, sizeof dec);
    int provider = known_provider_host(host);
    int same_host = req->provider_host && *req->provider_host && host_suffix_match(host, req->provider_host);
    int signedish = strcasestr(url, "sig=") || strcasestr(url, "expires=") || strcasestr(url, "md5=") ||
                    strcasestr(url, "token=") || strcasestr(url, "key=") || strcasestr(url, "hash=") ||
                    strcasestr(url, "x-amz-") || strcasestr(url, "policy=");
    int name_match = 0;
    if (req->expected_filename && *req->expected_filename) {
        const char* base = strrchr(req->expected_filename, '/');
        base = base ? base + 1 : req->expected_filename;
        if (*base && strcasestr(dec, base)) name_match = 1;
    }
    /* Identity gate: never validate unrelated URLs that happen to sit in old
       browser memory. Either the exact filename appears in the URL, or the
       host belongs to the file host / provider gateway. */
    if (req->expected_filename && *req->expected_filename) {
        if (!name_match && !provider && !signedish) return 0;
    } else {
        if (!provider && !same_host) return 0;
    }
    if (name_match) score += 3;
    if (strcasestr(url, ".rar") || strcasestr(url, ".zip") || strcasestr(url, ".7z") || strcasestr(url, ".pkg"))
        score += 2;
    if (provider) score += 2;
    if (signedish) score += 1;
    return score;
}

static int on_candidate(match_t* m, const char* url) {
    if (m->found) return 1;
    for (int i = 0; i < m->nrejected; i++)
        if (!strcmp(m->rejected[i], url)) return 0;
    int score = score_candidate(m, url);
    if (score < 2) return 0;
    if (m->tried >= 80) return 0;
    m->tried++;
    char out_url[2048] = {0}, out_name[256] = {0};
    long long size = -1;
    slog("capture: validating candidate (score %d) %.160s", score, url);
    if (validate_candidate(url, m->req->page_url, m->req->expected_filename, out_url, sizeof out_url, out_name,
                           sizeof out_name, &size)) {
        snprintf(m->req->out_url, sizeof m->req->out_url, "%s", out_url);
        snprintf(m->req->out_filename, sizeof m->req->out_filename, "%s", out_name);
        m->req->out_size = size;
        m->found = 1;
        slog("capture: matched %s (%lld bytes, name=%s)", out_url, size, out_name);
        return 1;
    }
    if (m->nrejected < 48) {
        snprintf(m->rejected[m->nrejected], sizeof m->rejected[0], "%s", url);
        m->nrejected++;
    }
    return 0;
}

typedef struct {
    match_t* m;
    size_t match_base; /* offset of the URL start inside the chunk for the carry logic */
} direct_ctx_t;

static int hex_digit(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int direct_chunk(void* vctx, const unsigned char* bytes, size_t len) {
    direct_ctx_t* dc = (direct_ctx_t*)vctx;
    match_t* m = dc->m;
    sniff_ua(bytes, len);
    /* Raw URLs plus their JSON-escaped form. AJAX answers (vikingfile's
       Download button POSTs for its link, `{"link":"https:\/\/..."}`) and
       \u0026/`\/` escapes only exist escaped in the network process heap, so
       scanning for plain "https://" alone never sees them. */
    static const char* prefixes[] = {"https://", "http://", "https:\\/\\/", "http:\\/\\/"};
    static const char* decoded_prefix[] = {"https://", "http://", "https://", "http://"};
    for (int pi = 0; pi < 4; pi++) {
        const char* prefix = prefixes[pi];
        size_t plen = strlen(prefix);
        size_t dlen = strlen(decoded_prefix[pi]);
        for (size_t step = 1; step <= 2; step++) {
            for (size_t i = 0; i + (plen + 1) * step <= len; i++) {
                if (bytes[i] != (unsigned char)prefix[0]) continue;
                if (i >= step && !boundary(bytes[i - step])) continue;
                int valid = 1;
                size_t pos = i;
                for (size_t j = 0; j < plen; j++) {
                    if (pos + step > len) { valid = 0; break; }
                    unsigned char c = bytes[pos];
                    pos += step;
                    if (step == 2 && bytes[pos - step + 1] != 0) { valid = 0; break; }
                    if (c != (unsigned char)prefix[j]) { valid = 0; break; }
                }
                if (!valid) continue;
                char cand[PROBE_MATCH_MAX];
                memcpy(cand, decoded_prefix[pi], dlen);
                size_t cl = dlen;
                for (;;) {
                    if (pos + step > len) { cl = 0; break; }
                    unsigned char c = bytes[pos];
                    if (step == 2 && bytes[pos + 1] != 0) { cl = 0; break; }
                    pos += step;
                    if (c == '\\') {
                        if (pos + step > len) { cl = 0; break; }
                        unsigned char e = bytes[pos];
                        if (step == 2 && bytes[pos + 1] != 0) { cl = 0; break; }
                        if (e == '/') {
                            pos += step;
                            c = '/';
                        } else if (e == 'u') {
                            pos += step;
                            int val = 0, ok = 1;
                            for (int h = 0; h < 4; h++) {
                                if (pos + step > len) { ok = 0; break; }
                                if (step == 2 && bytes[pos + 1] != 0) { ok = 0; break; }
                                int hv = hex_digit(bytes[pos]);
                                if (hv < 0) { ok = 0; break; }
                                val = (val << 4) | hv;
                                pos += step;
                            }
                            if (!ok || val < 0x21 || val > 0x7e) { cl = 0; break; }
                            c = (unsigned char)val;
                        } else {
                            cl = 0;
                            break;
                        }
                    }
                    if (boundary(c)) break;
                    if (c < 0x21 || c > 0x7e || cl + 2 >= sizeof cand) { cl = 0; break; }
                    cand[cl++] = (char)c;
                }
                if (cl > dlen && cl < sizeof cand) {
                    cand[cl] = 0;
                    if (on_candidate(m, cand)) return 1;
                }
                if (cl > dlen) i += cl * step - 1;
            }
        }
    }
    return 0;
}

int capture_find_url(capture_req_t* req) {
    match_t* m = calloc(1, sizeof(match_t));
    if (!m) return -1;
    m->req = req;
    direct_ctx_t dc = {m, 0};
    pthread_mutex_lock(&g_capture_lock);
    int rc = scan_loop(direct_chunk, &dc, req->page_url, req->cancel,
                       req->timeout_sec > 0 ? req->timeout_sec : 120, "direct", 0);
    pthread_mutex_unlock(&g_capture_lock);
    if (m->found) rc = 1;
    int found = m->found;
    slog("capture: direct capture %s (tried=%d rejected=%d)", found ? "done" : ((req->cancel && *req->cancel) ? "cancelled" : "timed out"),
         m->tried, m->nrejected);
    free(m);
    (void)rc;
    return found ? 0 : -1;
}
