// Reading the PS5 browser cookie jar so host pages and signed links that need
// the browser's session can be fetched by the service.
// Schema inspected on the owner's PS5:
//   /user/home/<id>/webkit/shell/NKCookie.jar.db                  (system browser)
//   /user/home/<id>/webkit/common_dialog/webbrowser/NKCookie.jar.db (in-app dialog)
// Table Cookie(name, value, domain, path, expires, size, session, httponly, secure, lastupdated)
#include "svc.h"
#include "vendor/sqlite/sqlite3.h"
#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <sys/stat.h>

static int find_user_dir(char* out, size_t cap) {
    // Prefer a user folder that has a webkit directory.
    DIR* d = opendir("/user/home");
    if (!d) return -1;
    struct dirent* e;
    int found = 0;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char probe[512];
        snprintf(probe, sizeof probe, "/user/home/%s/webkit", e->d_name);
        struct stat st;
        if (stat(probe, &st) == 0 && S_ISDIR(st.st_mode)) {
            snprintf(out, cap, "/user/home/%s", e->d_name);
            found = 1;
            break;
        }
        if (!found) snprintf(out, cap, "/user/home/%s", e->d_name);
    }
    closedir(d);
    return out[0] ? 0 : -1;
}

static int host_matches(const char* host, const char* domain) {
    if (!host || !domain || !*domain) return 0;
    while (*domain == '.') domain++;
    size_t hl = strlen(host), dl = strlen(domain);
    if (hl == dl) return !strcasecmp(host, domain);
    if (hl > dl + 1 && host[hl - dl - 1] == '.') return !strcasecmp(host + hl - dl, domain);
    return 0;
}

static int plain_value(const unsigned char* s, int bytes) {
    if (!s || bytes < 1 || bytes > 4096 || (int)strlen((const char*)s) != bytes) return 0;
    for (int i = 0; i < bytes; i++)
        if (s[i] < 0x21 || s[i] > 0x7e) return 0;
    return 1;
}

static void read_db(const char* path, const char* host, CURL* curl, int* added) {
    struct stat st;
    if (stat(path, &st) || !S_ISREG(st.st_mode) || st.st_size < 512) return;
    sqlite3* db = NULL;
    if (sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_PRIVATECACHE, NULL) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return;
    }
    sqlite3_busy_timeout(db, 150);
    sqlite3_stmt* stmt = NULL;
    const char* sql = "SELECT name,value,domain,path,expires,session,secure FROM Cookie LIMIT 500";
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        sqlite3_close(db);
        return;
    }
    time_t now = time(NULL);
    int n = 0;
    while (sqlite3_step(stmt) == SQLITE_ROW && n < 200) {
        const unsigned char* name = sqlite3_column_text(stmt, 0);
        const unsigned char* value = sqlite3_column_text(stmt, 1);
        const char* domain = (const char*)sqlite3_column_text(stmt, 2);
        const char* cpath = (const char*)sqlite3_column_text(stmt, 3);
        sqlite3_int64 expires = sqlite3_column_int64(stmt, 4);
        int session = sqlite3_column_int(stmt, 5);
        int secure = sqlite3_column_int(stmt, 6);
        if (!name || !value || !domain || !cpath || cpath[0] != '/') continue;
        if (!host_matches(host, domain)) continue;
        if (!plain_value(name, sqlite3_column_bytes(stmt, 0))) continue;
        if (!plain_value(value, sqlite3_column_bytes(stmt, 1))) continue;
        /* the PS5 cookie DB stores expiry in milliseconds since the Unix epoch
           (e.g. 1800508557231); normalise seconds and old WebKit 1601 epochs */
        {
            long long exps = (long long)expires;
            if (exps > 100000000000LL) exps /= 1000;
            if (exps > 10000000000LL) exps -= 11644473600LL;
            if (!session && (exps <= (long long)now || exps > (long long)now + 20LL * 366 * 86400)) continue;
        }
        char line[4352];
        snprintf(line, sizeof line, "%s\t%s\t%s\t%s\t%lld\t%s\t%s", domain, domain[0] == '.' ? "TRUE" : "FALSE",
                 cpath, secure ? "TRUE" : "FALSE", session ? 0LL : (long long)expires, (const char*)name,
                 (const char*)value);
        if (curl_easy_setopt(curl, CURLOPT_COOKIELIST, line) == CURLE_OK) (*added)++;
        n++;
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
}

/* Find one cookie's value (first matching row in the dialog/shell jars). */
static int read_db_value(const char* path, const char* host, const char* want, char* out, size_t cap) {
    struct stat st;
    if (stat(path, &st) || !S_ISREG(st.st_mode) || st.st_size < 512) return 0;
    sqlite3* db = NULL;
    if (sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_PRIVATECACHE, NULL) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return 0;
    }
    sqlite3_busy_timeout(db, 150);
    sqlite3_stmt* stmt = NULL;
    int found = 0;
    if (sqlite3_prepare_v2(db, "SELECT name,value,domain,path,expires,session FROM Cookie LIMIT 500", -1, &stmt, NULL) == SQLITE_OK) {
        time_t now = time(NULL);
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const unsigned char* name = sqlite3_column_text(stmt, 0);
            const unsigned char* value = sqlite3_column_text(stmt, 1);
            const char* domain = (const char*)sqlite3_column_text(stmt, 2);
            sqlite3_int64 expires = sqlite3_column_int64(stmt, 4);
            int session = sqlite3_column_int(stmt, 5);
            if (!name || !value || !domain) continue;
            if (strcmp((const char*)name, want) != 0) continue;
            if (!host_matches(host, domain)) continue;
            if (!plain_value(value, sqlite3_column_bytes(stmt, 1))) continue;
            long long exps = (long long)expires;
            if (exps > 100000000000LL) exps /= 1000;
            if (exps > 10000000000LL) exps -= 11644473600LL;
            if (!session && (exps <= (long long)now || exps > (long long)now + 20LL * 366 * 86400)) continue;
            snprintf(out, cap, "%s", (const char*)value);
            found = 1;
            break;
        }
        sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
    return found;
}

int cookies_get_value(const char* host, const char* name, char* out, size_t cap) {
    if (out && cap) out[0] = 0;
    if (!host || !name || !out || cap < 2) return 0;
    char home[256] = {0};
    if (find_user_dir(home, sizeof home) != 0) return 0;
    char path[512];
    snprintf(path, sizeof path, "%s/webkit/common_dialog/webbrowser/NKCookie.jar.db", home);
    if (read_db_value(path, host, name, out, cap)) return 1;
    snprintf(path, sizeof path, "%s/webkit/shell/NKCookie.jar.db", home);
    return read_db_value(path, host, name, out, cap);
}

void cookies_apply_host(void* curl_handle, const char* host) {
    if (!curl_handle || !host || !*host) return;
    CURL* curl = (CURL*)curl_handle;
    char home[256] = {0};
    if (find_user_dir(home, sizeof home) != 0) return;
    int added = 0;
    char path[512];
    snprintf(path, sizeof path, "%s/webkit/common_dialog/webbrowser/NKCookie.jar.db", home);
    read_db(path, host, curl, &added);
    snprintf(path, sizeof path, "%s/webkit/shell/NKCookie.jar.db", home);
    read_db(path, host, curl, &added);
    (void)added;
}

/* Debug helper: list the cookie DBs and the matching rows for host into out. */
void cookies_debug_dump(const char* host, char* out, size_t cap) {
    out[0] = 0;
    size_t o = 0;
    char home[256] = {0};
    if (find_user_dir(home, sizeof home) != 0) {
        snprintf(out, cap, "no /user/home");
        return;
    }
    char path[512];
    snprintf(path, sizeof path, "%s/webkit/common_dialog/webbrowser/NKCookie.jar.db", home);
    for (int db = 0; db < 2; db++) {
        if (db == 1) snprintf(path, sizeof path, "%s/webkit/shell/NKCookie.jar.db", home);
        struct stat st;
        int stok = stat(path, &st) == 0;
        o += (size_t)snprintf(out + o, cap - o, "[%s] exists=%d size=%lld\n", strstr(path, "common_dialog") ? "dialog" : "shell", stok,
                              stok ? (long long)st.st_size : 0LL);
        if (!stok) continue;
        sqlite3* d = NULL;
        if (sqlite3_open_v2(path, &d, SQLITE_OPEN_READONLY | SQLITE_OPEN_PRIVATECACHE, NULL) != SQLITE_OK) {
            if (d) sqlite3_close(d);
            continue;
        }
        sqlite3_stmt* stmt = NULL;
        if (sqlite3_prepare_v2(d, "SELECT name,value,domain,path,expires,session,secure FROM Cookie LIMIT 300", -1, &stmt, NULL) == SQLITE_OK) {
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                const char* name = (const char*)sqlite3_column_text(stmt, 0);
                const char* value = (const char*)sqlite3_column_text(stmt, 1);
                const char* dom = (const char*)sqlite3_column_text(stmt, 2);
                const char* cpath = (const char*)sqlite3_column_text(stmt, 3);
                sqlite3_int64 exp = sqlite3_column_int64(stmt, 4);
                int sess = sqlite3_column_int(stmt, 5);
                int sec = sqlite3_column_int(stmt, 6);
                if (!name || !dom || !host_matches(host, dom)) continue;
                o += (size_t)snprintf(out + o, cap - o, "  %s%s %s  %s=%.44s  sess=%d exp=%lld sec=%d path=%s\n",
                                      dom[0] == '.' ? "." : "", dom, cpath ? cpath : "?", name,
                                      value ? value : "", sess, (long long)exp, sec, cpath ? cpath : "");
            }
            sqlite3_finalize(stmt);
        }
        sqlite3_close(d);
    }
}

void cookies_apply_browser(void* curl_handle, const char* url) {
    if (!curl_handle || !url) return;
    const char* p = strstr(url, "://");
    if (!p) return;
    p += 3;
    const char* e = strchr(p, '/');
    size_t n = e ? (size_t)(e - p) : strlen(p);
    if (!n || n >= 200) return;
    char host[200];
    memcpy(host, p, n);
    host[n] = 0;
    char* at = strchr(host, '@');
    if (at) memmove(host, at + 1, strlen(at) + 1);
    char* colon = strchr(host, ':');
    if (colon) *colon = 0;
    cookies_apply_host(curl_handle, host);
}
