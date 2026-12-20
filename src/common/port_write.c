/* A bounded write to the CCCI port, shared by both responders. Original code, MIT. */
#define _POSIX_C_SOURCE 200809L

#include "port_write.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <time.h>
#include <unistd.h>

static long mono_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (long)ts.tv_sec * 1000L + (long)(ts.tv_nsec / 1000000L);
}

size_t port_write_bounded(int fd, const uint8_t *buf, size_t len,
                          int timeout_ms)
{
    size_t done = 0;
    long deadline;
    int flags;

    if (fd < 0 || buf == NULL)
        return 0;
    flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0)
        return 0;
    if ((flags & O_NONBLOCK) == 0 &&
        fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
        return 0;
    deadline = mono_ms() + (timeout_ms > 0 ? (long)timeout_ms : 0L);
    while (done < len) {
        ssize_t n = write(fd, buf + done, len - done);

        if (n > 0) {
            done += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd p;
            long left = deadline - mono_ms();

            if (left <= 0)
                break;
            p.fd = fd;
            p.events = POLLOUT;
            p.revents = 0;
            int pr = poll(&p, 1, (int)left);
            if (pr < 0 && errno == EINTR)
                continue;
            if (pr <= 0)
                break;
            continue;
        }
        break;
    }
    if ((flags & O_NONBLOCK) == 0)
        (void)fcntl(fd, F_SETFL, flags);
    return done;
}
