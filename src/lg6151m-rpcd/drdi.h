/* V5-owned AMMS v3 DRDI responder.
 *
 * Original code, MIT. Independent implementation: the wire contract below was
 * measured on hardware and read out of the vendor responder's own disassembly
 * (2026-11-13, docs/investigations/ccci-rpcd-fsd.md E4/E9). Evidence bundle:
 * _local/evidence/2026-11-13-ccci-daemons/.
 *
 * The modem asks the AP to move pieces of the DRDI image into a 64 KiB shared
 * window that the kernel maps on /dev/ccci_rpc (port_rpc_dev_mmap,
 * SMEM_USER_MD_DRDI, cleared at boot - ccci_modem.c:183). The RPC reply is only
 * an ack; the bytes have to be in the window before it is sent.
 *
 * Message body (msg->data: the packet's length word, then the command block):
 *
 *   [0]      u32 packet length - 4   (188 in every observed frame)
 *   [4]      u8  command: 1 = init, 2 = copy
 *   [5]      u8  sequence, echoed in the reply
 *   [8]      u8  version (init, must be 3) / flag (copy, 1 = latch)
 *   [9]      u8  entry count (init only, <= 16)
 *   [12..]   the entry list, 8 bytes each for init, 12 bytes each for copy
 *
 * Init carries the region list { u32 src; u32 len; } and nothing else: the
 * vendor daemon validates it (len + src <= image size), keeps the count and
 * answers. It copies no data.
 *
 * Copy carries one slot per region of the init list, { u32 src; u32 dst;
 * u32 len; }, and the daemon executes every slot with a non-zero len:
 * lseek(src + image base), read(len) into window + dst. The modem decides both
 * the order and the window offset, so this responder never keeps a cursor.
 * Measured on the vendor daemon (51 window reads over 44 polls): the big
 * regions are streamed 64 KiB at a time into window + 0, and the last poll
 * packs six small regions at window + 0, 0x20, 0x40, 0x60, 0x80, 0x12a0 -
 * offsets the daemon could not have invented.
 *
 * A slot list is validated as a whole before any of it is executed (the vendor
 * does the same): len <= 64 KiB and src + len <= image size.
 *
 * The image sits in the modem partition as the sub-image named "md1drdi":
 *   u32 magic 0x58881688, u32 size, char name[16], ..., data at +0x200.
 * On this board that is offset 0x270e740 of /dev/block/md1img, size 0x18ece20.
 *
 * Reply (eight bytes, carried as the second packet):
 *   [0] status: 0 ok, -1 failed, -2 bad request
 *   [1] the request's sequence byte
 *   [4] version 3 for init; for copy 0x00 when the flag is 1, else 0xff
 *   [6] -1 when the request was rejected
 */
#ifndef LG_RPCD_DRDI_H
#define LG_RPCD_DRDI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DRDI_MAX_ENTRIES 16u
#define DRDI_WINDOW_LEN 65536u
#define DRDI_IMAGE_MAGIC 0x58881688u
#define DRDI_IMAGE_NAME "md1drdi"
#define DRDI_IMAGE_HDR 0x200u

/* One region of the init list. */
struct drdi_entry {
    uint32_t src;
    uint32_t len;
};

/* One window copy the copy command asks for. */
struct drdi_copy {
    uint32_t src;
    uint32_t dst;
    uint32_t len;
};

struct drdi_plan {
    uint8_t cmd;
    uint8_t seq;
    uint8_t version; /* init: must be 3; copy: the flag */
    uint32_t count;  /* entries in ent[], init only */
    struct drdi_entry ent[DRDI_MAX_ENTRIES];
    uint32_t ncopy; /* entries in copy[], copy only */
    struct drdi_copy copy[DRDI_MAX_ENTRIES];
};

/* Parse a request body. image_size is the bound the init list is validated
 * against (0 disables that check). slots is the region count of the last init
 * command received: the copy command carries that many 12-byte slots and no
 * count of its own, so a responder that has not seen an init executes nothing.
 * Returns 0 on success, or a negative status code the reply must carry:
 * -1 malformed, -2 an entry outside the image or longer than one window. */
int drdi_parse(const uint8_t *body, size_t len, uint32_t image_size,
               uint32_t slots, struct drdi_plan *out);

/* Find the DRDI image inside an already open partition: base is the offset of
 * the image data, size its length. Returns 0, or -1 when the signature is not
 * there. Reads the partition in 1 MiB steps. */
int drdi_locate(int fd, uint64_t *base, uint32_t *size);

/* Execute one window copy. Returns 0, or -1 when the request does not fit the
 * window or the image read comes back short. */
int drdi_copy_run(int img_fd, uint64_t img_base, uint8_t *window,
                  const struct drdi_copy *req);

#ifdef __cplusplus
}
#endif

#endif /* LG_RPCD_DRDI_H */
