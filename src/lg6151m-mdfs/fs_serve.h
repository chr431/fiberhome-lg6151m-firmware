/* lg6151m-mdfs - the file-service server.
 *
 * Original code, MIT. The operations are the ones a cold boot actually asked
 * for, numbered and shaped by measurement (docs/investigations/ccci-rpcd-fsd.md
 * appendix): 0x1001 open, 0x1002 seek, 0x1004 write, 0x1005 close, 0x1009
 * get-file-size, 0x100c move/delete, 0x1022 composite read, 0x1024 composite
 * write.
 */
#ifndef LG_MDFS_FS_SERVE_H
#define LG_MDFS_FS_SERVE_H

#include <stddef.h>
#include <stdint.h>

#include "fs_msg.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FS_MAX_HANDLES 32
#define FS_PATH_MAX 256

/* The largest request the port hands this daemon: a 3,476-byte wire frame less
 * its 20-byte header and op word. A request that arrives at this size filled the
 * frame, and the vendor answers only the parts of a record that do not
 * (round fifty-five; fs_serve.c owns the rule and the evidence). */
#ifndef FS_WIRE_CHUNK
#define FS_WIRE_CHUNK 3456u
#endif

/* The composite parameter block (40 bytes for a read, 44 for a write), word for
 * word as the modem sends it. The read's length word is what it expects back. */
struct fs_params {
    uint32_t map;
    uint32_t flag;
    uint32_t offset;
    uint32_t whence;
    uint32_t length;
    uint32_t handle;
    uint32_t timestamp;   /* +16 (read block) / +40 (write block): the modem's
                           * own cached timestamp for the file, which the
                           * vendor echoes back in the reply's second packet */
};

int fs_params_parse(const uint8_t *p, uint32_t len, struct fs_params *out);

struct fs_server {
    int fd[FS_MAX_HANDLES];           /* -1 when the slot is free */
    uint32_t hval[FS_MAX_HANDLES];    /* the number the modem was given */
    uint32_t hseq;                    /* the last handle number issued */
    char path[FS_MAX_HANDLES][FS_PATH_MAX];
    uint32_t served;
    uint32_t failed;
    uint32_t last_handle;             /* the handle the previous request named */
    uint32_t cmptw_len;               /* the record's length, as the request states it */
    uint32_t streamed;                /* frames this request already sent */
    uint32_t rec_written;             /* bytes of the current record written */
    uint32_t cmptw_map;               /* its opid_map, echoed back */
    /* A 0x1004 record that arrives in more than one frame: the first part
     * declares the record's whole length, the continuations carry its tail with
     * no framing of their own. The declared length is the authority - the modem
     * sends a fixed-size continuation buffer and the last one carries bytes of
     * the *next* record (measured 2026-11-14: 3,659 declared, 3,440 + 228
     * delivered, and the 9 extra bytes duplicated a trace line). */
    uint32_t plain_total;             /* the declared length, 0 when idle */
    uint32_t plain_done;              /* bytes of it already written */
    uint32_t plain_handle;            /* the handle it belongs to */
    uint8_t scratch[65536];           /* the composite-read payload */
};

void fs_server_init(struct fs_server *s);

/* Turn the per-request log lines on or off. They are cheap in isolation and
 * expensive on the wire: each one is a write to /data, and the modem times a
 * request out in well under a millisecond. */
void fs_serve_set_talk(int on);

/* Hold back a refused composite read by this many microseconds. The vendor's
 * own refusal of the same request takes ~3.4 ms because it probes the OTA
 * overlay roots first, and that exchange is the one place where the two
 * daemons' answers are byte-identical while the modem takes different
 * branches; this exists so a cell boot can say whether the branch depends on
 * latency or on content. Zero - the shipping value - answers immediately. */
void fs_set_refuse_delay(unsigned us);

/* Number a handle the way the vendor does - its slot's number, one-based,
 * therefore reused as soon as the modem closes it - instead of issuing each
 * number once per boot. This is the shipped rule: a handle is a number the modem
 * keeps in a table of its own, so it is part of the answer the reference daemon
 * gives, and the substitution protocol reproduces the reference. Selecting the
 * other rule is an instrument for a cell, not a configuration knob. */
void fs_set_reuse_handles(int on);

/* Put the shipped numbering rule back. The tests need it: the rule is one
 * global, so a case that has just measured the other one must be able to say
 * what the daemon actually ships. */
void fs_reset_reuse_handles(void);

/* Serve one request frame and build the reply frame. Returns the reply length,
 * or 0 when no reply should be sent (unknown op or malformed request). */
/* Copy src onto dst (truncating dst). Answers 0, or -1 on any I/O failure with
 * the partial destination removed. A move between the two NVRAM views needs it:
 * they are separate mounts, so rename(2) answers EXDEV. */
int fs_copy_path(const char *src, const char *dst);

size_t fs_serve(struct fs_server *s, const uint8_t *req, size_t req_len,
                uint8_t *reply, size_t cap);

/* A reply that does not fit one frame is a stream: the first frame declares
 * how many bytes are coming and the rest follow as frames of their own. The
 * port takes 3,476 bytes per write, so the caller supplies the writer. */
typedef int (*fs_emit_fn)(void *ctx, const uint8_t *buf, size_t len);

size_t fs_serve_emit(struct fs_server *s, const uint8_t *req, size_t req_len,
                     uint8_t *reply, size_t cap, fs_emit_fn emit, void *ctx);

#ifdef __cplusplus
}
#endif

#endif /* LG_MDFS_FS_SERVE_H */
