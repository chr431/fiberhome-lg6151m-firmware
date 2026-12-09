/* probe_fake_hostapd - a stand-in for hostapd's control interface.
 *
 * v5probe's wifi leg talks to <dir>/<bss> on a unix datagram socket. This
 * binds one such path and answers STATUS with a canned ENABLED reply, so the
 * host test can prove the client side without hostapd or a radio
 * (tests/unit/c/run_probe_tests.sh). Original code, MIT.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    struct sockaddr_un sa;
    static char reply[512];
    int fd;
    int rounds;
    int sent = 0;

    if (argc < 3) {
        fprintf(stderr, "usage: %s <socket> <rounds> [num_sta]\n", argv[0]);
        return 2;
    }
    rounds = atoi(argv[2]);
    snprintf(reply, sizeof(reply),
             "state=ENABLED\nphy=phy0\nnum_sta[0]=%s\nbss[0]=y\n\n",
             argc > 3 ? argv[3] : "1");
    fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0) {
        return 1;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (strlen(argv[1]) >= sizeof(sa.sun_path)) {
        return 1;
    }
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", argv[1]);
    unlink(sa.sun_path);
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        perror("bind");
        return 1;
    }
    while (sent < rounds) {
        struct sockaddr_un from;
        socklen_t fromlen = sizeof(from);
        char buf[256];
        ssize_t got = recvfrom(fd, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&from,
                               &fromlen);

        if (got <= 0) {
            continue;
        }
        buf[got] = '\0';
        if (strncmp(buf, "STATUS", 6) == 0) {
            (void)!sendto(fd, reply, strlen(reply), 0, (struct sockaddr *)&from, fromlen);
            sent++;
        }
    }
    unlink(sa.sun_path);
    close(fd);
    return 0;
}
