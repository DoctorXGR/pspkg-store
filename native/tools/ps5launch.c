// Dev helper payload: (re)launches pspkg (PPSA99423) on the PS5 and
// brings it to the front. Works from an elfldr (port 9021) payload context.
//
//   prospero-clang -O2 ps5launch.c -lSceUserService -lSceSystemService -lSceSysmodule -lSceNet -o ps5launch.elf
//   (send ps5launch.elf to the console's elfldr on port 9021)
//
// sceLncUtilLaunchApp needs a populated 32-byte LncAppParam (size, user id from
// sceUserServiceGetForegroundUser, app_opt, crash_report, check_flag=0).
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>

int sceLncUtilLaunchApp(const char* titleId, const char** argv, void* param);
int sceLncUtilSetAppFocus(unsigned int appId, int focus);
int sceLncUtilKillApp(unsigned int appId);
int sceUserServiceInitialize(void* p);
int sceUserServiceGetForegroundUser(int* userId);

typedef struct {
    uint32_t size;
    int32_t user_id;
    uint32_t app_opt;
    uint64_t crash_report;
    uint64_t check_flag;
} lnc_nat_t;

int main(void) {
    sceUserServiceInitialize(0);
    int uid = -1;
    sceUserServiceGetForegroundUser(&uid);

    lnc_nat_t p;
    memset(&p, 0, sizeof p);
    p.size = sizeof p;
    p.user_id = uid;

    unsigned rc = (unsigned)sceLncUtilLaunchApp("PPSA99423", 0, &p);
    printf("launch rc=0x%x\n", rc);
    fflush(stdout);

    if (rc == 0x8094000cu) {
        /* already running: the app id is 0xa + 0x2000*n, newest highest */
        for (unsigned n = 16; n > 0; n--) {
            unsigned id = 0xau + 0x2000u * (n - 1);
            if ((unsigned)sceLncUtilKillApp(id) == 0) {
                printf("killed app 0x%x\n", id);
                break;
            }
        }
        sleep(2);
        rc = (unsigned)sceLncUtilLaunchApp("PPSA99423", 0, &p);
        printf("relaunch rc=0x%x\n", rc);
        fflush(stdout);
    }
    if (rc < 0x80000000u) {
        unsigned frc = (unsigned)sceLncUtilSetAppFocus(rc, 0);
        printf("focused 0x%x rc=0x%x\n", rc, frc);
    }
    return 0;
}
