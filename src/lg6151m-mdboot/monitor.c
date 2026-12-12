/* lg6151m-mdboot monitor event helpers - vendor cci_mdinit loop, source-faithful.
 *
 * Everything here is decoded from the vendor binary (aarch64, 2026-11-12/13
 * annotations under _local/evidence/attended-vendor-first/raw/) and checked
 * against the kernel handlers in drivers/misc/mediatek/eccci/. The dispatch
 * table mirrors 00402bdc..00402f40 exactly; the deviations that remain are
 * recorded in the investigation doc.
 * Original code, MIT. */
#define _POSIX_C_SOURCE 200809L

#include "monitor.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

#define CCCI_MAGIC_NUM 0xFFFFFFFFu
#define CCI_MONITOR_CH_ID 0xF0000000u
#define DEVMAP_GET_ID _IOR(0x64, 1, unsigned int)

enum monitor_action monitor_decode(const struct ccci_msg *m)
{
    if (m == NULL)
        return MON_IGNORED;
    if (m->data[0] != CCCI_MAGIC_NUM || m->channel != CCI_MONITOR_CH_ID)
        return MON_IGNORED;
    switch (m->data[1]) {
    case CCCI_MD_MSG_FORCE_STOP_REQUEST: return MON_FORCE_STOP;
    case CCCI_MD_MSG_FLIGHT_STOP_REQUEST: return MON_FLIGHT_STOP;
    case CCCI_MD_MSG_FORCE_START_REQUEST: return MON_FORCE_START;
    case CCCI_MD_MSG_FLIGHT_START_REQUEST: return MON_FLIGHT_START;
    case CCI_MD_MSG_RESET_REQUEST: return MON_RESET_REQUEST;
    case CCCI_MD_MSG_EXCEPTION: return MON_EXCEPTION;
    case CCCI_MD_MSG_SEND_BATTERY_INFO: return MON_BATTERY;
    case CCCI_MD_MSG_STORE_NVRAM_MD_TYPE: return MON_STORE_MD_TYPE;
    case CCCI_MD_MSG_RANDOM_PATTERN: return MON_RANDOM_PATTERN;
    default: return MON_INVALID_MSG; /* the vendor logs this for 9 and others */
    }
}

uint32_t monitor_simlock_pattern(uint32_t id1, uint32_t id2)
{
    /* 4018b0: rev16 both halfwords in place. */
    uint32_t a = ((id1 & 0x00ff00ffu) << 8) | ((id1 >> 8) & 0x00ff00ffu);
    uint32_t b = ((id2 & 0x00ff00ffu) << 8) | ((id2 >> 8) & 0x00ff00ffu);
    /* 4019d0..4019ec: swap(a.b1, b.b0); swap(a.b2, b.b3) - little-endian. */
    unsigned char *pa = (unsigned char *)&a;
    unsigned char *pb = (unsigned char *)&b;
    unsigned char t;

    t = pa[1]; pa[1] = pb[0]; pb[0] = t;
    t = pa[2]; pa[2] = pb[3]; pb[3] = t;
    /* 401a08..401a10: xor, store. */
    return a ^ b;
}

int monitor_pattern_ids(const char *devmap, uint32_t *id1, uint32_t *id2)
{
    int fd;
    int rc = 0;

    if (!devmap || !id1 || !id2)
        return -1;
    fd = open(devmap, O_RDONLY);
    if (fd < 0)
        return -1;
    if (ioctl(fd, DEVMAP_GET_ID, id1) != 0)
        rc = -1;
    else if (ioctl(fd, DEVMAP_GET_ID, id2) != 0)
        rc = -1;
    close(fd);
    return rc;
}

int monitor_persist_md_type(const char *path, uint32_t md_type)
{
    char buf[32];
    ssize_t n;
    int f;
    long cur;

    if (!path)
        return -1;
    f = open(path, O_RDONLY);
    if (f >= 0) {
        n = read(f, buf, sizeof(buf) - 1);
        close(f);
        if (n > 0) {
            char *end = NULL;
            buf[n] = '\0';
            errno = 0;
            cur = strtol(buf, &end, 0);
            if (errno == 0 && end != buf && (uint32_t)cur == md_type)
                return 1;
        }
    }
    f = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (f < 0)
        return -1;
    snprintf(buf, sizeof(buf), "%u\n", (unsigned)md_type);
    n = write(f, buf, strlen(buf));
    close(f);
    return n > 0 ? 0 : -1;
}

/* Exact-token argv[0] match, never a substring scan: argv[0] must be
 * "ccci_fsd" or "<dir>/ccci_fsd" (judgment discipline applies to our own
 * tooling too). */
static int cmdline_first_token_is_ccci_fsd(const char *proc_root, const char *pid_dir)
{
    char path[256];
    char buf[512];
    ssize_t n;
    size_t len;
    int f;

    snprintf(path, sizeof(path), "%s/%s/cmdline", proc_root, pid_dir);
    f = open(path, O_RDONLY);
    if (f < 0)
        return 0;
    n = read(f, buf, sizeof(buf) - 1);
    close(f);
    if (n <= 0)
        return 0;
    buf[n] = '\0';
    len = strnlen(buf, (size_t)n); /* argv[0] runs to the first NUL */
    if (len < 8 || strncmp(buf + len - 8, "ccci_fsd", 8) != 0)
        return 0;
    return len == 8 || buf[len - 9] == '/';
}

int monitor_ensure_fsd(const char *proc_root, const char *fsd_path)
{
    DIR *d;
    struct dirent *de;

    if (!proc_root)
        proc_root = "/proc";
    d = opendir(proc_root);
    if (!d)
        return -1;
    while ((de = readdir(d)) != NULL) {
        if (!isdigit((unsigned char)de->d_name[0]))
            continue;
        if (cmdline_first_token_is_ccci_fsd(proc_root, de->d_name)) {
            closedir(d);
            return 1;
        }
    }
    closedir(d);

    if (!fsd_path || access(fsd_path, X_OK) != 0)
        return -1;
    /* Vendor 402004 spawns cci_fsd detached; the measured argv is
     * "ccci_fsd 0 0 100" (device ps, 2026-11-13). */
    {
        pid_t pid = fork();

        if (pid < 0)
            return -1;
        if (pid == 0) {
            char *argv[5];
            argv[0] = (char *)"ccci_fsd";
            argv[1] = (char *)"0";
            argv[2] = (char *)"0";
            argv[3] = (char *)"100";
            argv[4] = NULL;
            (void)setsid();
            execv(fsd_path, argv);
            _exit(127);
        }
        /* Reaped through SIGCHLD=SIG_IGN in the caller; no wait here so the
         * event loop is never blocked on a misbehaving child. */
        return 0;
    }
}
