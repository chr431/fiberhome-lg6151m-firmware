/* lg6151m-mdfs - the file-service server. Original code, MIT. */
#define _POSIX_C_SOURCE 200809L

#include "fs_serve.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <time.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "lg_ccci.h"
#include "fs_binregion.h"

/* Request logging is on by default; the daemon turns it off in quiet mode. Every
 * line here costs a write on /data, and a reply that is late is a reply the
 * modem has already timed out on (measured: a request answered in ~1.4 ms got
 * -1001 while the vendor answers in ~150 us). */
static int g_talk = 1;

void fs_serve_set_talk(int on)
{
    g_talk = on;
}

#define SAY(...)                         \
    do {                                 \
        if (g_talk)                      \
            printf(__VA_ARGS__);         \
    } while (0)

struct pkt_iter {
    const uint8_t *p;
    size_t left;
};

static uint32_t rd32(const uint8_t *p)
{
    return lg_ccci_rd32(p);
}

/* A packet length rounded up to four bytes. Kept in 64 bits: the old 32-bit
 * `(n + 3u) & ~3u` turned 0xfffffffd..0xffffffff into zero and let the walker
 * hand a four-gigabyte span to callers that trusted the frame bound. */
static int padded_len(uint32_t n, size_t *out)
{
    uint64_t padded = ((uint64_t)n + 3u) & ~(uint64_t)3u;

    if (padded > (uint64_t)SIZE_MAX)
        return -1;
    *out = (size_t)padded;
    return 0;
}

/* Walk the request's packet list: [(u32 len, bytes padded to 4)...]. */
static int pkt_next(struct pkt_iter *it, const uint8_t **data, uint32_t *len)
{
    uint32_t n;
    size_t padded;

    if (it->left < 4u)
        return -1;
    n = rd32(it->p);
    if (padded_len(n, &padded) != 0 || it->left < 4u ||
        padded > it->left - 4u)
        return -1;
    *data = it->p + 4;
    *len = n;
    it->p += 4u + padded;
    it->left -= 4u + padded;
    return 0;
}

/* A modem path is UTF-16LE; take the ASCII half and stop at the terminator. */
static int name_of(const uint8_t *p, uint32_t len, char *out, size_t cap)
{
    size_t i;
    size_t n = 0;

    for (i = 0; i + 1 < len; i += 2) {
        char ch = (char)p[i];

        if (p[i + 1] != 0 || ch == '\0')
            break;
        if (n + 1 >= cap)
            return -1;
        out[n++] = ch;
    }
    out[n] = '\0';
    return n == 0 ? -1 : 0;
}

/* The find handles (0x1012..0x1014) live beside the file handles, as they do in
 * the vendor - its FUN_00405d54 walks 128 slots of its own, lowest free first -
 * and one is the directory stream it was opened on: the number alone is not the
 * handle. A server that is re-initialised closes every directory it was
 * reading. */
#define FS_FIND_HANDLES 128u
/* the vendor's own buffers: a converted name, and a joined path, are 0x1000
 * each, and a frame cannot carry a name that would fill the second */
#define FS_NAME_MAX 0x1000

struct fs_find {
    DIR *stream;                        /* NULL when the slot is free */
    uint8_t need;                       /* attribute bits a listed entry must have */
    uint8_t mask;                       /* attribute bits a listed entry must not have */
    char dir[FS_PATH_MAX * 2u];         /* the directory the stream reads */
    char pattern[FS_PATH_MAX];
};

static struct fs_find find_tab[FS_FIND_HANDLES];

void fs_server_init(struct fs_server *s)
{
    unsigned i;

    for (i = 0; i < FS_FIND_HANDLES; i++) {
        if (find_tab[i].stream != NULL)
            closedir(find_tab[i].stream);
        find_tab[i].stream = NULL;
    }
    if (s == NULL)
        return;
    memset(s, 0, sizeof *s);
    for (i = 0; i < FS_MAX_HANDLES; i++)
        s->fd[i] = -1;
}

/* The vendor's numbering is the shipped rule; see handle_alloc. */
static int reuse_handles = 1;

void fs_set_reuse_handles(int on)
{
    reuse_handles = on != 0;
}

void fs_reset_reuse_handles(void)
{
    reuse_handles = 1;
}

static uint32_t handle_alloc(struct fs_server *s, int fd, const char *path)
{
    int i;

    for (i = 0; i < FS_MAX_HANDLES; i++) {
        if (s->fd[i] >= 0)
            continue;
        s->fd[i] = fd;
        snprintf(s->path[i], sizeof s->path[i], "%s", path);
        /* Two numbering rules, and the difference is measured rather than
         * argued (docs/investigations/ccci-rpcd-fsd.md, rounds forty-one and
         * forty-six):
         *
         * - The vendor's, which is the shipped rule: a handle is its slot's
         *   number, one-based, so it is handed out again as soon as the modem
         *   closes it. Over the captured boot the vendor never answers anything
         *   but 1 and 2 - its client holds at most two files at a time, so the
         *   numbers stay small by construction.
         * - This daemon's own counter, one number per boot and never reused.
         *   It was the default after a 2026-11-12 boot in which a reused number
         *   was followed by a modem assert; that boot predates the composite-
         *   write and record-boundary fixes, so the reuse was never established
         *   as its cause.
         *
         * Round forty-six put the two boots side by side on the same port probe:
         * the exchanges agree op for op and field for field except this number,
         * where the vendor answers 1 and 2 and the counter answers 3, 4, 6, 7.
         * A handle is a number the modem keeps in a table of its own, so it is
         * part of the answer - and a replacement reproduces the reference rather
         * than improving on it. `fs_set_reuse_handles(0)` selects the counter,
         * which is what a cell uses when it wants to measure the difference. */
        if (reuse_handles) {
            s->hval[i] = (uint32_t)i + 1;
            return s->hval[i];
        }
        if (++s->hseq == 0)
            s->hseq = 1;
        s->hval[i] = s->hseq;
        return s->hval[i];
    }
    return 0;
}

static int fd_names_path(int fd, const char *path);

static int handle_fd(struct fs_server *s, uint32_t handle)
{
    int i;

    if (handle == 0)
        return -1;
    for (i = 0; i < FS_MAX_HANDLES; i++) {
        if (s->hval[i] != handle)
            continue;
        if (s->fd[i] >= 0 && !fd_names_path(s->fd[i], s->path[i])) {
            /* the number belongs to another file now: a handle that cannot
             * name its file is not a handle (2026-11-16, see fd_names_path) */
            SAY("mdfs.handle %u stale (%s): forgetting\n", handle, s->path[i]);
            (void)close(s->fd[i]);
            s->fd[i] = -1;
            s->hval[i] = 0;
            return -1;
        }
        return s->fd[i];
    }
    return -1;
}

/* Is this descriptor the file that path names? The handle table cannot answer
 * that - its own path column is what went stale - so ask the kernel. Measured
 * on 2026-11-16: a composite write of Z:<sep>NVRAM<sep>NVD_DATA<sep>NL1Y_001
 * was answered "-> 2040 (handle 16)" and the file never changed (its mtime
 * stayed at the boot's first pass), so its record index 1 stayed empty, the
 * modem failed that record's checksum and asserted on every boot afterwards -
 * NV_ASSERT [ID:0xE04A], and the CCCI assert para0 0x228d / para1 0xe04a. */
static int fd_names_path(int fd, const char *path)
{
    char link[32];
    char target[FS_PATH_MAX];
    ssize_t n;

    if (fd < 0)
        return 0;
    snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    n = readlink(link, target, sizeof target - 1);
    if (n <= 0)
        return 0;
    target[n] = '\0';
    return strcmp(target, path) == 0;
}

/* The handle a file is already open under, or 0. Every part of a record names
 * the same file, so this is what keeps the parts on one handle - and therefore
 * on one file position. */
static uint32_t handle_by_path(struct fs_server *s, const char *path)
{
    int i;

    for (i = 0; i < FS_MAX_HANDLES; i++) {
        if (s->fd[i] < 0 || strcmp(s->path[i], path) != 0)
            continue;
        if (fd_names_path(s->fd[i], path))
            return s->hval[i];
        SAY("mdfs.handle slot %d stale for %s: forgetting\n", i, path);
        (void)close(s->fd[i]);
        s->fd[i] = -1;
        s->hval[i] = 0;
        s->path[i][0] = '\0';
    }
    return 0;
}

static void handle_close(struct fs_server *s, uint32_t handle, int do_close)
{
    int i;

    if (handle == 0)
        return;
    for (i = 0; i < FS_MAX_HANDLES; i++) {
        if (s->hval[i] != handle)
            continue;
        if (s->fd[i] >= 0 && do_close)
            (void)close(s->fd[i]);
        s->fd[i] = -1;
        s->hval[i] = 0;
        s->path[i][0] = '\0';
        return;
    }
}

/* Open flags are modem-side values; the measured ones are 0x00010000 (read),
 * 0x01010000 (write and create), 0x00010400 (append) and 0x00000700. Only the
 * create and append bits change the call, and a missing file is a normal
 * answer, not an error. */
static int open_for(const char *path, uint32_t flags)
{
    int oflag;

    /* The vendor's own translation, read off its open handler (0x408554):
     *   bit 8 (0x100)   clear -> O_RDWR, set -> O_RDONLY
     *   0x10000         O_RDWR | O_CREAT
     *   0x20000         O_RDWR | O_CREAT | O_TRUNC
     *   bit 28          adds O_NONBLOCK
     * and the mode is 0660. It *does* create - the previous version of this
     * function never did, so every open the modem made with 0x10000 or
     * 0x20000 answered -9 and a record it expected to create stayed absent. */
    oflag = (flags & 0x100u) ? O_RDONLY : O_RDWR;
    if ((flags & 0x10000u) != 0u)
        oflag = O_RDWR | O_CREAT;
    if ((flags & 0x20000u) != 0u)
        oflag = O_RDWR | O_CREAT | O_TRUNC;
    /* 0x400 is on every open of the modem's two log files (nv_boot_trace and
     * nv_mini_dump, 707 opens each in one cell, 0x10400, and no other path uses
     * it), and it is *not* O_APPEND: mapping it there on 2026-11-15 turned the
     * trace file from an append log into 6 MB of zeros, because the modem's
     * writes to it carry their own offsets and an append ignores them. What the
     * bit does is not established; leaving it out is the behaviour every earlier
     * cell and both vendor blocks were measured against. */
    if ((flags & 0x10000000u) != 0u)
        oflag |= O_NONBLOCK;
    return open(path, oflag, 0660);
}

/* The vendor's failure codes, taken from its own arms rather than guessed:
 * -2 is what FUN_00401af0 answers to an op it does not implement
 * ("Main: [error]Unknow File Op ID"), -19 what open answers when no
 * FsRootDir holds the path ("Open: [error]file path not find"), and the
 * errno table below is that binary's own 23-byte map at 0x40f5c0, indexed by
 * errno-2 (FUN_004059bc): ENOENT -9, EACCES -16, EMFILE -5, everything else
 * -18. The modem distinguishes these; answering one for another is the kind
 * of difference a cell cannot see and a boot can die of. */
#define ERR_NOTFOUND 0xFFFFFFEDu /* -19: no root holds the path */
#define ERR_ENOENT 0xFFFFFFF7u   /* -9 */
#define ERR_UNKNOWN 0xFFFFFFFEu  /* -2: an op this service never had */
#define ERR_BADHANDLE 0xFFFFFFF6u /* -10: what FUN_00407460 answers to a handle
                                   * that is not open ("Invalid handle for %s") */

static uint32_t errno_code(int e)
{
    switch (e) {
    case ENOENT: return ERR_ENOENT;
    case EACCES: return 0xFFFFFFF0u; /* -16 */
    case EMFILE: return 0xFFFFFFFBu; /* -5 */
    default: return 0xFFFFFFEEu;     /* -18 */
    }
}

/* The open itself. 0x1001 and 0x1011 ask for exactly the same thing - the
 * vendor calls the same helper from both cases - and differ only in what they
 * send back, so the work lives here and the two replies live below.
 *
 * Answers "no handle" rather than staying silent when the path does not
 * resolve: the modem waits for a reply, and silence is what stalls it.
 * *word receives the value a 0x1001 reply carries: the handle or -9. */
static uint32_t open_request(struct fs_server *s, struct pkt_iter *it,
                             uint32_t *word)
{
    const uint8_t *name_pkt = NULL;
    const uint8_t *flag_pkt = NULL;
    uint32_t name_len = 0;
    uint32_t flag_len = 0;
    char modem[FS_PATH_MAX];
    char path[FS_PATH_MAX];
    int fd;
    uint32_t handle = 0;

    *word = ERR_ENOENT; /* what a bare failure answers until a reason is known */
    if (pkt_next(it, &name_pkt, &name_len) != 0 ||
        pkt_next(it, &flag_pkt, &flag_len) != 0)
        return 0;
    if (name_of(name_pkt, name_len, modem, sizeof modem) != 0)
        return 0;
    if (fs_path_resolve(modem, path, sizeof path) != 0) {
        int idx = -1;

        if (fs_path_resolve_any(modem, path, sizeof path, &idx) == 0) /* fallback */
            SAY("mdfs.open drive %c not measured; root[%d] holds it\n",
                   modem[0], idx);
        else {
            SAY("mdfs.open refused path=%s (no root holds it) -> -19\n", modem);
            *word = ERR_NOTFOUND;
            return 0;
        }
    }
    {
        uint32_t flags = flag_len >= 4u ? rd32(flag_pkt) : 0;

        fd = open_for(path, flags);
        if (fd < 0) {
            *word = errno_code(errno);
            SAY("mdfs.open fail %s: %s -> %d\n", path, strerror(errno),
                   (int)*word);
        } else {
            handle = handle_alloc(s, fd, path);
            if (handle == 0) {
                (void)close(fd);
                fd = -1;
            }
        }
        SAY("mdfs.open %s flags=0x%x -> handle=%u\n", path, flags, handle);
    }
    if (handle == 0)
        return 0; /* the -9 stays in *word */
    *word = (uint32_t)handle;
    return handle;
}

static size_t serve_open(struct fs_server *s, struct pkt_iter it, uint8_t *reply,
                         size_t cap, uint32_t slot)
{
    struct fs_packet out[1];
    uint8_t word[4];
    uint32_t code = 0;

    (void)open_request(s, &it, &code);
    lg_ccci_wr32(word, code);
    out[0].len = 4;
    out[0].data = word;
    return fs_reply_packets(reply, cap, slot, 0x1001u, out, 1);
}

/* 0x1011 is that open carrying a token: the request's third element is eight
 * bytes and the vendor sends it back unchanged after the handle, as a second
 * reply element of fixed length 8 (FUN_00401af0 case 0x1011 - the same open
 * helper, then `__s[4] = 8` with the pointer taken from the request's own
 * third packet). The length is not negotiated on the wire, so the shape stays
 * [4][8]: a short token is zero-filled and named in the log, because a reply
 * whose second element is not eight bytes is one the modem cannot index. */
static size_t serve_open_echo(struct fs_server *s, struct pkt_iter it,
                              uint8_t *reply, size_t cap, uint32_t slot)
{
    struct fs_packet out[2];
    uint8_t word[4];
    uint8_t echo[8];
    const uint8_t *tok = NULL;
    uint32_t tok_len = 0;
    uint32_t code = 0;
    uint32_t take;

    (void)open_request(s, &it, &code);
    (void)pkt_next(&it, &tok, &tok_len);
    memset(echo, 0, sizeof echo);
    take = tok == NULL ? 0u : (tok_len < 8u ? tok_len : 8u);
    if (take != 0u)
        memcpy(echo, tok, take);
    if (tok == NULL || tok_len != 8u)
        SAY("mdfs.open-echo token len=%u (the vendor expects 8)\n", tok_len);
    lg_ccci_wr32(word, code);
    out[0].len = 4;
    out[0].data = word;
    out[1].len = 8;
    out[1].data = echo;
    return fs_reply_packets(reply, cap, slot, 0x1011u, out, 2);
}

/* 0x1017 - the modem's "Shutdown": close every open handle. The vendor's
 * branch is eighteen lines - log "Shutdown", call FUN_00405dc8 (its
 * CloseAll: walks the 129-slot table, closes and frees each entry), then
 * answer with an EMPTY element list (uVar17 = 0, so the reply is a packet
 * list with count 0). It does not exit; the process stays and keeps
 * reading. This op was unanswered for the whole substitution - the modem
 * asked it 13 times in one cold boot, was refused -2 each time, and the
 * daemon's log is where that count came from (E39). */
static size_t serve_shutdown(struct fs_server *s, uint8_t *reply, size_t cap,
                             uint32_t slot)
{
    int i;
    int closed = 0;

    for (i = 0; i < FS_MAX_HANDLES; i++) {
        if (s->fd[i] < 0)
            continue;
        (void)close(s->fd[i]);
        s->fd[i] = -1;
        s->hval[i] = 0;
        s->path[i][0] = '\0';
        closed++;
    }
    SAY("mdfs.shutdown closed=%d\n", closed);
    return fs_reply_packets(reply, cap, slot, 0x1017u, NULL, 0);
}

/* 0x1021 - "Restore": put a file back from the NVRAM bin region. The vendor's
 * branch converts the UTF-16 path, matches one of the nine FsRootDir rows,
 * builds <backup root><suffix> and calls
 * NVM_RestoreFromBinRegion_OneFile(0xffffffff, path): a nonzero answer is a
 * restore that happened (returned as 0), a zero one is -18, and a path no root
 * holds is -19.
 *
 * A cold vendor boot asks for this on every boot - once, for
 * Z:\NVRAM\NVD_IMEI\NV01_000, answered 0 after 1.06 s (measured 2026-11-14,
 * _local/evidence/2026-11-14-cell-restore/). So it is not a symptom of a
 * damaged record to be chased: it is on the boot path, and a daemon that
 * answers -18 parks the modem at md1:3. fs_binregion.c owns the copy. */
static size_t serve_restore(struct fs_server *s, struct pkt_iter it,
                            uint8_t *reply, size_t cap, uint32_t slot)
{
    const uint8_t *name_pkt = NULL;
    uint32_t name_len = 0;
    char modem[FS_PATH_MAX];
    char path[FS_PATH_MAX];
    struct fs_packet out[1];
    uint8_t word[4];
    char why[128];
    uint32_t code;
    int wrote = 0;
    int rc;

    (void)s;
    if (pkt_next(&it, &name_pkt, &name_len) != 0 ||
        name_of(name_pkt, name_len, modem, sizeof modem) != 0)
        return 0;
    if (fs_path_resolve(modem, path, sizeof path) != 0 &&
        fs_path_resolve_any(modem, path, sizeof path, NULL) != 0) {
        SAY("mdfs.restore %s: no root holds it -> -19\n", modem);
        code = ERR_NOTFOUND;
    } else {
        rc = fs_binregion_restore(path, why, sizeof why, &wrote);
        if (rc == 0) {
            SAY("mdfs.restore %s: %s (wrote=%d) -> 0\n", path, why, wrote);
            code = 0;
        } else {
            /* the vendor's own line, then its own "restore failed" code */
            SAY("mdfs.restore try to RS file:%s (%s) -> -18\n", path, why);
            code = 0xFFFFFFEEu;
        }
    }
    lg_ccci_wr32(word, code);
    out[0].len = 4;
    out[0].data = word;
    return fs_reply_packets(reply, cap, slot, 0x1021u, out, 1);
}

static size_t serve_seek(struct fs_server *s, struct pkt_iter it, uint8_t *reply,
                         size_t cap, uint32_t slot)
{
    const uint8_t *a;
    uint32_t la;
    uint32_t h = 0;
    uint32_t off = 0;
    uint32_t whence = 0;
    struct fs_packet out[1];
    uint8_t word[4];
    int fd;
    off_t pos;

    if (pkt_next(&it, &a, &la) != 0 || la < 4u)
        return 0;
    h = rd32(a);
    if (pkt_next(&it, &a, &la) != 0 || la < 4u)
        return 0;
    off = rd32(a);
    if (pkt_next(&it, &a, &la) != 0 || la < 4u)
        return 0;
    whence = rd32(a);
    s->last_handle = h;
    /* The vendor's 0x1002 is FUN_00407460(h, off, whence): the offset is a
     * signed int (this board's modem sends -1001, and its lseek is a
     * SEEK_END one), whence above 2 answers -2, and a handle that is not
     * open answers -10, not the file-error -9. All three are its own
     * arms, read out of the disassembly - not inferred from a capture. */
    if (whence > 2u) {
        SAY("mdfs.seek h=%u off=%d whence=%u -> -2\n", h, (int)off, whence);
        lg_ccci_wr32(word, ERR_UNKNOWN);
        out[0].len = 4;
        out[0].data = word;
        return fs_reply_packets(reply, cap, slot, 0x1002u, out, 1);
    }
    fd = handle_fd(s, h);
    if (fd < 0) {
        SAY("mdfs.seek h=%u off=%d whence=%u -> -10 (no such handle)\n",
               h, (int)off, whence);
        lg_ccci_wr32(word, ERR_BADHANDLE);
        out[0].len = 4;
        out[0].data = word;
        return fs_reply_packets(reply, cap, slot, 0x1002u, out, 1);
    }
    pos = lseek(fd, (off_t)(int32_t)off,
                whence == 1 ? SEEK_CUR : (whence == 2 ? SEEK_END : SEEK_SET));
    if (pos < 0)
        SAY("mdfs.seek h=%u off=%d whence=%u lseek: %s\n", h, (int)off,
               whence, strerror(errno));
    lg_ccci_wr32(word, pos < 0 ? (uint32_t)errno_code(errno) : (uint32_t)pos);
    out[0].len = 4;
    out[0].data = word;
    return fs_reply_packets(reply, cap, slot, 0x1002u, out, 1);
}

/* Whether the payload after the op id is a well-formed packet list. A write
 * whose data did not fit one CCI frame follows the op id with raw bytes
 * instead, and its "count" word is text (measured 1563441764). */
static int packets_fit(const uint8_t *data, size_t len)
{
    size_t off = 4;
    uint32_t count;
    uint32_t i;

    if (len < 4u)
        return 0;
    count = rd32(data);
    if (count > 8u)
        return 0;
    for (i = 0; i < count; i++) {
        uint32_t pl;

        if (off + 4u > len)
            return 0;
        pl = rd32(data + off);
        off += 4u;
        if (pl > len - off)
            return 0;
        {
            size_t padded;

            if (padded_len(pl, &padded) != 0 || padded > len - off)
                return 1; /* clipped by the frame edge, not malformed */
            off += padded;
        }
        if (off > len)
            return 1; /* clipped by the frame edge, not malformed */
    }
    return 1;
}

static uint32_t handle_for_path(struct fs_server *s, const char *path, int create,
                                int *fd_out);

/* A write whose payload crossed a frame edge. Both shapes are measured on the
 * device, and both mean "these are bytes for the file the previous request
 * named" - the vendor answers (0, written) and the modem sends the next part:
 *
 *   0x1004  first part   [count=3][(handle)][(len 4015, data ...)]  data clipped
 *           continuation [raw text]                                no count word
 *   0x1024  first part   [count=3][(name)][(params)][(len, data ...)] clipped
 *           continuation [00000000][raw data]
 */
/* A write may not punch a hole. The disaster this guards was a runaway request
 * that seeked to 4 GiB and wrote there: the 56 MB NVRAM volume filled with 24 MB
 * of holes and every other record's write failed with ENOSPC. The guard cannot
 * be a ceiling on the file's size - the modem's own trace is a single record
 * that legitimately grows past a mebibyte over a handful of boots, and a refused
 * append to it stalls the modem's file client (measured 2026-11-14: the trace
 * crossed 1 MiB during one cell and every later append was refused, and the next
 * boot asserted at its first trace write). It bounds the *distance past EOF*
 * instead: an append, however long the file, is always at EOF and allowed. */
#define FS_HOLE_MAX (1024u * 1024u)

/* Every byte write goes through here. The caller's current position is kept
 * only when it is within FS_HOLE_MAX past EOF, so a sparse hole cannot consume
 * the NVRAM volume. A short kernel write is continued, never reported as the
 * whole payload. Returns 0 for a complete write, -2 when the position is
 * refused before writing, and -1 on a write error (done holds any bytes that
 * did reach the file). */
static int write_checked(int fd, const uint8_t *bytes, size_t nbytes,
                         off_t *pos_out, off_t *eof_out, ssize_t *done)
{
    off_t pos = lseek(fd, 0, SEEK_CUR);
    off_t eof = pos < 0 ? -1 : lseek(fd, 0, SEEK_END);
    size_t written = 0;

    *pos_out = pos;
    *eof_out = eof;
    *done = 0;
    if (pos < 0 || eof < 0 || lseek(fd, pos, SEEK_SET) < 0 ||
        (uint64_t)pos > (uint64_t)eof + FS_HOLE_MAX)
        return -2;
    while (written < nbytes) {
        ssize_t n = write(fd, bytes + written, nbytes - written);

        if (n < 0) {
            if (errno == EINTR)
                continue;
            *done = (ssize_t)written;
            return -1;
        }
        if (n == 0) {
            errno = EIO;
            *done = (ssize_t)written;
            return -1;
        }
        written += (size_t)n;
    }
    *done = (ssize_t)written;
    return 0;
}

/* A request-only bit that the daemon never echoes back. Captured: the request
 * that writes 44 bytes to X:<sep>MTBT_000 carries map 0xb5 and the vendor's own
 * reply head is 0x35 (_local/evidence/2026-11-13-ccci-daemons/
 * a18-dev5-vendor-fsd.log, the 0x1024 TX). The bit's meaning is not established -
 * no read request on this board sets it - so it is named for what is known:
 * it is in the request and not in the answer. */
#define FS_CMPT_REQ_ONLY   0x80u

static size_t serve_write_loose(struct fs_server *s, const uint8_t *data,
                                size_t len, uint8_t *reply, size_t cap,
                                uint32_t slot, uint32_t op_id)
{
    struct fs_packet out[3];
    uint8_t status[4] = { 0, 0, 0, 0 };
    uint8_t written[4] = { 0, 0, 0, 0 };
    uint8_t head[8];
    uint8_t handle[4] = { 0, 0, 0, 0 };
    const uint8_t *bytes = NULL;
    size_t nbytes = 0;
    size_t off = 4u;
    uint32_t count = len >= 4u ? rd32(data) : 0u;
    struct fs_params par;
    int have_params = 0;
    int is_list;
    int is_plain;
    uint32_t h = s->last_handle;
    int fresh = 0;
    uint32_t sent_progress = 0;
    uint32_t plain_ack = 0; /* the record total this 0x1004 reply will carry */
    int hold = 0;           /* no reply: the record is not complete yet */
    off_t write_pos = -1;
    off_t write_eof = -1;
    int fd;
    ssize_t n = -1;

    /* The count word is not authoritative. A continuation that lost its leading
     * zero carries record bytes at that position - measured twice in 7,803
     * requests on one boot, 0xffffffff where 0x00000000 belonged.
     *
     * packets_fit() cannot decide this: a well-formed first part *always* looks
     * malformed to it, because the third packet is clipped by the frame edge by
     * design (declared 6,016, carried 3,340). What has to be safe is the walk
     * itself, so it refuses a packet length it cannot honour instead of doing
     * the arithmetic: `(0xffffffff + 3) & ~3` wraps to 0, and the walk used to
     * advance four bytes, read the fill as a parameter block, and honour offset
     * 0xffffffff - seeking to 4 GiB, writing there, and answering a record
     * length of 4 GiB. On the 56 MB NVRAM partition that also meant 24 MB of
     * holes and an ENOSPC that killed the modem. */
    /* Three shapes reach this path, and the frames themselves tell them apart:
     *
     *   0x1024  [count 3][name][params >= 40][length, data ...]   clipped
     *   0x1004  [count 3][4][handle][length, data ...]            clipped
     *   either  [op][raw bytes]  a continuation: no count word at all, and its
     *           first four bytes read as a length only by accident.
     *
     * Measured 2026-11-14 off two consecutive frames of one trace append: the
     * first part is [count 3][4][handle 3][3,659][data] in a 3,476-byte frame,
     * and the continuation begins "path:NA][ret:0][bt:136]dev_fs_close()" - the
     * head of a trace line, not a framing word. The first part was answered
     * "0 written" (its data packet is longer than the frame, so the packet walk
     * refused it) and the continuation was written from data + 8, which cut
     * eight bytes out of the middle of every line: the vendor's trace file has
     * whole lines and ours did not. */
    /* A packet list holds three or four packets - a name, the parameter block
     * and one data element - and nothing else in a 0x1024 frame is a list. The
     * upper bound is what keeps a continuation out of the walk: its first four
     * record bytes read as a count, and 0xffffffff is a value a record really
     * holds (measured 2026-11-16 at offset 3,340 of Z:/NVRAM/NVD_DATA/
     * NL0V_000). Read as a list, that frame walked two garbage packets, got no
     * name, and dropped the payload, so the record lost everything after its
     * first part and the modem asserted on its checksum ([ID:0xE04A]). */
    is_list = (op_id == 0x1024u && count >= 3u && count <= 8u);
    is_plain = (op_id == 0x1004u && count >= 3u && len >= 20u &&
                rd32(data + 4u) == 4u && rd32(data + 12u) > len - 16u);

    if (is_plain) {
        /* [count][4][handle][declared][data cut by the frame edge] */
        bytes = data + 16u;
        nbytes = len - 16u;
        s->plain_total = rd32(data + 12u);
        s->plain_done = 0;
        s->plain_handle = rd32(data + 8u);
        if (nbytes > s->plain_total)
            nbytes = s->plain_total;
    } else if (is_list) {
        uint32_t pl;
        uint32_t i;
        int listed = 0;

        for (i = 0; i < 2u && off + 4u <= len; i++) {
            pl = rd32(data + off);
            off += 4u;
            if (pl > len - off)
                break;
            if (i == 1u && pl >= 40u) {
                (void)fs_params_parse(data + off, pl, &par);
                have_params = 1;
            }
            off += (pl + 3u) & ~3u;
            listed = (i == 1u);
        }
        /* the third packet is (len, data) and the frame can end in the middle
         * of it; that length word is framing, not file content. Counting it in
         * added four bytes to every part of a record (measured: a 3,476-byte
         * part carries 3,340 bytes of MC04_010 and was written as 3,344). */
        if (listed) {
            off += 4u;
            if (off <= len) {
                bytes = data + off;
                nbytes = len - off;
            }
        }
    } else if (op_id == 0x1024u) {
        /* A composite record's continuation is [count=0][zero word][record
         * bytes], and all of it belongs in the file: the length the record's
         * head declares counts the framing words too. A head declared 16,384
         * where its five parts carried 16,352 - four continuations, eight bytes
         * each short - and MC04_010 declares 43,968 where its fourteen parts
         * carried 43,880, eleven continuations' worth. Skipping the eight ended
         * every record that many bytes early, so MC04_010's trailer landed at
         * 43,840 where the vendor's sits at 43,928 and its read-back failed
         * with the record's own read-data failure (measured 2026-11-15: the
         * cell-written record differed from the vendor's in five bytes, all
         * inside that trailer).
         *
         * A continuation whose head word is NOT zero is not a lost zero word:
         * it is the record's own first four bytes, and the frame carries the
         * payload from the op word on. Measured 2026-11-16 on
         * Z:/NVRAM/NVD_DATA/NL0V_000: the second part of that record begins
         * 0xffffffff - the four bytes the vendor's own copy of the file holds
         * at offset 3,340, the exact byte the first part ended on - and the
         * frame's payload from there is byte-identical to the vendor's file for
         * 3,340 bytes. Writing only the parts whose head word happened to be
         * zero left every such record unwritten past its first part, its
         * checksum failed ([ID:0xE04A], rec_idx 1), and the modem asserted on
         * every boot of alpha.21 and of the image that carries S38usb. */
        if (len != 0u) {
            bytes = data;
            nbytes = len;
        }
    } else {
        /* A continuation: the whole payload after the op word is file content.
         * An earlier version skipped a "reserved word" here and then eight
         * bytes; both were reading framing into the record, and the eight-byte
         * skip is what cut the head off every trace line (see above).
         *
         * It is also capped by the length the record's first part declared: the
         * modem's continuation buffer is a fixed size and the last one carries
         * the head of the next record (measured: 3,659 declared, 3,440 + 228
         * delivered; writing all 228 duplicated a line and shifted the rest).
         * (An attempt to lift the cap on 2026-11-15 is withdrawn: the cell that
         * ran it had the modem write 6 MB of zeros into its own trace, which is
         * not a property of the cap and is unexplained - one change at a time.) */
        bytes = data;
        nbytes = len;
        if (s->plain_total != 0u && s->plain_handle == s->last_handle) {
            uint32_t avail = s->plain_done < s->plain_total
                                 ? s->plain_total - s->plain_done
                                 : 0u;

            if (nbytes > avail) {
                SAY("mdfs.write-loose drop %zu of %zu: the record is complete "
                    "(%u bytes)\n", nbytes - avail, nbytes, s->plain_total);
                nbytes = avail;
            }
        }
    }

    if (op_id == 0x1024u && is_list && !have_params) {
        /* the name did not parse either: nothing safe to write */
        bytes = NULL;
        nbytes = 0;
    }
    fd = handle_fd(s, h);
    if (is_plain) {
        /* The first packet is the handle this part continues - the file the
         * request before it opened. */
        h = rd32(data + 8u);
        s->last_handle = h;
        fd = handle_fd(s, h);
    } else if (is_list) {
        /* A first part names the file, so the file - not the previous request -
         * decides the handle. A part that names a file already open is another
         * part of the same record and must not restart it; a part naming a file
         * that is not open starts one. A continuation (count 0) carries no name
         * and keeps the handle the last part established. */
        char modem[FS_PATH_MAX];
        char path[FS_PATH_MAX];
        uint32_t name_len = len >= 8u ? rd32(data + 4) : 0u;

        size_t name_padded = 0;

        if (name_len != 0 && padded_len(name_len, &name_padded) == 0 &&
            name_padded <= len - 8u &&
            name_of(data + 8u, name_len, modem, sizeof modem) == 0 &&
            (fs_path_resolve(modem, path, sizeof path) == 0 ||
             fs_path_resolve_any(modem, path, sizeof path, NULL) == 0)) {
            uint32_t hh = handle_by_path(s, path);

            if (hh != 0) {
                h = hh;
                fd = handle_fd(s, h);
            } else {
                h = handle_for_path(s, path, 1, &fd);
                fresh = 1;
            }
            s->last_handle = h;
        }
    }
    if (have_params) {
        s->cmptw_map = par.map & ~FS_CMPT_REQ_ONLY;
        s->cmptw_len = par.length;
    }
    if (fd >= 0 && bytes != NULL) {
        /* A record arrives as a first part plus parts that reuse the open
         * handle, and every part of it says "offset 0" and carries the record's
         * total length. Seeking to the offset it states would rewrite the
         * record from its first byte, so the bytes go where the handle sits and
         * only a part that starts a record seeks. The count is the record's,
         * not the frame's: the modem compares it with the length it asked for
         * (measured: 16,384 bytes of MC04_010 in 3,340-byte parts, retried for
         * 8.7 to 33 s and then asserted while the count restarted each part;
         * the vendor answers 3,480 to a 160-byte continuation frame). */
        /* A record that does not fit one frame arrives as parts that reuse the
         * open handle and say "offset 0", so those bytes belong where the file
         * already ends; a record that does fit states its real offset (160 on
         * every NVRAM record the vendor daemon wrote) and one seek places it. */
        /* A request that carries parameters starts its own progress: the third
         * packet has to say how much of *this request* is on disk, and it must
         * not run past the length the request declared. The modem reports no
         * read-back and no boundary of its own - it simply keeps sending while
         * the reply says nothing new (measured: 3,597 frames for one record,
         * 11.5 MB written, not one read). */
        if (have_params)
            s->rec_written = 0;
        /* The request's opid_map says whether this write seeks: bit 2 is
         * "seek to Offset/Whence first", and the vendor's own dispatcher
         * tests exactly that bit before calling its seek handler. Bit 0 says
         * the parameter block carries a handle. Measured maps: 0x60 for the
         * parts of a long record (no seek, append) and 0x25/0x35 for the
         * single-request records (seek to 160). */
        if (have_params && (par.map & 4u))
            (void)lseek(fd, (off_t)par.offset,
                        par.whence == 1 ? SEEK_CUR
                                        : (par.whence == 2 ? SEEK_END : SEEK_SET));
        /* Where the write will actually land, logged with every part: the
         * modem's own idea of the position is not visible on the wire (a part
         * that does not seek says nothing about where it belongs), so the only
         * way to see a drift is to print the position the daemon used. */
        {
            int wrc = write_checked(fd, bytes, nbytes, &write_pos, &write_eof, &n);

            if (wrc == -2) {
                SAY("mdfs.write-loose refuse pos=%lld eof=%lld len=%zu\n",
                    (long long)write_pos, (long long)write_eof, nbytes);
                n = 0;
            } else if (wrc < 0) {
                SAY("mdfs.write-loose error pos=%lld len=%zu wrote=%zd: %s\n",
                    (long long)write_pos, nbytes, n, strerror(errno));
            }
        }
        if (n > 0) {
            s->rec_written += (uint32_t)n;
            if (op_id == 0x1004u && s->plain_total != 0u &&
                s->plain_handle == h) {
                s->plain_done += (uint32_t)n;
                plain_ack = s->plain_total;
                /* the record is complete: the continuation cap below stops
                 * applying, so a frame arriving afterwards is written in full
                 * instead of being truncated against a stale total */
                if (s->plain_done >= s->plain_total)
                    s->plain_total = 0u;
            }
        }
    }
    /* what this reply will actually say about progress, so one log line per
     * frame is enough to judge a boot without watching the wire */
    sent_progress = s->rec_written < s->cmptw_len ? s->rec_written
                                                  : s->cmptw_len;
    SAY("mdfs.write-loose op=0x%x handle=%u map=0x%x off=%u fresh=%d len=%zu -> "
        "%zd pos=%lld eof=%lld rec=%u cum=%u sent=%u\n", op_id, h,
        have_params ? par.map : 0u, have_params ? par.offset : 0u, fresh,
        nbytes, n, (long long)write_pos, (long long)write_eof, s->cmptw_len,
        s->rec_written, sent_progress);
    /* A record that spans frames is answered ONCE, and the part that answers is
     * the last one - the part that does not fill the wire. Measured, twice.
     *
     * Round fifty-four found the "once" by counting replies: in one whole vendor
     * boot 2,596 request frames, exactly 128 unanswered - 67 of the 137 0x1004
     * frames and 61 of the 160 0x1024 ones, every other op answered frame for
     * frame - and named the criterion "the part that completes the record".
     * Round fifty-five measured what "completes" means, and it is not the
     * declared length. On 2026-11-15 a cell boot sent a 16,384-byte 0x1024
     * record as 3,340 + 3,448 + 3,448 + 3,448 + 2,668 bytes: the last part ends
     * 32 bytes short of the declared total, so a daemon that waits for the total
     * never answers, and the modem waits forever. That is what that boot did -
     * md1:3, no request after that frame, nothing in the log but the hold.
     *
     * The vendor's own capture separates the two criteria with no exception in
     * either direction (_local/evidence/2026-11-15-fsd-ack-census, an_fsack7.py
     * over the same 2,596 frames): of the 137 0x1004 frames the 67 that are a
     * full 3,476-byte frame get no answer and all 70 shorter ones get one; of
     * the 160 0x1024 frames the 61 full ones are silent and all 99 shorter ones
     * are answered. The modem fills every part it does not mean to end - it
     * keeps a tail of a few bytes for the last one - so "shorter than the wire"
     * is "last part of the record", and the declared length is a number the
     * answer *carries*, not the condition it is sent on.
     *
     * The ack earlier rounds read as "the first part answered with the record's
     * total" (E56) is the last part's ack: the number it carries is the record's
     * total (the modem compares it with what it asked for) and the sequence word
     * it carries is that part's own, since fs_msg_note_request runs once per
     * frame. The value was right and the frame it was sent on was wrong.
     *
     * That is the second half of the same story. When this daemon answered every
     * part - the defect round fifty-four found - the extra answer was a frame in
     * one stream, so the modem could not drop it: it was read at the next
     * exchange, and every answer after it was read one exchange early. The 03:28
     * cell log shows that shape: its first record that spans frames is requests
     * 30 and 31, both answered, and the boot then leaves the vendor's inside the
     * same NV pass.
     *
     * A frame that arrives after its record is complete is the next record's
     * first part, so the criterion needs no case for it: the census holds no
     * such frame, and the rule that decides every frame it does hold is the
     * frame's size. */
    hold = len >= (size_t)FS_WIRE_CHUNK;
    if (hold) {
        /* named, because a request with no reply reads exactly like one that was
         * never answered on purpose (lg6151m-mdfs.c prints mdfs.noreply too) */
        SAY("mdfs.write-loose hold op=0x%x handle=%u frame=%zu: a part that "
            "fills the wire frame is not the record's last\n", op_id, h, len);
        return 0;
    }
    if (op_id == 0x1004u && plain_ack != 0u) {
        lg_ccci_wr32(written, plain_ack);
    } else {
        lg_ccci_wr32(written, n < 0 ? 0u : (uint32_t)n);
    }
    if (op_id == 0x1024u) {
        lg_ccci_wr32(head, s->cmptw_map);
        lg_ccci_wr32(head + 4, 0);
        lg_ccci_wr32(handle, h);
        /* The third packet is the record's length as the request declares it -
         * not the number of bytes this daemon managed to write.
         *
         * Measured on the vendor's own wire (2026-11-15, an_fsack7.py in
         * _local/evidence/2026-11-15-fsd-ack-census, over the same 2,596-frame
         * boot): six 16,384-byte composite records are each answered 16,384
         * although only 16,356 bytes arrive (the head is short of a full frame
         * by its name padding and the tail carries what is left). So the ack is
         * the modem's own figure echoed back, and a daemon that answers what it
         * wrote tells the modem its record is 28 bytes short.
         *
         * A cell boot of 2026-11-15 00:0x shows what that costs: the ack said
         * 16,352, the modem took the write and then read the record back with
         * its own dead handle (-1001, no frame on the wire) and restarted the
         * pass with "read data from file/cache fail[record_idx:1]
         * [section_count:0]" - the MC04_010 pass, which is where the boot
         * leaves the vendor's line. */
        lg_ccci_wr32(written, s->cmptw_len != 0u ? s->cmptw_len
                                               : (n < 0 ? 0u : (uint32_t)n));
        out[0].len = 8;
        out[0].data = head;
        out[1].len = 4;
        out[1].data = handle;
        out[2].len = 4;
        out[2].data = written;
        return fs_reply_packets(reply, cap, slot, 0x1024u, out, 3);
    }
    out[0].len = 4;
    out[0].data = status;
    out[1].len = 4;
    out[1].data = written;
    return fs_reply_packets(reply, cap, slot, 0x1004u, out, 2);
}

static size_t serve_write(struct fs_server *s, struct pkt_iter it, uint8_t *reply,
                          size_t cap, uint32_t slot)
{
    const uint8_t *a;
    uint32_t la;
    uint32_t h = 0;
    struct fs_packet out[2];
    uint8_t status[4] = { 0, 0, 0, 0 };
    uint8_t written[4];
    int fd;
    ssize_t n = -1;

    if (pkt_next(&it, &a, &la) != 0 || la < 4u)
        return 0;
    h = rd32(a);
    s->last_handle = h;
    if (pkt_next(&it, &a, &la) != 0)
        return 0;
    fd = handle_fd(s, h);
    if (fd >= 0)
        n = write(fd, a, la);
    lg_ccci_wr32(written, n < 0 ? 0u : (uint32_t)n);
    out[0].len = 4;
    out[0].data = status;
    out[1].len = 4;
    out[1].data = written;
    return fs_reply_packets(reply, cap, slot, 0x1004u, out, 2);
}

static size_t serve_close(struct fs_server *s, struct pkt_iter it, uint8_t *reply,
                          size_t cap, uint32_t slot)
{
    const uint8_t *a;
    uint32_t la;
    struct fs_packet out[1];
    uint8_t status[4] = { 0, 0, 0, 0 };

    if (pkt_next(&it, &a, &la) != 0 || la < 4u)
        return 0;
    handle_close(s, rd32(a), 1);
    out[0].len = 4;
    out[0].data = status;
    return fs_reply_packets(reply, cap, slot, 0x1005u, out, 1);
}

/* The vendor's own path converter (FUN_00405ca0), used by the two directory
 * ops. UTF-16LE to ASCII, "\\" to "/", and a ".." pair *ends the name there* -
 * its "can't use relative path for security" arm. Returns the length, or -1
 * when the name was cut at a pair (the caller decides what that means: CreateDir
 * carries on with the shorter name, RemoveDir answers -16). */
static int convert_name(const uint8_t *p, uint32_t len, char *out, size_t cap)
{
    size_t i;
    size_t n = 0;
    int cut = 0;

    if (len < 2u)
        return -1;
    for (i = 0; i + 1 < len; i += 2) {
        char ch = (char)p[i];

        if (p[i + 1] != 0)
            break;
        if (ch == '\0')
            break;
        if (n + 1 >= cap)
            return -1;
        if (ch == '\\')
            ch = '/';
        if (ch == '.' && n != 0 && out[n - 1] == '.') {
            out[n++] = ch;                      /* the vendor keeps both dots */
            cut = 1;
            break;
        }
        out[n++] = ch;
    }
    out[n] = '\0';
    if (n == 0)
        return -1;
    return cut ? -1 : (int)n;
}

/* 0x1007 CreateDir, from the vendor's own branch (FUN_00406218).
 *
 * One element, the path in UTF-16LE; the reply is one 4-byte code. Convert,
 * match the drive against the nine-row table, join the rest onto that root,
 * make the directory 0770, answer the code. Four answers are the vendor's own:
 * -19 when no row holds the path ("CreateDir: [error]file path not find"), -49
 * when the joined name does not fit the vendor's 0x1000 buffer, -2 when the
 * name does not convert at all, and the errno table's code when mkdir fails -
 * including -18 for "already there", because EEXIST is not one of the three
 * errors that table names. A ".." pair does not refuse here: the vendor
 * ignores its converter's return and creates the truncated name.
 *
 * The modem asks this once on every boot, "S:\mdota" (S: is /mnt/vendor, so
 * the directory is /mnt/vendor/mdota), in each of nine captured boots. Until
 * this round the daemon answered -2.
 */
static size_t serve_create_dir(struct fs_server *s, struct pkt_iter it,
                               uint8_t *reply, size_t cap, uint32_t slot)
{
    const uint8_t *a;
    uint32_t la;
    char modem[FS_PATH_MAX];
    char path[FS_PATH_MAX];
    struct fs_packet out[1];
    uint8_t code[4];
    int32_t ret = 0;
    int got;

    (void)s;
    if (pkt_next(&it, &a, &la) != 0 || la < 2u)
        return 0;
    got = convert_name(a, la, modem, sizeof modem);
    if (got == 0 || (got < 0 && modem[0] == '\0')) {
        SAY("mdfs.err op=0x1007 empty name\n");
        ret = -2;
    } else {
        if (fs_path_resolve(modem, path, sizeof path) != 0) {
            SAY("mdfs.err op=0x1007 no root holds %s\n", modem);
            ret = -19;                          /* file path not find */
        } else if (strlen(path) + 1u >= 0x1000u) {
            SAY("mdfs.err op=0x1007 path too long (%u)\n",
                (unsigned)strlen(path));
            ret = -49;
        } else {
            if (modem[0] == 'U') {
                /* U: is /mnt/vendor/mdlpm, and the vendor makes sure that row's
                 * own directory exists before it creates anything below it. */
                char lpm[FS_PATH_MAX];

                lpm[0] = '\0';
                if (fs_path_resolve("U:", lpm, sizeof lpm) == 0) {
                    struct stat st;

                    if (stat(lpm, &st) != 0)
                        (void)mkdir(lpm, 0770);
                }
            }
            if (mkdir(path, 0770) != 0)
                ret = (int32_t)errno_code(errno);
            SAY("mdfs.createdir name=%s path=%s ret=%d\n", modem, path,
                (int)ret);
        }
    }
    lg_ccci_wr32(code, (uint32_t)ret);
    out[0].len = 4;
    out[0].data = code;
    return fs_reply_packets(reply, cap, slot, 0x1007u, out, 1);
}

/* 0x1008 RemoveDir, the sibling (FUN_00406620). Same walk, rmdir instead of
 * mkdir - and one asymmetry that is the vendor's: it *checks* the converter's
 * return, so a ".." pair answers -16 where CreateDir would have carried on with
 * the cut name. No op ever asked for it on this board; it is here because the
 * pair was read out together and a refusal on the sibling would be the same
 * defect one op over. */
static size_t serve_remove_dir(struct fs_server *s, struct pkt_iter it,
                               uint8_t *reply, size_t cap, uint32_t slot)
{
    const uint8_t *a;
    uint32_t la;
    char modem[FS_PATH_MAX];
    char path[FS_PATH_MAX];
    struct fs_packet out[1];
    uint8_t code[4];
    int32_t ret = 0;

    (void)s;
    if (pkt_next(&it, &a, &la) != 0 || la < 2u)
        return 0;
    if (convert_name(a, la, modem, sizeof modem) < 0) {
        SAY("mdfs.err op=0x1008 name does not convert\n");
        ret = -16;                              /* the vendor's 0xfffffff0 */
    } else if (fs_path_resolve(modem, path, sizeof path) != 0) {
        SAY("mdfs.err op=0x1008 no root holds %s\n", modem);
        ret = -19;
    } else if (strlen(path) + 1u >= 0x1000u) {
        SAY("mdfs.err op=0x1008 path too long (%u)\n", (unsigned)strlen(path));
        ret = -49;
    } else {
        if (rmdir(path) != 0)
            ret = (int32_t)errno_code(errno);
        SAY("mdfs.removedir name=%s path=%s ret=%d\n", modem, path, (int)ret);
    }
    lg_ccci_wr32(code, (uint32_t)ret);
    out[0].len = 4;
    out[0].data = code;
    return fs_reply_packets(reply, cap, slot, 0x1008u, out, 1);
}
static size_t serve_size(struct fs_server *s, struct pkt_iter it, uint8_t *reply,
                         size_t cap, uint32_t slot)
{
    const uint8_t *a;
    uint32_t la;
    uint32_t h = 0;
    struct fs_packet out[2];
    uint8_t status[4] = { 0, 0, 0, 0 };
    uint8_t size[4] = { 0, 0, 0, 0 };
    struct stat st;
    int fd;

    if (pkt_next(&it, &a, &la) != 0 || la < 4u)
        return 0;
    h = rd32(a);
    fd = handle_fd(s, h);
    if (fd >= 0 && fstat(fd, &st) == 0)
        lg_ccci_wr32(size, (uint32_t)st.st_size);
    else
        status[0] = 0xFF;
    out[0].len = 4;
    out[0].data = status;
    out[1].len = 4;
    out[1].data = size;
    return fs_reply_packets(reply, cap, slot, 0x1009u, out, 2);
}

/* Copy one file onto another, truncating the destination. The two NVRAM views
 * are separate mounts, so a move between them is EXDEV and the vendor's daemon
 * moves the bytes itself (measured: X:\MC00_007 -> Y:\MC00_007 answered 0). */
int fs_copy_path(const char *src, const char *dst)
{
    static uint8_t buf[16384];
    int in;
    int out;
    int rc = 0;
    ssize_t n;

    in = open(src, O_RDONLY);
    if (in < 0)
        return -1;
    out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (out < 0) {
        close(in);
        return -1;
    }
    while ((n = read(in, buf, sizeof buf)) > 0) {
        if (write(out, buf, (size_t)n) != n) {
            rc = -1;
            break;
        }
    }
    if (n < 0)
        rc = -1;
    close(in);
    if (close(out) != 0)
        rc = -1;
    if (rc != 0)
        (void)unlink(dst);
    return rc;
}

/* Rename inside the source's own directory, keeping the destination's base
 * name. Used when the destination root is a drive letter we have not measured:
 * the file must survive the move even when we cannot place the target. */
static int dst_beside_src(const char *src, const char *dst_modem, char *out,
                          size_t cap)
{
    const char *base = dst_modem;
    const char *p;
    size_t n = 0;

    for (p = dst_modem; *p != '\0'; p++) {
        if (*p == '\\' || *p == '/')
            base = p + 1;
    }
    if (*base == '\0')
        return -1;
    for (p = src; *p != '\0'; p++) {
        if (n + 1 >= cap)
            return -1;
        out[n++] = *p;
    }
    while (n > 0 && out[n - 1] != '/')
        n--;
    if (n == 0)
        return -1;
    for (p = base; *p != '\0'; p++) {
        if (n + 1 >= cap)
            return -1;
        out[n++] = *p;
    }
    out[n] = '\0';
    return 0;
}

/* 0x100c carries three packets: the source name, the destination name and a
 * flag word. The vendor's FUN_00409990 reads the flag as
 *
 *   bit 0      copy the content from src to dst
 *   bit 1      delete the source afterwards (the real "move")
 *   bit 16     the destination may already exist: remove it before the copy
 *
 * and answers -2 ("Move: [error]invaid file flag") for any other bit. Without
 * bit 1 the source stays where it is: that is not a move, it is the copy the
 * modem's own read/move/re-read cycle needs. Measured 2026-11-14: all 509
 * moves of a cold cell carry 0x10001, and the vendor boot reads X:\MC09_000
 * again after moving it to Y:. A daemon that unlinked the source on every
 * cross-mount copy broke that cycle and the modem looped forever (round
 * thirty-nine). */
#define MOVE_COPY 0x1u
#define MOVE_DELETE_SRC 0x2u
#define MOVE_DST_EXISTS 0x10000u

/* Delete the destination if it is there, the way the flag's bit 16 asks for.
 * A destination that is not a regular file is left alone; creat(2) below then
 * fails on its own terms instead of removing a directory. */
static void move_clear_dst(const char *dst, int *code)
{
    struct stat st;

    if (lstat(dst, &st) != 0 || !S_ISREG(st.st_mode))
        return;
    if (unlink(dst) != 0 && errno != ENOENT) {
        SAY("mdfs.move clear %s: %s\n", dst, strerror(errno));
        *code = (int)errno_code(errno);
    }
}

static size_t serve_move(struct fs_server *s, struct pkt_iter it, uint8_t *reply,
                         size_t cap, uint32_t slot)
{
    const uint8_t *a;
    uint32_t la;
    struct fs_packet out[1];
    uint8_t word[4];
    char src_m[FS_PATH_MAX];
    char dst_m[FS_PATH_MAX];
    char src[FS_PATH_MAX];
    char dst[FS_PATH_MAX];
    int have_src;
    int have_dst;
    int have_flag = 0;
    uint32_t flag = 0;
    uint32_t code = 0;

    (void)s; /* the move needs no handle table */
    if (pkt_next(&it, &a, &la) != 0)
        return 0;
    have_src = name_of(a, la, src_m, sizeof src_m) == 0;
    if (have_src && fs_path_resolve(src_m, src, sizeof src) != 0)
        have_src = fs_path_resolve_any(src_m, src, sizeof src, NULL) == 0;
    if (pkt_next(&it, &a, &la) != 0)
        return 0;
    have_dst = name_of(a, la, dst_m, sizeof dst_m) == 0;
    if (have_dst && fs_path_resolve(dst_m, dst, sizeof dst) != 0)
        have_dst = dst_beside_src(src, dst_m, dst, sizeof dst) == 0;
    if (pkt_next(&it, &a, &la) == 0 && la == 4u) {
        flag = rd32(a);
        have_flag = 1;
    }

    if (!have_flag) {
        /* The shape before the flag was read here. Keep it: a two-packet
         * request still arrives with a name pair or a lone source, and
         * silence is worse than the old behaviour. */
        if (have_src && have_dst) {
            if (strcmp(src, dst) != 0 && fs_copy_path(src, dst) != 0) {
                SAY("mdfs.move fail %s -> %s\n", src, dst);
                code = (uint32_t)errno_code(errno);
            } else {
                SAY("mdfs.move %s -> %s (no flag)\n", src, dst);
            }
        } else if (have_src) {
            if (unlink(src) == 0)
                SAY("mdfs.delete %s\n", src);
            else if (errno != ENOENT)
                code = (uint32_t)errno_code(errno);
        } else {
            code = ERR_NOTFOUND;
        }
    } else if ((flag & (MOVE_COPY | MOVE_DELETE_SRC)) == 0u ||
               (flag & 0xfffefffcu) != 0u) {
        SAY("mdfs.move %s -> %s: invalid flag 0x%x -> -2\n", src_m, dst_m, flag);
        code = ERR_UNKNOWN;
    } else if (!have_src || !have_dst) {
        SAY("mdfs.move %s -> %s: no root holds it -> -19\n", src_m, dst_m);
        code = ERR_NOTFOUND;
    } else {
        int rc = 0;

        if (strcmp(src, dst) == 0) {
            /* the vendor refuses this ("move to the same path") with -18 */
            SAY("mdfs.move %s: move to the same path -> -18\n", src);
            rc = 1;
            code = 0xFFFFFFEEu;
        }
        if (rc == 0 && (flag & MOVE_DST_EXISTS) != 0u) {
            int c = 0;

            move_clear_dst(dst, &c);
            if (c != 0) {
                rc = 1;
                code = (uint32_t)c;
            }
        }
        if (rc == 0 && (flag & MOVE_COPY) != 0u && fs_copy_path(src, dst) != 0) {
            SAY("mdfs.move fail %s -> %s: %s -> %d\n", src, dst,
                strerror(errno), (int)errno_code(errno));
            rc = 1;
            code = errno_code(errno);
        }
        if (rc == 0 && (flag & MOVE_DELETE_SRC) != 0u && unlink(src) != 0) {
            SAY("mdfs.move unlink %s: %s\n", src, strerror(errno));
            rc = 1;
            code = errno_code(errno);
        }
        if (rc == 0)
            SAY("mdfs.move %s -> %s flag=0x%x\n", src, dst, flag);
    }
    lg_ccci_wr32(word, code);
    out[0].len = 4;
    out[0].data = word;
    return fs_reply_packets(reply, cap, slot, 0x100cu, out, 1);
}

/* The parameter block, word for word as the modem sends it (measured on a
 * composite read of Z:\BITMAP, whose eighth word is 1932 - the record length):
 *
 *   +0  opid_map      +20 offset      +36 handle (write block only)
 *   +4  reserved      +24 whence
 *   +8  reserved      +28 reserved
 *   +12 flag          +32 length
 *   +16 timestamp     +40 timestamp (write block only)
 *
 * The block is 40 bytes for a read and 44 for a write. The read's length word
 * is what the modem expects back: it compares the reply's byte count against
 * it and reports "CMPT_R 25:25, read len(exp/r)" when they differ. */
int fs_params_parse(const uint8_t *p, uint32_t len, struct fs_params *out)
{
    if (len < 40u)
        return -1;
    out->map = rd32(p);
    out->flag = rd32(p + 12);
    out->offset = rd32(p + 20);
    out->whence = rd32(p + 24);
    out->timestamp = rd32(p + 16);
    if (len >= 44u) {
        /* A write block is 44 bytes and is not the read block plus a tail:
         * every field before the length sits one word earlier. The vendor
         * daemon's own decode of these frames prints `Offset:160 Whence:0
         * Length:16384 file_handle:-1`, and reading the offset from the read
         * block's word (+20) yields 0 - which wrote the head of a record
         * instead of its body (measured: MTBT_000 differed at byte 1 where
         * the vendor's differed at byte 161). */
        out->offset = rd32(p + 16);
        out->whence = rd32(p + 20);
        out->length = rd32(p + 28);
        out->handle = rd32(p + 32);
        out->timestamp = rd32(p + 40);
    } else {
        out->length = rd32(p + 32);
        out->handle = 0;
    }
    /* A map of all ones is CCCI_MAGIC_NUM, not an opid_map. A block that
     * carries it is fill, and following it seeks the file to 4 GiB: measured,
     * a 2,660-byte write at offset 0xffffffff left a 4.3 GB sparse record and
     * the modem asserted. No real request has carried this map. */
    if (out->map == 0xFFFFFFFFu)
        return -1;
    return 0;
}

/* A composite read answers the length the request asks for, up to this many
 * data bytes. The modem asks for a whole NVRAM record and checks the count it
 * gets back against that length ("CMPT_R 29:29, read len(exp/r):2000:2614"),
 * so a short answer is an error on its side, not a truncation it retries. A
 * 5,284-byte reply was rejected by port_dev_write with "Out of memory" because
 * it is over CCCI_MTU (port_proxy.c:615); the records seen so far are 1,932
 * and 2,614 bytes, both of which fit. */
#define FS_CMPT_READ_MAX 8192u

/* The largest reply the port will carry. port_dev_write refuses anything above
 * CCCI_MTU + the file-service header (3456 + 20, port_proxy.c:615) with -ENOMEM,
 * so a bigger reply is not a slow reply - it is no reply at all. A composite
 * read of a large record has to answer the largest frame that fits and let the
 * modem ask for the rest (measured: a 43,808-byte record read as one request). */
#define FS_REPLY_MAX (FS_WIRE_CHUNK + 20u)

/* The step word. The vendor dispatcher logs block+0 as "opid_map", but for a
 * composite op that word selects steps, and the two composite ops number them
 * differently (vendor `ccci_fsd`, sha256 c1b6e095..., `FUN_00401af0`: the
 * 0x1022 branch at 0x4034f0, the 0x1024 branch at 0x4031f0):
 *
 *   0x1022 read   0x01 read flag (mandatory) | 0x02 size | 0x04 seek
 *                 0x08 read data | 0x10 close
 *   0x1024 write  0x01 open, when the block carries no handle | 0x04 seek
 *                 0x20 write data | 0x10 close
 *
 * Measured (the vendor daemon's own trace from 2026-11-12, 154 composite-write
 * replies): reads arrive as 0x1d - open, seek, read, close, no size - and
 * writes as 0x25 (open, seek, write), 0x31 (open, write, close), 0x35 and
 * 0xa5; every write block carried `file_handle:-1`, so the vendor always took
 * its bit-0 "open it" route. Every measured word sets the bit its step needs,
 * which is why ignoring the word worked; a request that clears a bit is
 * answered with the vendor's own refusal instead of being served anyway. */
#define FS_CMPT_DO        0x01u /* read: the read flag, write: open this name */
#define FS_CMPT_SIZE      0x02u
#define FS_CMPT_SEEK      0x04u
#define FS_CMPT_R_DATA    0x08u
#define FS_CMPT_CLOSE     0x10u
#define FS_CMPT_W_DATA    0x20u

/* The vendor's step refusals, as its own log words them. A composite read
 * without its flag never opens the file; a write without a handle and without
 * the open bit never opens one either. */
#define FS_ERR_NO_READ_FLAG  0xfffffff9u
#define FS_ERR_NO_HANDLE     0xfffffffeu
#define FS_ERR_OPEN_FAIL     0xffffffffu
#define FS_ERR_SIZE_FAIL     0xfffffffeu
#define FS_ERR_SEEK_FAIL     0xfffffffdu
#define FS_ERR_DATA_FAIL     0xfffffffcu
#define FS_ERR_CLOSE_FAIL    0xfffffffbu
#define FS_ERR_NO_CLOSE_FLAG 0xfffffffau

/* A composite read whose step fails. The shape is not inferred: the vendor's
 * own bytes for exactly this request are captured in
 * _local/evidence/2026-11-13-ccci-daemons/a18-dev5-vendor-fsd.log (`TX` of
 * the second 0x1022 that names NVRA56C1012), and the replay fixtures carry the
 * same exchange:
 *
 *     tests/data/fsd-trace-dev{5,7}.tsv, op 0x1022
 *     z1:Z:<sep>NVRA56C1012.log h:1900...0700...
 *     expect 0xffff1022:4:8,4,4,0:-,607348232,0,-
 *
 * - four packets of {8, 4, 4, 0}: a head of `[0][errno]`, an mtime-shaped
 * word, a ZERO byte count and NO payload. The head is the field the fixture
 * cannot express (its writer prints `-` for any element that is not one word),
 * which is why the four board trials missed it: the first word is the map of
 * the steps that *ran*, and a read that failed before its first step ran none.
 * A successful read of the same log answers `19 00 00 00 | 00 00 00 00` - the
 * request's own step map, then a zero status - so the failing answer's first
 * word is 0 and not the map. The modem's own log names the second word: the
 * same request in a vendor boot prints
 * `[E][OP:FS_OP_CMPTREAD][hd:-9][ret:-9][bt:133][spend:3362]`, so the status
 * word carries the errno the failing call returned (-9, ENOENT), and the
 * mtime-shaped word (607,348,232 here) is not uninitialised memory: it is the
 * request's own cached timestamp, echoed. Measured over all six 0x1022
 * exchanges of the capture, the reply's second packet is the request block's
 * word at +16 every time (DEV_INFO 0x243365e8, MTBT_000 0x24336508, BITMAP
 * 0x24336598, NV0S_000 0x24336458, NV01_000 0x243364f8, NVRA56C1012.log
 * 0x24336608), so the vendor's reply struct starts as a copy of the request
 * and only the success path overwrites the timestamp with the file's. This
 * daemon echoes it in both arms now, which is why the fixture's second element
 * is a match rather than an explained row.
 *
 * Two shapes were measured on the board and are *not* this one, which is why
 * they are written down: a zero status word prints `hd:0][ret:0` (the modem
 * reads the pair from that word), and a payload of the requested length instead
 * of none moves its assert from 222 ms to 10 ms without removing it. */
static unsigned refuse_delay_us;

void fs_set_refuse_delay(unsigned us)
{
    refuse_delay_us = us;
}

static size_t cmpt_read_refuse(struct fs_server *s, uint8_t *reply, size_t cap,
                               uint32_t slot, uint32_t status, uint32_t ts)
{
    struct fs_packet out[4];
    uint8_t head[8];
    uint8_t stamp[4];
    uint8_t zero[4] = { 0, 0, 0, 0 };

    if (refuse_delay_us) {
        /* nanosleep, not usleep: this file is POSIX 2008 and usleep left it. */
        struct timespec ts;

        ts.tv_sec = (time_t)(refuse_delay_us / 1000000u);
        ts.tv_nsec = (long)(refuse_delay_us % 1000000u) * 1000L;
        while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
            ;
    }

    /* The head's first word is the map of the steps that *ran*, and a read that
     * failed before its first step ran none: the vendor answers zero there and
     * the step map only on success (19 00 00 00 | 00 00 00 00 for a good read of
     * the same log, 00 00 00 00 | f7 ff ff ff for the failing one, both quoted
     * from the daemon's own bytes in
     * _local/evidence/2026-11-13-ccci-daemons/a18-dev5-vendor-fsd.log). Echoing
     * the request's map here is what made the modem assert: it read a map that
     * claimed the steps had run against an empty payload. */
    lg_ccci_wr32(head, 0);
    lg_ccci_wr32(head + 4, status);
    lg_ccci_wr32(stamp, ts);
    lg_ccci_wr32(zero, 0);
    out[0].len = 8;
    out[0].data = head;
    out[1].len = 4;
    out[1].data = stamp;
    out[2].len = 4;
    out[2].data = zero;
    out[3].len = 0;
    out[3].data = s->scratch;
    return fs_reply_packets(reply, cap < FS_REPLY_MAX ? cap : FS_REPLY_MAX, slot,
                            0x1022u, out, 4);
}

/* The "nothing to hand over" composite read: the map word echoed, a zero
 * mtime, a zero length and an empty payload. */
static size_t empty_cmpt_read(struct fs_server *s, uint8_t *reply, size_t cap,
                              uint32_t slot, uint32_t map, uint32_t ts)
{
    struct fs_packet out[4];
    uint8_t head[8];
    uint8_t stamp[4];
    uint8_t word[4] = { 0, 0, 0, 0 };

    lg_ccci_wr32(head, map);
    lg_ccci_wr32(head + 4, 0);
    lg_ccci_wr32(stamp, ts);
    out[0].len = 8;
    out[0].data = head;
    out[1].len = 4;
    out[1].data = stamp;
    out[2].len = 4;
    out[2].data = word;
    out[3].len = 0;
    out[3].data = s->scratch;
    return fs_reply_packets(reply, cap < FS_REPLY_MAX ? cap : FS_REPLY_MAX, slot,
                            0x1022u, out, 4);
}

/* One logical packet list, split across frames (defined with the bulk read). */
static size_t fs_stream_packets(struct fs_server *s, uint32_t op_id,
                                const struct fs_packet *out, uint32_t count,
                                fs_emit_fn emit, void *ctx);

static size_t serve_cmpt_read(struct fs_server *s, struct pkt_iter it,
                              uint8_t *reply, size_t cap, uint32_t slot,
                              fs_emit_fn emit, void *ctx)
{
    const uint8_t *a;
    uint32_t la;
    struct fs_packet out[4];
    struct fs_params par;
    char modem[FS_PATH_MAX];
    char path[FS_PATH_MAX];
    uint8_t head[8];
    uint8_t mtime[4] = { 0, 0, 0, 0 };
    uint8_t got[4] = { 0, 0, 0, 0 };
    int fd;
    ssize_t n = -1;
    uint32_t status = 0;

    if (pkt_next(&it, &a, &la) != 0)
        return 0;
    if (name_of(a, la, modem, sizeof modem) != 0)
        return 0;
    if (pkt_next(&it, &a, &la) != 0)
        return 0;
    if (fs_params_parse(a, la, &par) != 0)
        return 0;
    /* The vendor daemon's own trace line, word for word, so a cell's log can be
     * read beside the vendor's: `CMPT File name:... opid_map:... Flag:...
     * Offset:... Whence:... Length:...`. Its read branch prints the word at
     * block+40 where the length lives at +32, so the vendor's own trace reports
     * junk there; this one prints the length it actually reads with. */
    /* Stamp is this daemon's addition, not the vendor's: block+16 is the word
     * the vendor echoes into the failure reply's second packet, and a cell needs
     * both ends of that echo in one log to tell "we echoed what the modem sent"
     * from "the modem sent something else this boot". */
    SAY("CMPT File name:%s opid_map:0x%08x Flag:0x%08x Offset:%d Whence:%d "
        "Length:%d Stamp:0x%08x\n",
        modem, par.map, par.flag, (int)par.offset, (int)par.whence,
        (int)par.length, par.timestamp);
    if ((par.map & FS_CMPT_DO) == 0) {
        /* The vendor refuses before it opens anything (0x4034f4). */
        SAY("cmpt_Read, miss read flag\n");
        return cmpt_read_refuse(s, reply, cap, slot, FS_ERR_NO_READ_FLAG,
                                par.timestamp);
    }
    if (fs_path_resolve(modem, path, sizeof path) != 0 &&
        fs_path_resolve_any(modem, path, sizeof path, NULL) != 0) {
        /* No root holds it. Answer empty, never silently: one unanswered
         * request blocks the modem's file client for its whole timeout and it
         * comes back with a dead handle (measured 2026-11-12, Y:/MTBT_000). */
        SAY("mdfs.cmpt unresolvable %s\n", modem);
        return empty_cmpt_read(s, reply, cap, slot, par.map, par.timestamp);
    }
    fd = open_for(path, par.flag);
    if (fd < 0) {
        /* A file that is not there is a *failed* composite read, not an empty
         * one: the vendor answers its open-fail code in the status word
         * (0x4034f8, "cmpt_Read, open fail"), and the modem branches on it.
         * Measured on the control boot - a read of Z:<sep>NVRA56C1012.log, which
         * does not exist, is answered in both code words with the errno and the
         * modem logs `[E][OP:FS_OP_CMPTREAD][hd:-9][ret:-9]` and takes its
         * "no log yet" path. The two alternatives both fail: the empty read
         * (both words zero) sends it down the "the file is there and holds
         * nothing" path, and a generic -1 code is *also* fatal - each boots to
         * nv_extrn_rd_mlt_rcd() with a 16-byte buffer and an
         * NV_ASSERT:[ID:0xF000] 18 ms later. The errno is the contract. */
        SAY("mdfs.cmpt fail %s: %s\n", path, strerror(errno));
        return cmpt_read_refuse(s, reply, cap, slot,
                                (uint32_t)errno_code(errno), par.timestamp);
    }
    if ((par.map & FS_CMPT_SEEK) != 0 &&
        lseek(fd, (off_t)par.offset,
              par.whence == 1 ? SEEK_CUR
                              : (par.whence == 2 ? SEEK_END : SEEK_SET)) < 0) {
        SAY("cmpt_Read, Seek fail\n");
        close(fd);
        return cmpt_read_refuse(s, reply, cap, slot, FS_ERR_SEEK_FAIL,
                                par.timestamp);
    }
    if ((par.map & FS_CMPT_R_DATA) != 0) {
        /* How much of the record one request may carry. A single frame
         * holds header, four packet headers and payload - about 3,400
         * bytes - and a record the modem reads in one composite request is
         * far larger (43,808 measured on MC04_010), so an answer that has
         * to fit one frame is a truncated record and the modem's length
         * check kills the boot. With a writer the whole record is read and
         * the reply streams, exactly as the vendor streams its own
         * (verified shape: 3,456-byte chunks, more-follows marker).
         * Without one, fall back to the old single-frame window. */
        size_t room = sizeof s->scratch;

        if (emit == NULL) {
            size_t limit = FS_REPLY_MAX > FS_MSG_HDR + 32u
                               ? FS_REPLY_MAX - (FS_MSG_HDR + 32u)
                               : 0u;

            room = cap > FS_MSG_HDR + 32u ? cap - (FS_MSG_HDR + 32u) : 0u;
            if (room > FS_CMPT_READ_MAX)
                room = FS_CMPT_READ_MAX;
            if (room > limit)
                room = limit;
        }
        if (par.length > (uint32_t)room) {
            SAY("mdfs.cmpt clip %s want=%u room=%zu\n", path, par.length, room);
            par.length = (uint32_t)room;
        }
        n = read(fd, s->scratch, par.length);
        SAY("mdfs.cmpt read %s want=%u got=%zd off=%u\n", path, par.length, n,
            par.offset);
        if (n < 0) {
            SAY("cmpt_Read, read fail\n");
            close(fd);
            return cmpt_read_refuse(s, reply, cap, slot, FS_ERR_DATA_FAIL,
                            par.timestamp);
        }
    } else {
        /* no data step: nothing is read (unmeasured - every composite read seen
         * on this board carries the 0x08 bit) */
        n = 0;
    }
    /* The reply's second element is the request's own timestamp, echoed - not
     * the file's mtime. Measured over all six 0x1022 exchanges of the capture:
     * DEV_INFO 0x243365e8, MTBT_000 0x24336508, BITMAP 0x24336598, NV0S_000
     * 0x24336458, NV01_000 0x243364f8, NVRA56C1012.log 0x24336608, each equal
     * to the request block's word at +16. The modem sends the value it has
     * cached for the file, so echoing it says "unchanged", which is what the
     * vendor answers for every one of those reads; a source daemon has no such
     * store, and answering the file's mtime instead is a number the modem has
     * never seen. */
    lg_ccci_wr32(mtime, par.timestamp);
    if ((par.map & FS_CMPT_CLOSE) != 0) {
        if (close(fd) != 0) {
            SAY("cmpt_Read, close fail\n");
            return cmpt_read_refuse(s, reply, cap, slot, FS_ERR_CLOSE_FAIL,
                               par.timestamp);
        }
    } else {
        /* The vendor answers 0xfffffffa here and closes anyway, so the handle
         * does not leak; the bytes it did read still go back. */
        SAY("cmpt_Read, miss close flag\n");
        close(fd);
        status = FS_ERR_NO_CLOSE_FLAG;
    }
    lg_ccci_wr32(head, par.map);
    lg_ccci_wr32(head + 4, status);
    lg_ccci_wr32(got, (uint32_t)n);
    out[0].len = 8;
    out[0].data = head;
    out[1].len = 4;
    out[1].data = mtime;
    out[2].len = 4;
    out[2].data = got;
    out[3].len = (uint32_t)n;
    out[3].data = s->scratch;
    {
        /* A frame is capped by the wire, not by the caller's buffer: the
         * port refuses more than FS_REPLY_MAX whatever room the caller has. */
        size_t effective = cap < FS_REPLY_MAX ? cap : FS_REPLY_MAX;
        size_t len = fs_reply_packets(reply, effective, slot, 0x1022u, out, 4);

        if (len == 0 && emit != NULL) {
            /* the answer is a stream, not a frame: the epilogue reads
             * s->streamed and sends nothing more */
            len = fs_stream_packets(s, 0x1022u, out, 4, emit, ctx);
            SAY("mdfs.cmpt stream %s n=%zd bytes=%zu\n", path, n, len);
            return 0;
        }
        return len;
    }
}

/* The handle already open on this path, or a new one. A composite write keeps
 * its file open: the reply carries the handle and the modem uses it for the
 * next write to the same name (the vendor answers 2 for the file it just
 * opened), and a reply of 0 is read as -1 and fails the write. */
static uint32_t handle_for_path(struct fs_server *s, const char *path, int create,
                                int *fd_out)
{
    int i;
    int fd;
    uint32_t h;

    for (i = 0; i < FS_MAX_HANDLES; i++) {
        if (s->fd[i] >= 0 && strcmp(s->path[i], path) == 0) {
            /* A slot is not a file: the same entry can survive the descriptor
             * being closed and its number given to another file, so the slot
             * answers only when its descriptor still resolves to path. */
            if (fd_names_path(s->fd[i], path)) {
                *fd_out = s->fd[i];
                return s->hval[i];
            }
            SAY("mdfs.handle slot %d stale for %s: reopening\n", i, path);
            (void)close(s->fd[i]);
            s->fd[i] = -1;
            s->hval[i] = 0;
            s->path[i][0] = '\0';
        }
    }
    fd = create ? open(path, O_RDWR | O_CREAT, 0666) : open(path, O_RDWR);
    if (fd < 0)
        return 0;
    *fd_out = fd;
    h = handle_alloc(s, fd, path);
    if (h == 0) {
        /* Thirty-two slots, and the modem never closes a record it wrote by
         * path, so one boot fills the table and every later write would be
         * refused - which the modem reads as a failed record. Keep the handle
         * the last part used and forget the rest; the modem holds at most two
         * files at a time (measured, round forty-six), so the survivors are
         * the ones that matter. */
        int kept = 0;

        SAY("mdfs.handle table full: forgetting every slot but %u\n",
            s->last_handle);
        for (i = 0; i < FS_MAX_HANDLES; i++) {
            if (s->fd[i] < 0 || s->hval[i] == s->last_handle) {
                kept++;
                continue;
            }
            (void)close(s->fd[i]);
            s->fd[i] = -1;
            s->hval[i] = 0;
            s->path[i][0] = '\0';
        }
        SAY("mdfs.handle table freed, %d slots in use\n", kept);
        h = handle_alloc(s, fd, path);
    }
    if (h == 0) {
        (void)close(fd);
        *fd_out = -1;
    }
    return h;
}

/* A composite write that performs no step: the map word echoed, the refusal
 * code beside it, a zero handle and a zero length - the shape the vendor
 * answers when it has neither a handle nor the open bit (0x4032xx). */
static size_t cmptw_refuse(struct fs_server *s, uint8_t *reply, size_t cap,
                           uint32_t slot, uint32_t map, uint32_t code)
{
    struct fs_packet out[3];
    uint8_t head[8];
    uint8_t zero[4] = { 0, 0, 0, 0 };

    (void)s;
    lg_ccci_wr32(head, map);
    lg_ccci_wr32(head + 4, code);
    out[0].len = 8;
    out[0].data = head;
    out[1].len = 4;
    out[1].data = zero;
    out[2].len = 4;
    out[2].data = zero;
    return fs_reply_packets(reply, cap, slot, 0x1024u, out, 3);
}

static size_t serve_cmpt_write(struct fs_server *s, struct pkt_iter it,
                               uint8_t *reply, size_t cap, uint32_t slot)
{
    const uint8_t *a;
    uint32_t la;
    struct fs_packet out[3];
    struct fs_params par;
    char modem[FS_PATH_MAX];
    char path[FS_PATH_MAX];
    uint8_t head[8];
    uint8_t handle[4];
    uint8_t wrote[4] = { 0, 0, 0, 0 };
    int fd = -1;
    uint32_t h = 0;
    ssize_t n = -1;
    if (pkt_next(&it, &a, &la) != 0)
        return 0;
    if (name_of(a, la, modem, sizeof modem) != 0)
        return 0;
    if (pkt_next(&it, &a, &la) != 0)
        return 0;
    if (fs_params_parse(a, la, &par) != 0)
        return 0;
    if (pkt_next(&it, &a, &la) != 0)
        return 0;
    /* The vendor's own write trace, which prints the length it actually writes
     * (block+28) rather than the read block's word. */
    SAY("CMPTW File name:%s opid_map:0x%08x Flag:0x%08x Offset:%d Whence:%d Length:%d file_handle:%d\n",
        modem, par.map, par.flag, (int)par.offset, (int)par.whence,
        (int)par.length, (int)par.handle);
    /* A block that still carries -1 names its file and needs the open bit; one
     * that carries a handle continues on that file without it (the vendor's
     * `(long)local_4160 < 0` split, 0x4032xx). */
    if ((int32_t)par.handle < 0 && (par.map & FS_CMPT_DO) == 0) {
        SAY("cmpt_write, no HandleIndex fail\n");
        return cmptw_refuse(s, reply, cap, slot, par.map, FS_ERR_NO_HANDLE);
    }
    if (fs_path_resolve(modem, path, sizeof path) != 0 &&
        fs_path_resolve_any(modem, path, sizeof path, NULL) != 0) {
        /* nothing to write into: say so instead of leaving the modem waiting */
        SAY("mdfs.cmptw unresolvable %s\n", modem);
        lg_ccci_wr32(head, par.map);
        lg_ccci_wr32(head + 4, 0);
        lg_ccci_wr32(handle, 0u);
        lg_ccci_wr32(wrote, 0u);
        out[0].len = 8;
        out[0].data = head;
        out[1].len = 4;
        out[1].data = handle;
        out[2].len = 4;
        out[2].data = wrote;
        return fs_reply_packets(reply, cap, slot, 0x1024u, out, 3);
    }
    /* a composite write creates its target: the modem writes records into
     * files the first boot has to make (measured: MTBT_000, flag 0x01010000) */
    h = handle_for_path(s, path, 1, &fd);
    if (fd >= 0 && h != 0) {
        if ((par.map & FS_CMPT_SEEK) != 0 &&
            lseek(fd, (off_t)par.offset,
                  par.whence == 1 ? SEEK_CUR
                                  : (par.whence == 2 ? SEEK_END : SEEK_SET)) < 0) {
            SAY("cmpt_Write, Seek fail\n");
            handle_close(s, h, 1);
            return cmptw_refuse(s, reply, cap, slot, par.map,
                                FS_ERR_SEEK_FAIL);
        }
        if ((par.map & FS_CMPT_W_DATA) != 0) {
            off_t pos = -1, eof = -1;
            int wrc = write_checked(fd, a, la, &pos, &eof, &n);

            if (wrc != 0) {
                SAY("cmpt_Write, write fail pos=%lld eof=%lld len=%u ret=%d\n",
                    (long long)pos, (long long)eof, la, wrc);
                handle_close(s, h, 1);
                return cmptw_refuse(s, reply, cap, slot, par.map,
                                    wrc == -2 ? FS_ERR_SEEK_FAIL : FS_ERR_DATA_FAIL);
            }
            SAY("mdfs.cmptw %s offset=%u len=%u -> %zd (handle %u)\n", path,
                par.offset, la, n, h);
        }
        if ((par.map & FS_CMPT_CLOSE) != 0) {
            /* 0x31 and 0x35 close their file in the same request; 0x25 does not,
             * which is what keeps a record open across its parts. */
            handle_close(s, h, 1);
        }
    } else {
        SAY("cmpt_Write, open fail\n");
        return cmptw_refuse(s, reply, cap, slot, par.map, FS_ERR_OPEN_FAIL);
    }
    /* This part completes a record in one frame, and a part that follows it
     * carries no name and continues on this handle, so the record state belongs
     * here too, not only in the loose path. */
    s->last_handle = h;
    s->cmptw_map = par.map & ~FS_CMPT_REQ_ONLY;
    /* The third packet is the record's length as the request states it, not
     * a byte count: all 154 composite-write replies in the vendor capture
     * carry the request's Length (44, 1932, 272, up to 16,384), whichever
     * part it was. Remember it so a continuation, which carries no
     * parameters, can state the same number. */
    s->cmptw_len = par.length;
    lg_ccci_wr32(head, par.map & ~FS_CMPT_REQ_ONLY);
    lg_ccci_wr32(head + 4, 0);
    lg_ccci_wr32(handle, h);
    lg_ccci_wr32(wrote, s->cmptw_len);
    out[0].len = 8;
    out[0].data = head;
    out[1].len = 4;
    out[1].data = handle;
    out[2].len = 4;
    out[2].data = wrote;
    return fs_reply_packets(reply, cap, slot, 0x1024u, out, 3);
}

size_t fs_serve(struct fs_server *s, const uint8_t *req, size_t req_len,
                uint8_t *reply, size_t cap)
{
    return fs_serve_emit(s, req, req_len, reply, cap, NULL, NULL);
}

static ssize_t read_exact(int fd, uint8_t *buf, size_t n)
{
    size_t got = 0;

    while (got < n) {
        ssize_t r = read(fd, buf + got, n - got);

        if (r < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (r == 0)
            break;
        got += (size_t)r;
    }
    return (ssize_t)got;
}

/* 0x1003 is a bulk read of an open handle. Measured against the vendor daemon:
 * the answer is a stream of frames - the first declares how many bytes are
 * coming and carries as much of the file as fits, every further frame is
 * [header][op|0xffff0000][0][raw bytes], and the last one is short. A 43,808-
 * byte record cannot be one frame (the port refuses more than 3,476), so a
 * single-frame answer could never satisfy it; this one streams. */
#define FS_STREAM_CHUNK FS_WIRE_CHUNK /* the vendor's MAX_FS_PKT_BYTE (0x40ae3c caps it) */
#define FS_STREAM_MAX 66000u    /* zero word + four packets + 64 KiB of data */

static size_t serve_bulk(struct fs_server *s, struct pkt_iter it, uint8_t *reply,
                         size_t cap, fs_emit_fn emit, void *ctx)
{
    const uint8_t *a;
    uint32_t la;
    struct fs_packet out[3];
    uint8_t ret[4] = { 0, 0, 0, 0 };
    uint8_t got[4] = { 0, 0, 0, 0 };
    size_t want;
    size_t len;
    size_t n;
    uint32_t hd;
    uint32_t idx;
    ssize_t r;
    int fd;

    if (pkt_next(&it, &a, &la) != 0 || la < 4u)
        return 0;
    /* The second packet is how many bytes this read wants (the vendor's own
     * request carries 0x4000 there and its answer declares 16,384). */
    hd = rd32(a);
    want = 0u;
    if (pkt_next(&it, &a, &la) == 0 && la >= 4u)
        want = rd32(a);
    fd = handle_fd(s, hd);
    if (fd < 0 || emit == NULL)
        return fs_reply_packets(reply, cap, 0, 0x1003u, NULL, 0);
    /* The vendor's own reader refuses more than 0x4000 in one call. */
    if (want == 0u || want > 0x4000u)
        want = 0x4000u;
    r = read_exact(fd, s->scratch, want);
    n = r > 0 ? (size_t)r : 0u;
    lg_ccci_wr32(got, (uint32_t)n);
    /* The answer is one logical stream - the packet list itself - split into
     * frames of at most FS_STREAM_CHUNK payload bytes. Measured from the
     * vendor daemon: FS_PreparePktEx (0x40ae3c) builds each frame as
     *   data0 = op|0xffff0000, bit 31 set while more frames follow;
     *   data1 = chunk + 20; offset 16 = op|0xffff0000; offset 20 = chunk;
     * and its chunk loop (0x40af78) splits the packet list, not each frame. */
    out[0].len = 4;
    out[0].data = ret;
    out[1].len = 4;
    out[1].data = got;
    out[2].len = (uint32_t)n;
    out[2].data = s->scratch;
    len = fs_stream_packets(s, 0x1003u, out, 3, emit, ctx);
    for (idx = 0; idx < FS_MAX_HANDLES; idx++)
        if (s->hval[idx] == hd)
            break;
    SAY("mdfs.bulk hd=%u %s want=%zu got=%zu stream=%zu\n", hd,
        idx < FS_MAX_HANDLES ? s->path[idx] : "?", want, n, len);
    return 0;
}

/* One logical packet list, split into frames the way the vendor splits it
 * (FS_PreparePktEx 0x40ae3c, chunk loop 0x40af78): the first frame carries
 * the start of the list, every frame carries data0 = a more-follows marker,
 * data1 = chunk + 20, the op word at +16 and the chunk at +20, and the last
 * frame is short. The list itself is [count][(len, bytes)...] - the leading
 * word is the packet count the modem walks (measured: 3 for a 0x1003 bulk read,
 * 4 for a 0x1022 composite read, 0 on every continuation frame).
 * Returns the logical length, or 0 when the list cannot fit the buffer. */
static size_t fs_stream_packets(struct fs_server *s, uint32_t op_id,
                               const struct fs_packet *out, uint32_t count,
                               fs_emit_fn emit, void *ctx)
{
    static uint8_t logical[FS_STREAM_MAX];
    static uint8_t frame[FS_REPLY_MAX];
    size_t len = 4u;
    size_t off;
    uint32_t idx;

    /* The list's leading word is its packet count, not a zero word: the modem
     * walks it, and a stream whose head declares zero packets yields no data
     * however many bytes follow. Measured frame for frame on one vendor boot
     * (2026-11-15, 937 multi-frame streams): every head carries 3 for a 0x1003
     * bulk read and 4 for a 0x1022 composite read, every continuation carries
     * 0. This daemon wrote 0 in the head as well, so every large read it
     * answered delivered a payload the modem could not parse. */
    lg_ccci_wr32(logical, count);
    for (idx = 0; idx < count; idx++) {
        size_t padded = 0;

        if (padded_len(out[idx].len, &padded) != 0 ||
            len > sizeof logical - 4u ||
            padded > sizeof logical - len - 4u)
            return 0;
        lg_ccci_wr32(logical + len, out[idx].len);
        len += 4u;
        if (out[idx].len != 0)
            memcpy(logical + len, out[idx].data, out[idx].len);
        memset(logical + len + out[idx].len, 0, padded - out[idx].len);
        len += padded;
    }
    for (off = 0; off < len; off += FS_STREAM_CHUNK) {
        size_t chunk = len - off;
        int more;

        if (chunk > FS_STREAM_CHUNK)
            chunk = FS_STREAM_CHUNK;
        more = (off + chunk) < len;
        memset(frame, 0, 20);
        lg_ccci_wr32(frame + 8, fs_msg_reply_ack());
        lg_ccci_wr32(frame + 12, fs_msg_reply_resv());
        /* data0 is only the marker: bit 31 while more frames follow, zero on
         * the last one. The vendor's frames carry exactly 0x80000000 and
         * 0x00000000 there, not the op word - putting the op in data0 makes
         * the modem's CCCI layer refuse the stream (measured: the daemon
         * then blocks in write() for ~58 s and the modem asserts in
         * ccismcore_ccci.c:2012). */
        lg_ccci_wr32(frame, more ? 0x80000000u : 0u);
        lg_ccci_wr32(frame + 4, (uint32_t)chunk + 20u);
        lg_ccci_wr32(frame + 16, op_id | 0xFFFF0000u);
        memcpy(frame + 20, logical + off, chunk);
        if (emit(ctx, frame, chunk + 20u) != 0)
            break;
        /* the epilogue reads this to know the request is already answered */
        s->streamed++;
    }
    return len;
}

/* The five path queries - 0x1010 GetAttributes, 0x1012 FindFirst, 0x1013
 * FindNext, 0x1014 FindClose, 0x1025 GetFileDetail - read out of the vendor
 * binary (ccci_fsd; the pseudocode is in
 * _local/evidence/2026-11-30-static-substitution-audit/parts/02-fileservice).
 *
 * Until 2026-11-30 all five were answered with the -9 this daemon had measured
 * on boots whose mcf1/mcf2 were not mounted: one word for 0x1010, 52 zero
 * bytes and an empty packet for 0x1012, 24 zero bytes for 0x1025. That copy
 * kept the modem's file client from treating the service as dead, and from
 * then on nothing followed: with the two databases mounted (ADR-0048) the -9
 * is no longer the vendor's answer, and a listing had no implementation at
 * all - which is what the static substitution audit ranked with the missing
 * operator APN table (docs/investigations/substitution-audit-2026-11-30.md). */
#define ERR_NOMORE 0xFFFFFFFAu   /* -6: "no more files", the end of a listing */
#define ERR_TOOLONG 0xFFFFFFCFu  /* -49: a name past the vendor's buffer */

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
        return errno_code(errno);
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
    got = convert_name(a, la, modem, FS_NAME_MAX);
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
static size_t serve_get_attr(struct pkt_iter it, uint8_t *reply, size_t cap,
                             uint32_t slot)
{
    static char modem[FS_NAME_MAX];
    static char path[FS_NAME_MAX];
    const uint8_t *a;
    uint32_t la;
    struct fs_packet out[1];
    uint8_t code[4];
    int32_t ret;

    if (pkt_next(&it, &a, &la) != 0 || query_path(a, la, modem, path) != 0)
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
static size_t serve_find_first(struct pkt_iter it, uint8_t *reply, size_t cap,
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
    if (pkt_next(&it, &a, &la) != 0 || query_path(a, la, modem, path) != 0) {
        ret = -19;
        goto answer;
    }
    (void)pkt_next(&it, &a, &la);
    if (la >= 1u)
        need = a[0];
    (void)pkt_next(&it, &a, &la);
    if (la >= 1u)
        mask = a[0];
    if (pkt_next(&it, &a, &la) == 0 && la >= 4u)
        max = rd32(a);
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
        ret = (int32_t)errno_code(errno);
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
static size_t serve_find_next(struct pkt_iter it, uint8_t *reply, size_t cap,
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
    if (pkt_next(&it, &a, &la) == 0 && la >= 4u)
        h = rd32(a);
    if (pkt_next(&it, &a, &la) == 0 && la >= 4u)
        max = rd32(a);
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
static size_t serve_find_close(struct pkt_iter it, uint8_t *reply, size_t cap,
                               uint32_t slot)
{
    const uint8_t *a;
    uint32_t la;
    uint32_t h = 0;
    struct fs_packet out[1];
    uint8_t code[4];
    int32_t ret;

    if (pkt_next(&it, &a, &la) == 0 && la >= 4u)
        h = rd32(a);
    if (h == 0u || h > FS_FIND_HANDLES || find_tab[h - 1u].stream == NULL) {
        ret = (int32_t)ERR_BADHANDLE;
    } else if (closedir(find_tab[h - 1u].stream) != 0) {
        find_tab[h - 1u].stream = NULL;
        ret = (int32_t)errno_code(errno);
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
static size_t serve_file_detail(struct pkt_iter it, uint8_t *reply, size_t cap,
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
    if (pkt_next(&it, &a, &la) != 0 || query_path(a, la, modem, path) != 0) {
        ret = -19;
    } else if (stat(path, &st) != 0) {
        ret = (int32_t)errno_code(errno);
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

size_t fs_serve_emit(struct fs_server *s, const uint8_t *req, size_t req_len,
                     uint8_t *reply, size_t cap, fs_emit_fn emit, void *ctx)
{
    struct fs_msg_view v;
    struct pkt_iter it;
    size_t out;

    if (s == NULL || fs_msg_parse(req, req_len, &v) != 0)
        return 0;
    /* the reply this builds has to acknowledge the request's sequence word and
     * carry the request's tag back unchanged */
    fs_msg_note_request(lg_ccci_rd32(req + 8), lg_ccci_rd32(req + 12));
    /* the payload is [op][count][packets...]: skip the count word */
    if (v.data_len < 4u)
        return 0;
    it.p = v.data + 4;
    it.left = v.data_len - 4;
    /* A write whose data crossed a frame edge, and the continuation of one,
     * both arrive with a count that does not describe a full packet list:
     * a continuation carries count 0 (measured 2026-11-12: seven 0x1004
     * continuations a boot were answered -9 here, and the modem then failed
     * its next composite write with hd:-1). */
    if ((v.op_id == 0x1004u || v.op_id == 0x1024u) &&
        (!packets_fit(v.data, v.data_len) ||
         (v.data_len >= 4u && rd32(v.data) < 3u))) {
        /* a write whose data crossed a frame edge; see serve_write_loose */
        out = serve_write_loose(s, v.data, v.data_len, reply, cap, v.slot,
                                v.op_id);
        s->served++;
        SAY("mdfs.tx op=0x%x len=%zu (loose write)\n", v.op_id, out);
        return out;
    }
    switch (v.op_id) {
    case 0x1001u: out = serve_open(s, it, reply, cap, v.slot); break;
    case 0x1011u: out = serve_open_echo(s, it, reply, cap, v.slot); break;
    case 0x1002u: out = serve_seek(s, it, reply, cap, v.slot); break;
    case 0x1004u: out = serve_write(s, it, reply, cap, v.slot); break;
    case 0x1005u: out = serve_close(s, it, reply, cap, v.slot); break;
    case 0x1007u: out = serve_create_dir(s, it, reply, cap, v.slot); break;
    case 0x1008u: out = serve_remove_dir(s, it, reply, cap, v.slot); break;
    case 0x1009u: out = serve_size(s, it, reply, cap, v.slot); break;
    case 0x100cu: out = serve_move(s, it, reply, cap, v.slot); break;
    case 0x1022u: out = serve_cmpt_read(s, it, reply, cap, v.slot, emit, ctx); break;
    case 0x1024u: out = serve_cmpt_write(s, it, reply, cap, v.slot); break;
    case 0x1003u:
        /* A bulk read of an open handle: the modem opens the file, seeks, and
         * asks for the rest of it. Answering -9 here is what made a
         * composite read of a large record unreachable: the modem closed the
         * handle instead of reading (measured 2026-11-12, MC04_010). */
        out = serve_bulk(s, it, reply, cap, emit, ctx);
        break;
    case 0x1010u: out = serve_get_attr(it, reply, cap, v.slot); break;
    case 0x1012u: out = serve_find_first(it, reply, cap, v.slot); break;
    case 0x1013u: out = serve_find_next(it, reply, cap, v.slot); break;
    case 0x1014u: out = serve_find_close(it, reply, cap, v.slot); break;
    case 0x1025u: out = serve_file_detail(it, reply, cap, v.slot); break;
    case 0x1017u: out = serve_shutdown(s, reply, cap, v.slot); break;
    case 0x1021u: out = serve_restore(s, it, reply, cap, v.slot); break;
    case 0x1016u: { /* the wakeup/init message: one word, and the vendor's
                     * word is 1 (`local_41d8[0] = 1`, then its "UK: %d"
                     * line). Answering 0 is a different statement - it is
                     * what this daemon used to send. */
        uint8_t ready[4];
        struct fs_packet ack;

        lg_ccci_wr32(ready, 1u);
        ack.len = 4;
        ack.data = ready;
        out = fs_reply_packets(reply, cap, v.slot, 0x1016u, &ack, 1);
        break;
    }
    default:
        /* An op this service never had is answered the way the vendor
         * answers one: -2, its own "Unknow File Op ID" arm. The file-error
         * -9 that the fallback below uses means something else (no such
         * file), and a modem that sees them confused cannot tell a service
         * that never had the op from a file that is missing. */
        SAY("mdfs.op unknown 0x%x\n", v.op_id);
        {
            uint8_t unknown[4];
            struct fs_packet k;

            lg_ccci_wr32(unknown, ERR_UNKNOWN);
            k.len = 4;
            k.data = unknown;
            out = fs_reply_packets(reply, cap, v.slot, v.op_id, &k, 1);
            s->failed++;
        }
        break;
    }
    if (out == 0 && s->streamed != 0) {
        /* already answered, in frames of its own; a second reply here would
         * land in the middle of the stream */
        s->served++;
        return 0;
    }
    if (out == 0) {
        /* A request that cannot be served still gets an answer. The modem's
         * file client blocks on the reply until its own timeout and then comes
         * back with a dead handle, so silence is the one reply that is always
         * wrong (measured 2026-11-12: one unanswered composite read cost the
         * boot). */
        uint8_t err[4] = { 0xF7, 0xFF, 0xFF, 0xFF }; /* -9 */
        struct fs_packet e;

        e.len = 4;
        e.data = err;
        out = fs_reply_packets(reply, cap, v.slot, v.op_id, &e, 1);
        SAY("mdfs.err op=0x%x answered -9\n", v.op_id);
        s->failed++;
    } else {
        size_t i;

        s->served++;
        /* From the header's sequence word for 64 bytes: a failure reply is 40
         * bytes of payload, and the word the modem checks is at payload+24,
         * past what a twelve-byte head shows. */
        SAY("mdfs.tx op=0x%x len=%zu head=", v.op_id, out);
        for (i = 0; i < 64u && FS_MSG_HDR - 8u + i < out; i++)
            SAY("%02x", reply[FS_MSG_HDR - 8u + i]);
        SAY("\n");
    }
    return out;
}
