// The title's libc rejects fcntl(F_SETFD, FD_CLOEXEC) with EINVAL, which makes
// libcurl fail every socket ("fcntl set CLOEXEC: Invalid argument"). PS5 has
// no exec, so CLOEXEC is meaningless: accept it locally and forward every
// other command to the real libc fcntl. Routed here with --wrap=fcntl.
#include <stdarg.h>
#include <fcntl.h>

extern int __real_fcntl(int fd, int cmd, ...);

int __wrap_fcntl(int fd, int cmd, ...) {
    va_list ap;
    va_start(ap, cmd);
    unsigned long arg = va_arg(ap, unsigned long);
    va_end(ap);
    if (cmd == F_SETFD) return 0;
    if (cmd == F_GETFD) return 0;
    return __real_fcntl(fd, cmd, arg);
}
