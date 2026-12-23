#include "browser_dialog.h"
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <sys/stat.h>

extern void logmsg(const char* fmt, ...);

extern int sceSysmoduleLoadModule(uint16_t id);
extern int sceCommonDialogInitialize(void);
extern int sceWebBrowserDialogInitialize(void);
extern int sceWebBrowserDialogOpen(void* param);
extern int sceWebBrowserDialogUpdateStatus(void);
extern int sceWebBrowserDialogGetResult(void* result);
extern int sceWebBrowserDialogClose(void);
extern int sceUserServiceGetForegroundUser(int* user);
extern int sceUserServiceGetInitialUser(int* user);

/* Public PS5 common-dialog ABI (WebBrowserDialog). The dialog module expects
   its parameter block 16-byte aligned; keep the static instance aligned. */
typedef struct {
    uint64_t size;
    uint8_t reserved[36];
    uint32_t magic;
} dlg_base_t;

typedef struct {
    dlg_base_t base;
    uint64_t size;
    int32_t mode, user;
    const char* url;
    void* callback;
    uint16_t width, height, x, y;
    uint32_t parts;
    uint16_t header_width, header_x, header_y, pad;
    uint32_t control;
    void* ime, *webview;
    uint32_t animation;
    uint8_t reserved[202];
    uint16_t tail;
} dlg_param_t;

typedef struct {
    int32_t result, pad;
    void* callback;
    uint8_t reserved[240];
} dlg_result_t;

_Static_assert(sizeof(dlg_base_t) == 48, "dialog base ABI size");
_Static_assert(sizeof(dlg_param_t) == 328, "dialog param ABI size");
_Static_assert(offsetof(dlg_param_t, url) == 64, "dialog param ABI url offset");
_Static_assert(offsetof(dlg_param_t, control) == 100, "dialog param ABI control offset");
_Static_assert(sizeof(dlg_result_t) == 256, "dialog result ABI size");

static int g_ready = 0;
static int g_owned = 0;
static int g_running = 0;
static int g_requested_close = 0;
static int g_last_status = -1;
static int g_error = 0;
static long long g_opened_ms = 0;
static char g_page[1200];
static dlg_param_t g_param __attribute__((aligned(16)));

static long long mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int browser_dialog_init(void) {
    if (g_ready) return 0;
    int load = sceSysmoduleLoadModule(0x00ab);
    logmsg("dialog: load module 0xab rc=0x%x", (unsigned)load);
    if (load != 0) return -1;
    int common = sceCommonDialogInitialize();
    logmsg("dialog: common init rc=0x%x", (unsigned)common);
    if (common != 0 && (unsigned)common != 0x80b80002u) return -1;
    int rc = sceWebBrowserDialogInitialize();
    logmsg("dialog: webbrowser init rc=0x%x", (unsigned)rc);
    g_ready = (rc == 0);
    return g_ready ? 0 : -1;
}

int browser_dialog_open(const char* url) {
    g_error = 0;
    if (!g_ready || g_owned || !url || (strncmp(url, "https://", 8) != 0 && strncmp(url, "http://", 7) != 0)) {
        return -1;
    }
    int user = -1;
    if (sceUserServiceGetForegroundUser(&user) != 0 || user < 0)
        if (sceUserServiceGetInitialUser(&user) != 0 || user < 0) {
            logmsg("dialog: no foreground user");
            return -1;
        }
    snprintf(g_page, sizeof g_page, "%s", url);
    memset(&g_param, 0, sizeof g_param);
    g_param.base.size = sizeof(dlg_base_t);
    g_param.base.magic = 0xc0d1a109u + (uint32_t)(uintptr_t)&g_param.base;
    g_param.size = sizeof(g_param);
    g_param.mode = 1;
    g_param.user = user;
    g_param.url = g_page;
    int rc = sceWebBrowserDialogOpen(&g_param);
    g_owned = (rc == 0);
    g_last_status = -1;
    g_running = 0;
    g_requested_close = 0;
    g_opened_ms = mono_ms();
    if (rc < 0) g_error = rc;
    logmsg("dialog: open '%s' rc=0x%x", g_page, (unsigned)rc);
    return g_owned ? 0 : -1;
}

int browser_dialog_status(void) {
    if (!g_owned) return 0;
    int state = sceWebBrowserDialogUpdateStatus();
    if (state < 0) g_error = state;
    if (state == 2) g_running = 1;
    int stopped = (state == 1 && (g_running || mono_ms() - g_opened_ms > 5000));
    if (state != g_last_status) {
        logmsg("dialog: status %d", state);
        g_last_status = state;
    }
    if (state <= 0 || state == 3 || stopped) {
        int ret = state;
        if (state == 3) {
            dlg_result_t res __attribute__((aligned(16)));
            memset(&res, 0, sizeof res);
            int rc = sceWebBrowserDialogGetResult(&res);
            logmsg("dialog: finished rc=0x%x result=0x%x", (unsigned)rc, (unsigned)res.result);
            if (rc < 0) g_error = rc;
            else if (rc == 0 && res.result < 0) g_error = res.result;
        }
        if (!g_requested_close) sceWebBrowserDialogClose();
        g_owned = 0;
        g_requested_close = 0;
        g_running = 0;
        g_page[0] = 0;
        if (stopped) return g_error < 0 ? g_error : 0;
        if (state == 3) return 3;
        if (state <= 0) return state < 0 ? state : 0;
        return ret;
    }
    return state;
}

int browser_dialog_running(void) { return g_owned && !g_requested_close; }
int browser_dialog_error(void) { return g_error; }

int browser_dialog_close(void) {
    if (!g_owned) return -1;
    int rc = sceWebBrowserDialogClose();
    if (rc == 0) g_requested_close = 1;
    logmsg("dialog: close rc=0x%x", (unsigned)rc);
    return rc;
}
