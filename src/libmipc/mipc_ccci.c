/* libmipc CCCI sysfs helpers: modem boot state and netdev discovery.
 *
 * Original code, MIT. The boot state gate mirrors the vendor library check
 * (open /sys/kernel/ccci/boot, require prefix "md1:4"); see
 * docs/investigations/p5-modem.md.
 */
#define _POSIX_C_SOURCE 200809L

#include "mipc.h"

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define CCCI_BOOT_PATH "/sys/kernel/ccci/boot"

static int read_file(const char *path, char *out, size_t outsz)
{
    int fd;
    ssize_t n;

    if (out == NULL || outsz == 0) {
        return -1;
    }
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    n = read(fd, out, outsz - 1);
    close(fd);
    if (n < 0) {
        return -1;
    }
    out[n] = '\0';
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' ')) {
        out[--n] = '\0';
    }
    return 0;
}

int mipc_ccci_boot(char *out, size_t outsz)
{
    return read_file(CCCI_BOOT_PATH, out, outsz);
}

int mipc_ccci_parse_state(const char *text, const char *md, int *state)
{
    const char *p;
    size_t mdlen;

    if (text == NULL || md == NULL || state == NULL) {
        return -1;
    }
    mdlen = strlen(md);
    for (p = text; *p != '\0'; p++) {
        if (strncmp(p, md, mdlen) != 0) {
            continue;
        }
        if (p[mdlen] != ':') {
            continue;
        }
        {
            const char *q = p + mdlen + 1;
            int v = 0;
            int digits = 0;
            while (*q >= '0' && *q <= '9') {
                v = v * 10 + (*q - '0');
                q++;
                digits++;
            }
            if (digits == 0) {
                continue;
            }
            *state = v;
            return 0;
        }
    }
    return -1;
}

int mipc_ccci_md_ready(void)
{
    char buf[64];
    int state = -1;

    if (mipc_ccci_boot(buf, sizeof buf) != 0) {
        return 0;
    }
    if (mipc_ccci_parse_state(buf, "md1", &state) != 0) {
        return 0;
    }
    return state == 4 ? 1 : 0;
}

int mipc_ccci_netdevs(const char *prefix, char *out, size_t outsz)
{
    DIR *d;
    struct dirent *de;
    size_t used = 0;
    size_t plen;
    int count = 0;

    if (prefix == NULL || out == NULL || outsz == 0) {
        return -1;
    }
    plen = strlen(prefix);
    d = opendir("/sys/class/net");
    if (d == NULL) {
        return -1;
    }
    while ((de = readdir(d)) != NULL) {
        size_t n;

        if (strncmp(de->d_name, prefix, plen) != 0) {
            continue;
        }
        n = strlen(de->d_name) + 1;
        if (used + n > outsz) {
            break;
        }
        memcpy(out + used, de->d_name, n);
        used += n;
        count++;
    }
    closedir(d);
    if (used < outsz) {
        out[used] = '\0';
    }
    return count;
}
