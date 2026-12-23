// Dev helper payload: kills pspkg (PPSA99423) on the PS5 when it is running.
#include <stdio.h>
#include <string.h>

int sceLncUtilKillApp(unsigned int appId);

int main(void) {
    int killed = 0;
    for (unsigned n = 16; n > 0; n--) {
        unsigned id = 0xau + 0x2000u * (n - 1);
        unsigned rc = (unsigned)sceLncUtilKillApp(id);
        if (rc == 0) {
            printf("killed app 0x%x\n", id);
            killed = 1;
            break;
        }
    }
    if (!killed) printf("no running app to kill\n");
    fflush(stdout);
    return 0;
}
