/* V5 CCCI user-port framing.
 *
 * Original code, MIT. Independent implementation: the layout comes from V5's
 * own kernel, not from vendor headers. Every CCCI character port hands the
 * whole skb to user space, CCCI header included (port_proxy.c:480-584,
 * port_dev_read copies skb->data from its first byte), and a write is copied
 * verbatim and then
 * re-stamped by the driver (port_proxy.c:586-711), so the writer has to supply
 * the header as well.
 *
 *   offset 0   u32 data[0]   0 in a request; 0 in a reply that carries data
 *   offset 4   u32 data[1]   total length in bytes (driver rewrites it)
 *   offset 8   u32 channel   CCCI channel (driver rewrites it to tx_ch)
 *   offset 12  u32 reserved
 *   offset 16  u32 extra     file-service port only (port_proxy.c:217-218,
 *                            :612-613 reserve one extra word on ccci_fs)
 *   ...        payload
 *
 * Evidence: _local/evidence/2026-11-12-ccci-rpcd-fsd/ and
 * docs/investigations/ccci-rpcd-fsd.md.
 */
#ifndef LG_CCCI_H
#define LG_CCCI_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CCCI_HDR_LEN 16u
#define CCCI_FS_EXTRA_LEN 4u
#define CCCI_FS_HDR_LEN (CCCI_HDR_LEN + CCCI_FS_EXTRA_LEN)

/* The largest frame this side accepts on a CCCI character port.
 *
 * This is a frame ceiling, not an MTU. The driver hands over one skb per read
 * and, when the caller's buffer is shorter than that skb, copies only `count`
 * bytes and pulls them off it (port_proxy.c:527-552) - so a short buffer does
 * not truncate a frame, it splits it, and every frame behind it is parsed at
 * the wrong offset. Measured 2026-11-12: one debug-log write arrives on
 * ccci_fs as a single 3328-byte frame. 64 KiB also covers a composite read
 * reply. */
#define CCCI_PORT_MAX 65536u

struct ccci_port_frame {
    uint32_t data0;
    uint32_t data1;
    uint32_t channel;
    uint32_t reserved;
    uint32_t extra;      /* file-service packet slot; 0 when the port has none */
    size_t hdr_len;      /* 16 or 20 */
    const uint8_t *payload;
    size_t payload_len;
};

uint32_t lg_ccci_rd32(const uint8_t *p);
void lg_ccci_wr32(uint8_t *p, uint32_t v);

/* Split one buffer read from a CCCI character port. hdr_len is the header
 * region the port carries: CCCI_HDR_LEN, or CCCI_FS_HDR_LEN on ccci_fs.
 * Returns 0, or -1 when the buffer is too short for that header. */
int ccci_frame_split(const uint8_t *buf, size_t len, size_t hdr_len,
                     struct ccci_port_frame *out);

/* Build a reply: a zeroed header region of hdr_len bytes followed by the
 * payload. The driver fills data[1] and channel (port_proxy.c:661-667), so the
 * caller must not. Returns the frame length, or 0 when the buffer is too
 * small. */
size_t ccci_frame_build(uint8_t *buf, size_t cap, size_t hdr_len,
                        const uint8_t *payload, size_t n);

/* Read one whole frame from a port. A read can return the head of a frame when
 * the caller's buffer was shorter than the skb (port_proxy.c:527-552), and the
 * remainder then arrives as the *next* read; a caller that parses that as a
 * frame of its own desynchronises the port for good. This keeps reading until
 * the header's data[1] byte count is in hand.
 *
 * Returns the frame length, 0 at end of file, or -1 on error, on a frame
 * larger than cap, or when the port closes mid-frame. */
ssize_t ccci_frame_read(int fd, uint8_t *buf, size_t cap);

/* Called with (bytes in hand, bytes the header asks for) when a frame did not
 * arrive whole, immediately before the read that waits for the rest. A NULL
 * hook keeps this silent. It exists because "the modem went quiet" and "the
 * modem sent a frame we are still waiting to complete" look identical from
 * outside the read loop, and they mean opposite things. */
extern void (*ccci_frame_frag_hook)(size_t got, uint32_t want);

#ifdef __cplusplus
}
#endif

#endif /* LG_CCCI_H */
