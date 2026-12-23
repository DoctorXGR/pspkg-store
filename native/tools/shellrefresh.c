// Dev helper payload: restarts SceShellUI so it re-reads app.db / title art.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/user.h>

int main(void) {
    size_t size = 0;
    int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    if (sysctl(mib, 4, NULL, &size, NULL, 0) != 0 || !size) {
        printf("sysctl size failed\n");
        return 1;
    }
    unsigned char* mem = calloc(1, size);
    if (!mem) return 1;
    size_t got = size;
    if (sysctl(mib, 4, mem, &got, NULL, 0) != 0) {
        printf("sysctl read failed\n");
        free(mem);
        return 1;
    }
    int n = 0;
    for (size_t off = 0; off < got;) {
        int len = 0;
        memcpy(&len, mem + off, 4);
        if (len < 4 || (size_t)len > got - off) break;
        struct kinfo_proc kp;
        memset(&kp, 0, sizeof kp);
        size_t cp = (size_t)len < sizeof kp ? (size_t)len : sizeof kp;
        memcpy(&kp, mem + off, cp);
        off += (size_t)len;
        if (strcmp(kp.ki_comm, "SceShellUI") == 0) {
            int rc = kill(kp.ki_pid, SIGKILL);
            printf("kill SceShellUI pid=%d rc=%d\n", kp.ki_pid, rc);
            n++;
        }
    }
    free(mem);
    if (!n) printf("SceShellUI not found\n");
    fflush(stdout);
    return 0;
}
