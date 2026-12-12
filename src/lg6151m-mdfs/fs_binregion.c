/* lg6151m-mdfs - the NVRAM bin region. Original code, MIT.
 *
 * Read out of the vendor's own artifacts on 2026-11-14, not guessed:
 *
 *  - libnvram.so NVM_CheckData_OneFile opens /mnt/vendor/nvdata/AllMap, reads
 *    three words, and accepts the pair only when word 0 equals its own
 *    checksum of AllFile xored with AllFile's length; otherwise it answers 0,
 *    which the daemon turns into -18.
 *  - libnvram.so NVM_RestoreFromFiles_OneFile matches the requested file name
 *    against the map's 140-byte entries, lseeks AllFile to the entry's start,
 *    reads its size, and writes those bytes into the record with
 *    open_file_with_dirs(path, O_RDWR|O_CREAT|O_TRUNC, 0660).
 *  - The map's paths are absolute, so the daemon's own resolution is what the
 *    lookup compares.
 *
 * The vendor's outer NVM_RestoreFromBinRegion_OneFile materialises AllMap and
 * AllFile from /dev/block/nvram (mmcblk0p13) first. On this board that
 * partition holds the same map at offset 12 and the same data at offset
 * 131,072, byte for byte (13,582,871 bytes compared, 0 differences), so the
 * copy read here and the one the vendor would rebuild are the same bytes:
 * _local/evidence/2026-11-14-cell-restore/nvdata/.
 */
#define _POSIX_C_SOURCE 200809L

#include "fs_binregion.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHUNK (64u * 1024u)

static char g_dir[256] = "/mnt/vendor/nvdata";

void fs_binregion_set_dir(const char *dir)
{
    if (dir == NULL || dir[0] == '\0') {
        snprintf(g_dir, sizeof g_dir, "%s", "/mnt/vendor/nvdata");
        return;
    }
    snprintf(g_dir, sizeof g_dir, "%s", dir);
}

const char *fs_binregion_dir(void)
{
    return g_dir;
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static int read_at(int fd, uint8_t *buf, size_t len, off_t off)
{
    size_t got = 0;

    while (got < len) {
        ssize_t n = pread(fd, buf + got, len - got, off + (off_t)got);

        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            return -1;
        got += (size_t)n;
    }
    return 0;
}

static int write_all(int fd, const uint8_t *buf, size_t len)
{
    size_t put = 0;

    while (put < len) {
        ssize_t n = write(fd, buf + put, len - put);

        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        put += (size_t)n;
    }
    return 0;
}

/* The vendor's own checksum (libnvram.so 0x00104050), word for word: the first
 * 32-bit word is xored, the second added, and so on; the file's trailing one to
 * three bytes are a zero-extended word that is added. The caller then xors the
 * length, which is what the map's first word commits to. */
uint32_t fs_binregion_checksum(int fd, uint32_t *ok)
{
    static uint8_t buf[CHUNK];
    uint32_t acc = 0;
    int add = 0;               /* the vendor's first pass is the xor one */
    off_t off = 0;

    if (ok != NULL)
        *ok = 0;
    for (;;) {
        ssize_t n = pread(fd, buf, sizeof buf, off);
        uint32_t words;
        uint32_t i;

        if (n < 0) {
            if (errno == EINTR)
                continue;
            return 0;
        }
        if (n == 0)
            break;
        words = (uint32_t)n / 4u;
        for (i = 0; i < words; i++) {
            uint32_t w = rd32(buf + i * 4u);

            if (add)
                acc += w;
            else
                acc ^= w;
            add = !add;
        }
        off += (off_t)(words * 4u);
        if ((uint32_t)n % 4u != 0u) {
            uint8_t tail[4] = { 0, 0, 0, 0 };

            memcpy(tail, buf + words * 4u, (size_t)((uint32_t)n % 4u));
            acc += rd32(tail);
            off += (off_t)((uint32_t)n % 4u);
            break;
        }
    }
    if (ok != NULL)
        *ok = 1;
    return acc;
}

void fs_binregion_close(struct fs_binregion *br)
{
    if (br == NULL)
        return;
    if (br->map_fd >= 0)
        (void)close(br->map_fd);
    if (br->file_fd >= 0)
        (void)close(br->file_fd);
    br->map_fd = -1;
    br->file_fd = -1;
}

int fs_binregion_open(struct fs_binregion *br, const char *map_path,
                      const char *file_path)
{
    static uint8_t hdr[FS_BINREGION_HDR];
    struct stat mst;
    struct stat fst;
    uint32_t ok = 0;
    uint32_t cs;

    if (br == NULL || map_path == NULL || file_path == NULL)
        return -1;
    br->map_fd = -1;
    br->file_fd = -1;
    br->entries = 0;
    br->file_size = 0;
    br->checksum = 0;
    br->map_fd = open(map_path, O_RDONLY);
    if (br->map_fd < 0)
        return -1;
    br->file_fd = open(file_path, O_RDONLY);
    if (br->file_fd < 0 || fstat(br->map_fd, &mst) != 0 ||
        fstat(br->file_fd, &fst) != 0) {
        fs_binregion_close(br);
        return -1;
    }
    if (mst.st_size < (off_t)FS_BINREGION_HDR ||
        (uint64_t)(mst.st_size - (off_t)FS_BINREGION_HDR) % FS_BINREGION_ENTRY != 0u ||
        fst.st_size < 0 || (uint64_t)fst.st_size > 0xFFFFFFFFu) {
        fs_binregion_close(br);
        return -1;
    }
    br->entries = (uint32_t)(((uint64_t)mst.st_size - FS_BINREGION_HDR) /
                             FS_BINREGION_ENTRY);
    br->file_size = (uint32_t)fst.st_size;
    if (read_at(br->map_fd, hdr, sizeof hdr, 0) != 0) {
        fs_binregion_close(br);
        return -1;
    }
    br->checksum = rd32(hdr);
    cs = fs_binregion_checksum(br->file_fd, &ok);
    if (!ok || (cs ^ br->file_size) != br->checksum) {
        fs_binregion_close(br);
        return -1;
    }
    return 0;
}

int fs_binregion_find(struct fs_binregion *br, const char *path,
                      struct fs_binregion_entry *out)
{
    uint8_t e[FS_BINREGION_ENTRY];
    uint32_t i;

    if (br == NULL || path == NULL || out == NULL || br->map_fd < 0)
        return -1;
    for (i = 0; i < br->entries; i++) {
        off_t at = (off_t)FS_BINREGION_HDR + (off_t)i * (off_t)FS_BINREGION_ENTRY;
        size_t n;
        int terminated = 0;

        if (read_at(br->map_fd, e, sizeof e, at) != 0)
            return -1;
        for (n = 0; n < FS_BINREGION_PATH; n++) {
            if (e[12u + n] == 0u) {
                terminated = 1;
                break;
            }
        }
        if (!terminated)
            continue;
        if (strcmp((const char *)e + 12, path) != 0)
            continue;
        out->type = rd32(e);
        out->start = rd32(e + 4);
        out->size = rd32(e + 8);
        memcpy(out->path, e + 12, FS_BINREGION_PATH);
        return 0;
    }
    return -1;
}

/* Whether path already holds these bytes. A file that does not exist yet, or
 * has another length, is a mismatch, not an error. */
static int same_content(const char *path, const uint8_t *bytes, uint32_t len)
{
    static uint8_t buf[CHUNK];
    struct stat st;
    uint32_t off = 0;
    int fd;

    fd = open(path, O_RDONLY);
    if (fd < 0)
        return 0;
    if (fstat(fd, &st) != 0 || st.st_size != (off_t)len) {
        (void)close(fd);
        return 0;
    }
    while (off < len) {
        size_t want = len - off < (uint32_t)sizeof buf ? (size_t)(len - off)
                                                       : sizeof buf;
        ssize_t n = read(fd, buf, want);

        if (n <= 0 || memcmp(buf, bytes + off, (size_t)n) != 0) {
            (void)close(fd);
            return 0;
        }
        off += (uint32_t)n;
    }
    (void)close(fd);
    return 1;
}

/* The region is validated once per file identity, not once per request: a
 * restore that arrives while the modem is booting must not spend 13.5 MB of
 * eMMC reads inside a request it is being timed on. The vendor's own restore
 * took 1.06 s on this board; this daemon answers one from the cache. */
static struct fs_binregion g_cache;
static int g_cache_valid;
static char g_cache_dir[256];
static struct stat g_cache_map;
static struct stat g_cache_file;

static int same_file(const struct stat *a, const struct stat *b)
{
    return a->st_ino == b->st_ino && a->st_size == b->st_size &&
           a->st_mtim.tv_sec == b->st_mtim.tv_sec &&
           a->st_mtim.tv_nsec == b->st_mtim.tv_nsec;
}

static struct fs_binregion *region_get(const char *map_path,
                                       const char *file_path)
{
    struct stat ms;
    struct stat fs;

    if (stat(map_path, &ms) != 0 || stat(file_path, &fs) != 0)
        return NULL;
    if (g_cache_valid && strcmp(g_cache_dir, g_dir) == 0 &&
        same_file(&ms, &g_cache_map) && same_file(&fs, &g_cache_file))
        return &g_cache;
    if (g_cache_valid) {
        fs_binregion_close(&g_cache);
        g_cache_valid = 0;
    }
    if (fs_binregion_open(&g_cache, map_path, file_path) != 0)
        return NULL;
    g_cache_map = ms;
    g_cache_file = fs;
    snprintf(g_cache_dir, sizeof g_cache_dir, "%s", g_dir);
    g_cache_valid = 1;
    return &g_cache;
}

int fs_binregion_restore(const char *path, char *why, size_t whycap, int *wrote)
{
    struct fs_binregion *br;
    struct fs_binregion_entry e;
    char map_path[512];
    char file_path[512];
    uint8_t *bytes = NULL;
    int rc = -1;

    if (wrote != NULL)
        *wrote = 0;
    if (path == NULL) {
        if (why != NULL)
            snprintf(why, whycap, "%s", "no path");
        return -1;
    }
    snprintf(map_path, sizeof map_path, "%s/AllMap", g_dir);
    snprintf(file_path, sizeof file_path, "%s/AllFile", g_dir);
    br = region_get(map_path, file_path);
    if (br == NULL) {
        if (why != NULL)
            snprintf(why, whycap, "%s",
                     "BinRegion is empty or its checksum does not hold");
        return -1;
    }
    if (fs_binregion_find(br, path, &e) != 0) {
        if (why != NULL)
            snprintf(why, whycap, "%s", "the bin region does not name it");
        rc = -2;
        goto out;
    }
    if (e.size == 0u || e.size > FS_BINREGION_MAX ||
        (uint64_t)e.start + (uint64_t)e.size > (uint64_t)br->file_size) {
        if (why != NULL)
            snprintf(why, whycap, "%s", "its map entry is outside AllFile");
        rc = -2;
        goto out;
    }
    bytes = malloc(e.size);
    if (bytes == NULL) {
        if (why != NULL)
            snprintf(why, whycap, "%s", "no memory for the record");
        rc = -3;
        goto out;
    }
    if (read_at(br->file_fd, bytes, e.size, (off_t)e.start) != 0) {
        if (why != NULL)
            snprintf(why, whycap, "%s", "bin region read error");
        rc = -3;
        goto out;
    }
    /* The write is unconditional on purpose. The vendor's
     * NVM_RestoreFromFiles_OneFile truncates and rewrites the file on every
     * restore, so a record that already holds the same bytes still gets a new
     * mtime and ctime; skipping the write when the bytes match would be an
     * optimisation on the one operation the modem's record tree keys on, and
     * the price of not doing it is 224 bytes of eMMC. */
    {
        int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0660);

        if (fd < 0) {
            if (why != NULL)
                snprintf(why, whycap, "cannot create: %s", strerror(errno));
            rc = -3;
            goto out;
        }
        if (write_all(fd, bytes, e.size) != 0 || fsync(fd) != 0) {
            if (why != NULL)
                snprintf(why, whycap, "write error: %s", strerror(errno));
            (void)close(fd);
            rc = -3;
            goto out;
        }
        (void)close(fd);
    }
    if (!same_content(path, bytes, e.size)) {
        if (why != NULL)
            snprintf(why, whycap, "%s", "the bytes did not read back");
        rc = -3;
        goto out;
    }
    if (wrote != NULL)
        *wrote = 1;
    if (why != NULL)
        snprintf(why, whycap, "restored %u bytes", e.size);
    rc = 0;
out:
    free(bytes);
    return rc;
}
