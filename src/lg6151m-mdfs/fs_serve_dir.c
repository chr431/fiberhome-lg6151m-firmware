/* lg6151m-mdfs - directory, size, copy, and move/delete handlers. Original code, MIT. */
#define _POSIX_C_SOURCE 200809L

#include "fs_serve_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "lg_ccci.h"

/* The vendor's own path converter (FUN_00405ca0), used by the two directory
 * ops. UTF-16LE to ASCII, "\\" to "/", and a ".." pair *ends the name there* -
 * its "can't use relative path for security" arm. Returns the length, or -1
 * when the name was cut at a pair (the caller decides what that means: CreateDir
 * carries on with the shorter name, RemoveDir answers -16). */
int fs_convert_name(const uint8_t *p, uint32_t len, char *out, size_t cap)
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
size_t fs_serve_create_dir(struct fs_server *s, struct pkt_iter it,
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
    if (fs_pkt_next(&it, &a, &la) != 0 || la < 2u)
        return 0;
    got = fs_convert_name(a, la, modem, sizeof modem);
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
                ret = (int32_t)fs_errno_code(errno);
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
size_t fs_serve_remove_dir(struct fs_server *s, struct pkt_iter it,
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
    if (fs_pkt_next(&it, &a, &la) != 0 || la < 2u)
        return 0;
    if (fs_convert_name(a, la, modem, sizeof modem) < 0) {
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
            ret = (int32_t)fs_errno_code(errno);
        SAY("mdfs.removedir name=%s path=%s ret=%d\n", modem, path, (int)ret);
    }
    lg_ccci_wr32(code, (uint32_t)ret);
    out[0].len = 4;
    out[0].data = code;
    return fs_reply_packets(reply, cap, slot, 0x1008u, out, 1);
}
size_t fs_serve_size(struct fs_server *s, struct pkt_iter it, uint8_t *reply,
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

    if (fs_pkt_next(&it, &a, &la) != 0 || la < 4u)
        return 0;
    h = fs_rd32(a);
    fd = fs_handle_fd(s, h);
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
        *code = (int)fs_errno_code(errno);
    }
}

size_t fs_serve_move(struct fs_server *s, struct pkt_iter it, uint8_t *reply,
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
    if (fs_pkt_next(&it, &a, &la) != 0)
        return 0;
    have_src = fs_name_of(a, la, src_m, sizeof src_m) == 0;
    if (have_src && fs_path_resolve(src_m, src, sizeof src) != 0)
        have_src = fs_path_resolve_any(src_m, src, sizeof src, NULL) == 0;
    if (fs_pkt_next(&it, &a, &la) != 0)
        return 0;
    have_dst = fs_name_of(a, la, dst_m, sizeof dst_m) == 0;
    if (have_dst && fs_path_resolve(dst_m, dst, sizeof dst) != 0)
        have_dst = dst_beside_src(src, dst_m, dst, sizeof dst) == 0;
    if (fs_pkt_next(&it, &a, &la) == 0 && la == 4u) {
        flag = fs_rd32(a);
        have_flag = 1;
    }

    if (!have_flag) {
        /* The shape before the flag was read here. Keep it: a two-packet
         * request still arrives with a name pair or a lone source, and
         * silence is worse than the old behaviour. */
        if (have_src && have_dst) {
            if (strcmp(src, dst) != 0 && fs_copy_path(src, dst) != 0) {
                SAY("mdfs.move fail %s -> %s\n", src, dst);
                code = (uint32_t)fs_errno_code(errno);
            } else {
                SAY("mdfs.move %s -> %s (no flag)\n", src, dst);
            }
        } else if (have_src) {
            if (unlink(src) == 0)
                SAY("mdfs.delete %s\n", src);
            else if (errno != ENOENT)
                code = (uint32_t)fs_errno_code(errno);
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
                strerror(errno), (int)fs_errno_code(errno));
            rc = 1;
            code = fs_errno_code(errno);
        }
        if (rc == 0 && (flag & MOVE_DELETE_SRC) != 0u && unlink(src) != 0) {
            SAY("mdfs.move unlink %s: %s\n", src, strerror(errno));
            rc = 1;
            code = fs_errno_code(errno);
        }
        if (rc == 0)
            SAY("mdfs.move %s -> %s flag=0x%x\n", src, dst, flag);
    }
    lg_ccci_wr32(word, code);
    out[0].len = 4;
    out[0].data = word;
    return fs_reply_packets(reply, cap, slot, 0x100cu, out, 1);
}

