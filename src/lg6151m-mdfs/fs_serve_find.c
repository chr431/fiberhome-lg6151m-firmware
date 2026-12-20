/* lg6151m-mdfs - DOS attributes, timestamps, and find/detail handlers. Original code, MIT. */
#define _POSIX_C_SOURCE 200809L

#include "fs_serve_internal.h"

#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>

#include "lg_ccci.h"

static struct fs_find find_tab[FS_FIND_HANDLES];

void fs_find_reset(void)
{
    unsigned i;

    for (i = 0; i < FS_FIND_HANDLES; i++) {
        if (find_tab[i].stream != NULL)
            closedir(find_tab[i].stream);
        find_tab[i].stream = NULL;
    }
}


/* What the vendor calls a path's attribute (FUN_004082ac over FUN_004081a0 and
 * FUN_00408238): the read-only bit for a path whose permission bits are read
 * bits (0444's 0x124) and nothing else - so 0444 is 1 and 0644, which has the
 * owner's write bit, is 0 - and the directory bit 0x10 beside it. A stat that
 * fails answers the errno table's code. */
static uint32_t path_attribute(const char *path)
{
    struct stat st;
    uint32_t attr;

    if (stat(path, &st) != 0)
        return fs_errno_code(errno);
    attr = ((st.st_mode & 0x124u) != 0u && (st.st_mode & 0xDBu) == 0u) ? 1u : 0u;
    if ((st.st_mode & 0x4000u) != 0u)
        attr |= 0x10u;
    return attr;
}

/* FUN_00408300 (EntryLinuxToDos) packs a struct tm into one word per stamp, and
 * two of its details are its own rather than DOS's: the month field holds the
 * day of month again (bits 21-24 take tm_mday, not tm_mon) and the seconds are
 * masked, not halved. Both are kept as they are - an entry the modem can diff
 * against the vendor's is worth more than a correct one. The vendor asks
 * localtime(); its rootfs carries no zone, so that is UTC. */
static uint32_t dos_stamp(time_t t)
{
    struct tm tv;
    uint32_t v;

    if (gmtime_r(&t, &tv) == NULL)
        return 0;
    v = (uint32_t)(tv.tm_sec & 0x1f);
    v |= (uint32_t)(tv.tm_min & 0x3f) << 5;
    v |= (uint32_t)(tv.tm_hour & 0x1f) << 11;
    v |= (uint32_t)(tv.tm_mday & 0x1f) << 16;
    v |= (uint32_t)(tv.tm_mday & 0x0f) << 21;
    v |= (uint32_t)(tv.tm_year - 80) << 25;
    return v;
}

/* The 52-byte entry of a listing reply, zeroed first as FUN_00408300 zeroes
 * it: the attribute at +0x0b, the access stamp at +0x0e, the modification
 * stamp at +0x16, the size at +0x1c. A path that will not stat stays zero -
 * the vendor reads its stack there. */
#define FS_DOS_ENTRY 52u

static void dos_entry(uint8_t *e, const char *path)
{
    struct stat st;
    uint32_t attr;

    memset(e, 0, FS_DOS_ENTRY);
    if (stat(path, &st) != 0) {
        SAY("mdfs.find stat fail %s: %s\n", path, strerror(errno));
        return;
    }
    attr = path_attribute(path);
    e[0x0b] = (uint8_t)attr;
    lg_ccci_wr32(e + 0x0e, dos_stamp(st.st_atime));
    lg_ccci_wr32(e + 0x16, dos_stamp(st.st_mtime));
    lg_ccci_wr32(e + 0x1c, (uint32_t)st.st_size);
}

/* FUN_00408ca4: the entry's name in UTF-16LE, "/" written as "\\", at most
 * `max` units and a terminator after them - and a name that reaches the limit
 * gives its last unit up to the terminator. Returns the count the caller puts
 * on the wire, so the packet is (n + 1) * 2 bytes and nothing is a packet of
 * zero. */
static size_t name_utf16(const char *name, uint32_t max, uint8_t *out, size_t cap)
{
    size_t i;
    size_t n = 0;

    while (name[n] != '\0' && (uint32_t)n < max)
        n++;
    if ((n + 1u) * 2u > cap)
        return 0;
    for (i = 0; i < n; i++) {
        out[2u * i] = (uint8_t)(name[i] == '/' ? '\\' : name[i]);
        out[2u * i + 1u] = 0;
    }
    out[2u * n] = 0;
    out[2u * n + 1u] = 0;
    if (n != 0u && (uint32_t)n == max) {
        out[2u * (n - 1u)] = 0;
        out[2u * (n - 1u) + 1u] = 0;
    }
    return n;
}

/* FUN_0040acf4: `*` and `?`, case-sensitive, the whole name. */
static int wild_match(const char *p, const char *s)
{
    if (*p == '*')
        return wild_match(p + 1, s) || (*s != '\0' && wild_match(p, s + 1));
    if (*p == '?')
        return *s != '\0' && wild_match(p + 1, s + 1);
    if (*p == '\0')
        return *s == '\0';
    return *s == *p && wild_match(p + 1, s + 1);
}

/* One request's path: the converted name, and the host path it resolves to.
 * Returns 0 when both are had, -19 when no row of the root table holds the
 * drive - the vendor's "file path not find" arm of every one of these ops. */
static int query_path(const uint8_t *a, uint32_t la, char *modem, char *path)
{
    int got;

    modem[0] = '\0';
    got = fs_convert_name(a, la, modem, FS_NAME_MAX);
    if ((got < 0 && modem[0] == '\0') || fs_path_resolve(modem, path, FS_NAME_MAX) != 0)
        return -19;
    return 0;
}

/* The listing reply both find ops send: the code, the entry, the name. On a
 * refusal the entry is the zeroed one, as in every refusal the vendor's frames
 * show (2026-11-15, four FindFirst on directories that were not mounted). */
static size_t find_reply(uint8_t *reply, size_t cap, uint32_t slot, uint32_t op_id,
                         int32_t code, const uint8_t *entry, size_t name_len,
                         const uint8_t *name)
{
    struct fs_packet pk[3];
    uint8_t word[4];

    lg_ccci_wr32(word, (uint32_t)code);
    pk[0].len = 4;
    pk[0].data = word;
    pk[1].len = FS_DOS_ENTRY;
    pk[1].data = entry;
    pk[2].len = (uint32_t)name_len;
    pk[2].data = name_len != 0u ? name : NULL;
    return fs_reply_packets(reply, cap, slot, op_id, pk, 3);
}

/* The next entry of `f` that matches - the vendor's readdir loop in both find
 * ops. "." and ".." are skipped, the name must match the handle's pattern, and
 * the path's attribute must carry every bit of `need` and none of `mask`
 * (bytes, as the vendor compares them: an entry that vanished between the
 * readdir and the stat is listed with the errno code in the attribute byte).
 * Fills `full` (the entry's path) and, when `entry` is not NULL, the entry and
 * the name packet from it. Returns 1 on a match, 0 at the end of the listing,
 * -49 when the joined name would not fit. */
static int find_next_entry(struct fs_find *f, char *full, uint8_t *entry,
                           uint8_t *name, size_t *name_len, uint32_t max)
{
    struct dirent *de;
    uint8_t fa;
    size_t dl = strlen(f->dir);
    size_t nl;

    while ((de = readdir(f->stream)) != NULL) {
        nl = strlen(de->d_name);
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
            continue;
        if (!wild_match(f->pattern, de->d_name))
            continue;
        if (dl + 1u + nl + 1u > FS_NAME_MAX)
            return -49;
        memcpy(full, f->dir, dl);
        full[dl] = '/';
        memcpy(full + dl + 1u, de->d_name, nl + 1u);
        fa = (uint8_t)path_attribute(full);
        if ((f->need & (uint8_t)(fa ^ 0xffu)) != 0u || (f->mask & fa) != 0u)
            continue;
        if (entry != NULL) {
            size_t n = name_utf16(de->d_name, max, name, 2u * FS_NAME_MAX);

            dos_entry(entry, full);
            /* +0x0c is the caller's, not the entry builder's: 1 while the whole
             * name fitted in the length the modem asked for */
            entry[0x0c] = (strlen(de->d_name) < max) ? 1u : 0u;
            *name_len = (n != 0u) ? (n + 1u) * 2u : 0u;
        }
        return 1;
    }
    return 0;
}

/* 0x1010 GetAttributes: one UTF-16 path, and the attribute word is the whole
 * reply. Asked 27 times in one healthy vendor boot - nine RAWOTA names under
 * each of three directories - and once for the directory `T:\mtk_default`. */
size_t fs_serve_get_attr(struct pkt_iter it, uint8_t *reply, size_t cap,
                             uint32_t slot)
{
    static char modem[FS_NAME_MAX];
    static char path[FS_NAME_MAX];
    const uint8_t *a;
    uint32_t la;
    struct fs_packet out[1];
    uint8_t code[4];
    int32_t ret;

    if (fs_pkt_next(&it, &a, &la) != 0 || query_path(a, la, modem, path) != 0)
        ret = -19;
    else
        ret = (int32_t)path_attribute(path);
    SAY("mdfs.getattr name=%s -> %d\n", modem, (int)ret);
    lg_ccci_wr32(code, (uint32_t)ret);
    out[0].len = 4;
    out[0].data = code;
    return fs_reply_packets(reply, cap, slot, 0x1010u, out, 1);
}

/* 0x1012 FindFirst: four packets - the pattern in UTF-16, the attribute byte
 * every listed entry must have, the byte it must not have, and the name length
 * the modem has room for (measured 2026-11-30 on the running box:
 * `T:\misc_data\cacerts\tls\*.*`, 1, 0, 0x80). The pattern's last separator
 * splits it: everything before is the directory to read, everything after is
 * matched against each name. A match takes the lowest free handle of 128 and
 * the reply is [handle][52-byte entry][name in UTF-16]; a directory with no
 * matching entry is -6, one that will not open answers the errno table's code,
 * a table that is full is -5 (the vendor's "fail get handle index"). */
size_t fs_serve_find_first(struct pkt_iter it, uint8_t *reply, size_t cap,
                               uint32_t slot)
{
    static char modem[FS_NAME_MAX];
    static char path[FS_NAME_MAX];
    static char full[FS_NAME_MAX];
    static uint8_t entry[FS_DOS_ENTRY];
    static uint8_t name[2u * FS_NAME_MAX];
    const uint8_t *a;
    uint32_t la;
    uint32_t need = 0;
    uint32_t mask = 0;
    uint32_t max = 0;
    const char *slash;
    size_t name_len = 0;
    size_t dirlen;
    unsigned i;
    int32_t ret;
    int hit;

    memset(entry, 0, sizeof entry);
    if (fs_pkt_next(&it, &a, &la) != 0 || query_path(a, la, modem, path) != 0) {
        ret = -19;
        goto answer;
    }
    if (fs_pkt_next(&it, &a, &la) == 0 && la >= 1u)
        need = a[0];
    if (fs_pkt_next(&it, &a, &la) == 0 && la >= 1u)
        mask = a[0];
    if (fs_pkt_next(&it, &a, &la) == 0 && la >= 4u)
        max = fs_rd32(a);
    slash = strrchr(path, '/');
    if (slash == NULL || slash == path) {
        SAY("mdfs.findfirst name=%s -> -19 (no directory in the path)\n", modem);
        ret = -19;
        goto answer;
    }
    dirlen = (size_t)(slash - path);
    if (strlen(slash + 1u) >= sizeof find_tab[0].pattern ||
        dirlen + 1u > sizeof find_tab[0].dir) {
        ret = -49;
        goto answer;
    }
    for (i = 0; i < FS_FIND_HANDLES && find_tab[i].stream != NULL; i++)
        ;
    if (i == FS_FIND_HANDLES) {
        SAY("mdfs.findfirst name=%s -> -5 (find handles full)\n", modem);
        ret = -5;                           /* the errno table's EMFILE code */
        goto answer;
    }
    memcpy(full, path, dirlen);
    full[dirlen] = '\0';
    find_tab[i].stream = opendir(full);
    if (find_tab[i].stream == NULL) {
        ret = (int32_t)fs_errno_code(errno);
        SAY("mdfs.findfirst name=%s dir=%s -> %d (opendir: %s)\n", modem, full,
            (int)ret, strerror(errno));
        goto answer;
    }
    memcpy(find_tab[i].dir, full, dirlen + 1u);
    strcpy(find_tab[i].pattern, slash + 1u);
    find_tab[i].need = (uint8_t)need;
    find_tab[i].mask = (uint8_t)mask;
    hit = find_next_entry(&find_tab[i], full, entry, name, &name_len, max);
    if (hit == 1) {
        ret = (int32_t)(i + 1u);
        SAY("mdfs.findfirst name=%s dir=%s pattern=%s need=%u mask=%u -> handle %d (%s)\n",
            modem, find_tab[i].dir, find_tab[i].pattern, need, mask, (int)ret, full);
    } else {
        closedir(find_tab[i].stream);
        find_tab[i].stream = NULL;
        ret = (hit == 0) ? (int32_t)ERR_NOMORE : (int32_t)ERR_TOOLONG;
        SAY("mdfs.findfirst name=%s dir=%s pattern=%s need=%u mask=%u -> %d\n",
            modem, find_tab[i].dir, slash + 1u, need, mask, (int)ret);
    }
answer:
    return find_reply(reply, cap, slot, 0x1012u, ret, entry, name_len, name);
}

/* 0x1013 FindNext: [handle][name length]. The directory and the pattern stay
 * the handle's and each call resumes the same stream; the reply is FindFirst's
 * shape with 0 in front, -6 at the end of the listing and -10 for a handle
 * that is not a listing. */
size_t fs_serve_find_next(struct pkt_iter it, uint8_t *reply, size_t cap,
                              uint32_t slot)
{
    static char full[FS_NAME_MAX];
    static uint8_t entry[FS_DOS_ENTRY];
    static uint8_t name[2u * FS_NAME_MAX];
    const uint8_t *a;
    uint32_t la;
    uint32_t h = 0;
    uint32_t max = 0;
    size_t name_len = 0;
    int32_t ret;
    int hit;

    memset(entry, 0, sizeof entry);
    if (fs_pkt_next(&it, &a, &la) == 0 && la >= 4u)
        h = fs_rd32(a);
    if (fs_pkt_next(&it, &a, &la) == 0 && la >= 4u)
        max = fs_rd32(a);
    if (h == 0u || h > FS_FIND_HANDLES || find_tab[h - 1u].stream == NULL) {
        SAY("mdfs.findnext handle=%u -> -10 (not a listing)\n", h);
        ret = (int32_t)ERR_BADHANDLE;
        return find_reply(reply, cap, slot, 0x1013u, ret, entry, 0, NULL);
    }
    hit = find_next_entry(&find_tab[h - 1u], full, entry, name, &name_len, max);
    ret = (hit == 1) ? 0 : (hit == 0 ? (int32_t)ERR_NOMORE : (int32_t)ERR_TOOLONG);
    SAY("mdfs.findnext handle=%u -> %d (%s)\n", h, (int)ret, hit == 1 ? full : "-");
    return find_reply(reply, cap, slot, 0x1013u, ret, entry, name_len, name);
}

/* 0x1014 FindClose: [handle]. 0 once the directory is closed and the slot is
 * free again, -10 for a handle that is not a listing. */
size_t fs_serve_find_close(struct pkt_iter it, uint8_t *reply, size_t cap,
                               uint32_t slot)
{
    const uint8_t *a;
    uint32_t la;
    uint32_t h = 0;
    struct fs_packet out[1];
    uint8_t code[4];
    int32_t ret;

    if (fs_pkt_next(&it, &a, &la) == 0 && la >= 4u)
        h = fs_rd32(a);
    if (h == 0u || h > FS_FIND_HANDLES || find_tab[h - 1u].stream == NULL) {
        ret = (int32_t)ERR_BADHANDLE;
    } else if (closedir(find_tab[h - 1u].stream) != 0) {
        find_tab[h - 1u].stream = NULL;
        ret = (int32_t)fs_errno_code(errno);
    } else {
        find_tab[h - 1u].stream = NULL;
        ret = 0;
    }
    SAY("mdfs.findclose handle=%u -> %d\n", h, (int)ret);
    lg_ccci_wr32(code, (uint32_t)ret);
    out[0].len = 4;
    out[0].data = code;
    return fs_reply_packets(reply, cap, slot, 0x1014u, out, 1);
}

static void wr64(uint8_t *p, uint64_t v)
{
    lg_ccci_wr32(p, (uint32_t)v);
    lg_ccci_wr32(p + 4, (uint32_t)(v >> 32));
}

/* 0x1025 GetFileDetail (FUN_00408d34): one UTF-16 path; the reply is the code
 * and 24 bytes, the modification, access and change times as the kernel's
 * 64-bit seconds. Asked once a boot, for `T:\mtk_default`. */
size_t fs_serve_file_detail(struct pkt_iter it, uint8_t *reply, size_t cap,
                                uint32_t slot)
{
    static char modem[FS_NAME_MAX];
    static char path[FS_NAME_MAX];
    const uint8_t *a;
    uint32_t la;
    struct fs_packet out[2];
    uint8_t code[4];
    uint8_t times[24];
    struct stat st;
    int32_t ret;

    memset(times, 0, sizeof times);
    if (fs_pkt_next(&it, &a, &la) != 0 || query_path(a, la, modem, path) != 0) {
        ret = -19;
    } else if (stat(path, &st) != 0) {
        ret = (int32_t)fs_errno_code(errno);
    } else {
        ret = 0;
        wr64(times, (uint64_t)st.st_mtim.tv_sec);
        wr64(times + 8, (uint64_t)st.st_atim.tv_sec);
        wr64(times + 16, (uint64_t)st.st_ctim.tv_sec);
    }
    SAY("mdfs.filedetail name=%s -> %d\n", modem, (int)ret);
    lg_ccci_wr32(code, (uint32_t)ret);
    out[0].len = 4;
    out[0].data = code;
    out[1].len = 24;
    out[1].data = times;
    return fs_reply_packets(reply, cap, slot, 0x1025u, out, 2);
}
