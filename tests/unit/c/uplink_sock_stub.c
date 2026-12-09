/* uplink_sock_stub - the engine's socket, for a runner's verb to talk to.
 *
 * Listens on SOCK and answers every line it is sent, on the same connection:
 * "OK", "ERR no trial" when started with "err", or nothing at all when started
 * with "mute" - an engine that took the line and went silent. Each line is
 * written to LOG first, so a suite can judge what the verb asked. It serves
 * until it is killed; a venue that needs no engine points the verb at a path
 * nobody listens on.
 *
 * Usage: uplink_sock_stub SOCK LOG [err|mute]
 * Original code, MIT (a test fixture).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static void log_line(const char *path, const char *text, size_t len)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);

    if (fd >= 0) {
        while (len > 0) {
            ssize_t n = write(fd, text, len);

            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
            text += n;
            len -= (size_t)n;
        }
        close(fd);
    }
}

int main(int argc, char **argv)
{
    struct sockaddr_un un;
    const char *reply;
    int lfd, mute;

    if (argc < 3) {
        fprintf(stderr, "usage: uplink_sock_stub SOCK LOG [err]\n");
        return 2;
    }
    mute = argc > 3 && strcmp(argv[3], "mute") == 0;
    reply = argc > 3 && strcmp(argv[3], "err") == 0 ? "ERR no trial\n" : "OK\n";
    lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (lfd < 0) {
        return 1;
    }
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    snprintf(un.sun_path, sizeof(un.sun_path), "%s", argv[1]);
    (void)unlink(un.sun_path);
    if (bind(lfd, (struct sockaddr *)&un, sizeof(un)) != 0 || listen(lfd, 4) != 0) {
        perror("uplink_sock_stub");
        return 1;
    }
    printf("listening\n");
    fflush(stdout);
    for (;;) {
        int fd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
        char line[256];
        size_t n = 0;

        if (fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            return 1;
        }
        while (n < sizeof(line) - 1) {
            char ch;
            ssize_t k = read(fd, &ch, 1);

            if (k <= 0 || ch == '\n') {
                break;
            }
            line[n++] = ch;
        }
        line[n++] = '\n';
        log_line(argv[2], line, n);
        if (mute) {
            /* The silent engine: the line is taken and nothing comes back,
             * until the one who asked gives up and closes. */
            while (read(fd, line, sizeof(line)) > 0) {
                ;
            }
        } else {
            (void)!write(fd, reply, strlen(reply));
        }
        close(fd);
    }
}
