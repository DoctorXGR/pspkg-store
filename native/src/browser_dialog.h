// In-app PS5 WebBrowserDialog (the console's browser window overlay).
// Public ABI as documented by the ps5-homebrew community; same flow Orbit Store
// uses for provider pages (common dialog init + WebBrowserDialog open/status/close).
#pragma once
#include <stdint.h>

int browser_dialog_init(void);
int browser_dialog_open(const char* url);
int browser_dialog_status(void); /* <=0 closed/error, 1 loading, 2 running, 3 finished */
int browser_dialog_running(void);
int browser_dialog_close(void);
int browser_dialog_error(void);
