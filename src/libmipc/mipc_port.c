/* libmipc port registry.
 *
 * Original code, MIT. The table below was recovered from the vendor
 * libmipc_msg.so .data port table (21 {name, dev} pairs, NULL terminated at
 * 0x20030) and matches the /dev/ttyCMIPC0..14 nodes the V5 kernel exports.
 * See docs/investigations/p5-modem.md.
 */
#define _POSIX_C_SOURCE 200809L

#include "mipc.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const struct mipc_port ports[] = {
    { "system",           "/dev/ttyCMIPC1",  1 },
    { "atcid",            "/dev/ttyCMIPC2",  2 },
    { "atci",             "/dev/ttyCMIPC2",  2 },
    { "netagent",         "/dev/ttyCMIPC3",  3 },
    { "mtk_agpsd",        "/dev/ttyCMIPC4",  4 },
    { "meta_tst",         "/dev/ttyCMIPC4",  4 },
    { "wwan",             "/dev/ttyCMIPC5",  5 },
    { "mipc_wan_cli",     "/dev/ttyCMIPC6",  6 },
    { "led_ctrld",        "/dev/ttyCMIPC7",  7 },
    { "dipcd",            "/dev/ttyCMIPC8",  8 },
    { "ratswitchd",       "/dev/ttyCMIPC8",  8 },
    { "ipfilter",         "/dev/ttyCMIPC9",  9 },
    { "thermal_core",     "/dev/ttyCMIPC9",  9 },
    { "mdlog_md_version", "/dev/ttyCMIPC9",  9 },
    { "mcf_cmd",          "/dev/ttyCMIPC9",  9 },
    { "lppe_service",     "/dev/ttyCMIPC9",  9 },
    { "mnld",             "/dev/ttyCMIPC9",  9 },
    { "telephony",        "/dev/ttyCMIPC10", 10 },
    { "netd",             "/dev/ttyCMIPC11", 11 },
    { "voice_server",     "/dev/ttyCMIPC12", 12 },
    { "sub_monitor",      "/dev/ttyCMIPC13", 13 },
};

/* Free-port probe order measured on the device (mipc_cellular v0.19): ports
 * held by another single-opener fail with EBUSY and are skipped. */
static const unsigned probe_order[] = { 11, 12, 8, 7, 6, 5, 4, 3, 0, 14, 13 };

size_t mipc_port_count(void)
{
    return sizeof ports / sizeof ports[0];
}

const struct mipc_port *mipc_port_at(size_t index)
{
    if (index >= mipc_port_count()) {
        return NULL;
    }
    return &ports[index];
}

const struct mipc_port *mipc_port_by_name(const char *name)
{
    if (name == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < mipc_port_count(); i++) {
        if (strcmp(ports[i].name, name) == 0) {
            return &ports[i];
        }
    }
    return NULL;
}

const struct mipc_port *mipc_port_by_index(unsigned index)
{
    for (size_t i = 0; i < mipc_port_count(); i++) {
        if (ports[i].index == index) {
            return &ports[i];
        }
    }
    return NULL;
}

size_t mipc_port_probe_order(const unsigned **order)
{
    if (order != NULL) {
        *order = probe_order;
    }
    return sizeof probe_order / sizeof probe_order[0];
}

int mipc_port_devname(unsigned index, char *out, size_t outsz)
{
    int n;

    if (out == NULL || outsz == 0 || index >= MIPC_MAX_PORTS) {
        return -1;
    }
    n = snprintf(out, outsz, "/dev/ttyCMIPC%u", index);
    if (n < 0 || (size_t)n >= outsz) {
        return -1;
    }
    return 0;
}

int mipc_port_exists(unsigned index)
{
    char dev[32];
    struct stat st;

    if (mipc_port_devname(index, dev, sizeof dev) != 0) {
        return 0;
    }
    if (stat(dev, &st) != 0) {
        return 0;
    }
    return S_ISCHR(st.st_mode) ? 1 : 0;
}

static int scan_fd_dir(const char *dir, int pid, struct mipc_holder *out, size_t max,
                       size_t *found)
{
    DIR *d = opendir(dir);
    struct dirent *de;
    int hits = 0;

    if (d == NULL) {
        return 0;
    }
    while ((de = readdir(d)) != NULL) {
        char path[320];
        char target[64];
        ssize_t n;

        if (de->d_name[0] == '.') {
            continue;
        }
        if (snprintf(path, sizeof path, "%s/%s", dir, de->d_name) >= (int)sizeof path) {
            continue;
        }
        n = readlink(path, target, sizeof target - 1);
        if (n <= 0) {
            continue;
        }
        target[n] = '\0';
        {
            unsigned port;
            if (sscanf(target, "/dev/ttyCMIPC%u", &port) != 1 || port >= MIPC_MAX_PORTS) {
                continue;
            }
            if (*found < max) {
                out[*found].pid = pid;
                out[*found].port = port;
            }
            (*found)++;
            hits++;
        }
    }
    closedir(d);
    return hits;
}

int mipc_port_holders(struct mipc_holder *out, size_t max, size_t *count)
{
    DIR *proc;
    struct dirent *de;
    size_t found = 0;

    if (count == NULL) {
        return -1;
    }
    *count = 0;
    proc = opendir("/proc");
    if (proc == NULL) {
        return -1;
    }
    while ((de = readdir(proc)) != NULL) {
        char dir[64];
        int pid = 0;
        size_t i = 0;

        if (de->d_name[0] < '0' || de->d_name[0] > '9') {
            continue;
        }
        for (i = 0; de->d_name[i] != '\0'; i++) {
            if (de->d_name[i] < '0' || de->d_name[i] > '9') {
                break;
            }
            pid = pid * 10 + (de->d_name[i] - '0');
        }
        if (de->d_name[i] != '\0' || pid <= 0) {
            continue;
        }
        if (snprintf(dir, sizeof dir, "/proc/%d/fd", pid) >= (int)sizeof dir) {
            continue;
        }
        (void)scan_fd_dir(dir, pid, out, max, &found);
    }
    closedir(proc);
    *count = found > max ? max : found;
    return (int)found;
}

int mipc_port_enumerate(unsigned *found, size_t max, size_t *count)
{
    size_t n = 0;

    if (found == NULL || count == NULL) {
        return -1;
    }
    for (unsigned i = 0; i < MIPC_MAX_PORTS; i++) {
        int fd;
        char dev[32];

        if (mipc_port_devname(i, dev, sizeof dev) != 0) {
            continue;
        }
        /* Probing by open matches the vendor client semantics: a port already
         * held by another single opener reports EBUSY and is not listed. A
         * free port is closed immediately, which the evidence says is safe. */
        fd = open(dev, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }
        close(fd);
        if (n < max) {
            found[n] = i;
        }
        n++;
    }
    *count = n > max ? max : n;
    return 0;
}
