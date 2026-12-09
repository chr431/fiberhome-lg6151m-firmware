/* libmipc - MIPC frame codec and channel skeleton for V5.
 *
 * Original code, MIT. Independent implementation; no vendor code or binaries.
 *
 * Wire format (evidence, see docs/investigations/p5-modem.md):
 *   offset 0   u32 magic   0x24541984  (wire bytes 84 19 54 24)
 *   offset 4   u32 seq     fixed 0 in every observed frame (reserved)
 *   offset 8   u8  type    observed 0x10 for request/response traffic
 *   offset 9   u8  reserved 0
 *   offset 10  u16 msgid   message id (request); response = request + 1
 *   offset 12  u16 txid    0xffff for asynchronous indications/notifications
 *   offset 14  u16 len     payload length in bytes
 *   offset 16  payload     TLV stream, no CRC or trailer
 *
 * TLV: u16 tag, u16 len, value, padded so each record length is a multiple of
 * 8 bytes: record_size = (4 + len + 7) & ~7.
 *
 * The port is not carried in the frame: it is the /dev/ttyCMIPC<N> node the
 * client opens (single-opener semantics).
 */
#ifndef MIPC_H
#define MIPC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MIPC_MAGIC        0x24541984u
#define MIPC_HDR_LEN      16
#define MIPC_TYPE_DEFAULT 0x10
/* The data-call family is sent with type 0x01; observed on the vendor client's
 * wire (LD_PRELOAD capture, 2026-11-10).  Other families use 0x10 or 0xff. */
#define MIPC_TYPE_DATACALL 0x01
/* System / global command registrations (mipc_msg_register_cmd) use 0xff. */
#define MIPC_TYPE_SYS      0xff
#define MIPC_TXID_ASYNC   0xffffu
/* msgid bit 14 marks asynchronous indications; bit 15 marks MD->AP commands. */
#define MIPC_MSGID_ASYNC  0x4000u
#define MIPC_MSGID_CMD    0x8000u

/* MIPC IND/CMD subscription control msgids (recovered from libmipc_msg.so). */
#define MIPC_MSGID_REG_IND_REQ   0x0307u
#define MIPC_MSGID_UNREG_IND_REQ 0x0309u
#define MIPC_MSGID_REG_CMD_REQ   0x030bu
#define MIPC_MSGID_UNREG_CMD_REQ 0x030du

#define MIPC_MAX_PAYLOAD  8192
#define MIPC_MAX_FRAME    (MIPC_HDR_LEN + MIPC_MAX_PAYLOAD)
#define MIPC_MAX_PORTS    15

/* ---- header / frame codec ---------------------------------------------- */

struct mipc_hdr {
    uint32_t magic;
    uint32_t seq;
    uint8_t type;
    uint8_t reserved;
    uint16_t msgid;
    uint16_t txid;
    uint16_t len;
};

/* Frame as handed to callers by the decoder; payload points into the caller's
 * buffer and stays valid only while that buffer is alive. */
struct mipc_frame {
    struct mipc_hdr hdr;
    const uint8_t *payload;
    size_t payload_len;
};

int mipc_hdr_encode(const struct mipc_hdr *h, uint8_t out[MIPC_HDR_LEN]);
int mipc_hdr_decode(const uint8_t *buf, size_t len, struct mipc_hdr *h);

/* Total encoded size of a frame with plen payload bytes. */
size_t mipc_frame_size(size_t plen);

/* Encode header + payload into out. Returns total bytes written, or -1 when
 * outsz is too small / plen exceeds MIPC_MAX_PAYLOAD. */
int mipc_frame_encode(uint16_t msgid, uint16_t txid, uint8_t type,
                      const void *payload, size_t plen,
                      uint8_t *out, size_t outsz);

/* Decode one frame from buf. Returns total frame bytes consumed, or
 * -1 (too short), -2 (bad magic), -3 (len above MIPC_MAX_PAYLOAD),
 * -4 (frame incomplete; need more bytes). */
int mipc_frame_decode(const uint8_t *buf, size_t len, struct mipc_frame *out);

/* Byte offset of the magic in buf, or -1. Used to resynchronise a byte stream. */
int mipc_frame_sync(const uint8_t *buf, size_t len);

/* Response msgid for a request msgid. */
uint16_t mipc_rsp_msgid(uint16_t msgid);

/* Default txid rule: asynchronous msgids get 0xffff. */
uint16_t mipc_default_txid(uint16_t msgid);

/* ---- TLV -------------------------------------------------------------- */

/* Encoded size of one TLV record holding vlen value bytes. */
size_t mipc_tlv_size(size_t vlen);

/* Append one TLV at off; *next receives the new offset. Returns 0 or -1. */
int mipc_tlv_put(uint8_t *buf, size_t bufsz, size_t off, uint16_t tag,
                 const void *val, size_t len, size_t *next);

/* A TLV's identity is its low 15 bits. Bit 15 is a type flag the sender may
 * set on a string/array value (AT text goes up as 0x8100) or leave clear (the
 * same field comes back as 0x0100); MD1 sends the EIF address blocks as
 * 0x0105/0x0107 while the vendor netagent asks for 0x8105/0x8107, and gets
 * them: libmipc_msg.so keys its TLV table on tag & 0x7fff (measured
 * 2026-11-29, mipc_msg_add_tlv). */
#define MIPC_TLV_KEY_MASK 0x7fffu
uint16_t mipc_tlv_key(uint16_t tag);

/* Find the first TLV whose key equals the key of tag. Returns 0 or -1. */
int mipc_tlv_get(const uint8_t *p, size_t n, uint16_t tag,
                 const uint8_t **val, size_t *len);

/* Iterate TLVs: start *off at 0; returns 1 on a record, 0 at the end, -1 on a
 * malformed stream. */
int mipc_tlv_iter(const uint8_t *p, size_t n, size_t *off, uint16_t *tag,
                  const uint8_t **val, size_t *len);

/* Read the result TLV (tag 0x0000, u32); returns 0 and sets rc when present. */
int mipc_tlv_result(const uint8_t *p, size_t n, uint32_t *rc);

/* ---- port registry ---------------------------------------------------- */

struct mipc_port {
    const char *name;
    const char *dev;
    unsigned index;
};

size_t mipc_port_count(void);
/* Registry entry by position (0..mipc_port_count()-1); NULL when out of range. */
const struct mipc_port *mipc_port_at(size_t index);
const struct mipc_port *mipc_port_by_name(const char *name);
const struct mipc_port *mipc_port_by_index(unsigned index);
int mipc_port_devname(unsigned index, char *out, size_t outsz);
int mipc_port_exists(unsigned index);

/* Probe /dev/ttyCMIPC0..14. found[] receives the indexes that open, *count the
 * number written (at most max). Returns 0. */
int mipc_port_enumerate(unsigned *found, size_t max, size_t *count);

/* One process holding a CMIPC node. */
struct mipc_holder {
    int pid;
    unsigned port;
};

/* Scan the fd symlinks under /proc/<pid>/fd for /dev/ttyCMIPC<N>. Fills out[] up to max and
 * returns the number of holders found (>= 0), or -1 when /proc is unreadable. */
int mipc_port_holders(struct mipc_holder *out, size_t max, size_t *count);

/* ---- rx reassembly ---------------------------------------------------- */

struct mipc_rx {
    uint8_t buf[MIPC_MAX_FRAME * 2];
    size_t have;
    unsigned long dropped;  /* bytes discarded by resynchronisation */
    /* Copy of the most recently popped frame. mipc_rx_next() moves the frame
     * here before consuming input, so the returned payload stays valid until
     * the next call. */
    uint8_t frame[MIPC_MAX_FRAME];
};

void mipc_rx_reset(struct mipc_rx *rx);

/* Append bytes from a read(). Returns 0, or -1 when the buffer would overflow
 * (oldest bytes are discarded and counted). */
int mipc_rx_feed(struct mipc_rx *rx, const uint8_t *data, size_t len);

/* Pop the next complete frame. Returns 1 with *out filled, 0 when more bytes
 * are needed, -1 on a framing error that was resynchronised. */
int mipc_rx_next(struct mipc_rx *rx, struct mipc_frame *out);

/* ---- CCCI / sysfs helpers --------------------------------------------- */

/* Read /sys/kernel/ccci/boot (for example "md1:4\n") into out. Returns 0. */
int mipc_ccci_boot(char *out, size_t outsz);

/* Parse "<md>:<state>" from text. Returns 0 with state, -1 when absent. */
int mipc_ccci_parse_state(const char *text, const char *md, int *state);

/* 1 when md1 state is 4 (modem ready), 0 otherwise. */
int mipc_ccci_md_ready(void);

/* List /sys/class/net entries matching prefix ("ccmni"), NUL separated into
 * out, returns the number of names found or -1. */
int mipc_ccci_netdevs(const char *prefix, char *out, size_t outsz);

/* ---- channel ---------------------------------------------------------- */

struct mipc_xact_stats {
    unsigned attempts;       /* request writes, including retries */
    unsigned retries;
    long rtt_ms;             /* last attempt round-trip */
};

struct mipc_chan {
    int fd;
    unsigned index;
    char name[32];
    uint16_t next_txid;
    struct mipc_rx rx;
};

/* Port probe order observed on the device: free ports are claimed in this
 * order by tools that have no registry name. */
size_t mipc_port_probe_order(const unsigned **order);

/* Open by registry client name. Unknown names fall back to the probe order
 * (unlike the vendor library, which sleeps 30s and returns ttyCMIPC0). */
int mipc_chan_open(struct mipc_chan *c, const char *client_name);
int mipc_chan_open_index(struct mipc_chan *c, unsigned index);
int mipc_chan_open_any(struct mipc_chan *c);
int mipc_chan_is_open(const struct mipc_chan *c);
void mipc_chan_close(struct mipc_chan *c);

/* Write a whole buffer, retrying short writes and EINTR. */
int mipc_write_all(int fd, const void *buf, size_t len);

/* Send one message; returns 0 or -1. txid 0xffff sends an asynchronous
 * message and expects no response. */
int mipc_chan_send(struct mipc_chan *c, uint16_t msgid, uint16_t txid,
                   const void *payload, size_t plen);

/* Same, with an explicit header type byte (0x10 default, 0x01 data call). */
int mipc_chan_send_typed(struct mipc_chan *c, uint16_t msgid, uint16_t txid,
                         uint8_t type, const void *payload, size_t plen);

/* Synchronous transaction with bounded timeout and retries. Returns payload
 * bytes copied into rsp (>=0) or -1 on timeout, -2 on write/socket error,
 * -3 on a framing error. */
int mipc_chan_xact(struct mipc_chan *c, uint16_t msgid, const void *payload,
                   size_t plen, int timeout_ms, int max_retries,
                   void *rsp, size_t rspmax, struct mipc_xact_stats *stats);

/* Same as mipc_chan_xact, with an explicit header type byte. */
int mipc_chan_xact_typed(struct mipc_chan *c, uint16_t msgid, uint8_t type,
                         const void *payload, size_t plen, int timeout_ms,
                         int max_retries, void *rsp, size_t rspmax,
                         struct mipc_xact_stats *stats);

/* Pure TLV builder for IND/CMD registration (tag 0x0100, 2-byte LE msgid). */
int mipc_sub_payload(uint16_t target_msgid, uint8_t out[8], size_t *out_len);

/* Subscribe/unsubscribe an MIPC IND (0x0307/0x0309) or MD->AP CMD (0x030b/0x030d).
 * Returns 0 on success (result TLV absent or 0), -1 on failure. */
int mipc_chan_register_ind(struct mipc_chan *c, uint8_t sim_type, uint16_t ind_msgid,
                           int timeout_ms);
int mipc_chan_unregister_ind(struct mipc_chan *c, uint8_t sim_type, uint16_t ind_msgid,
                             int timeout_ms);
int mipc_chan_register_cmd(struct mipc_chan *c, uint16_t cmd_msgid, int timeout_ms);
int mipc_chan_unregister_cmd(struct mipc_chan *c, uint16_t cmd_msgid, int timeout_ms);

/* The registrations with the modem's answer spelled out: 0 accepted, -1 no
 * answer, 1 refused with the result code in *result (a subscription the modem
 * still holds for a previous owner of the port, for instance). */
int mipc_chan_register_ind_rc(struct mipc_chan *c, uint8_t sim_type, uint16_t ind_msgid,
                              int timeout_ms, uint32_t *result);
int mipc_chan_register_cmd_rc(struct mipc_chan *c, uint16_t cmd_msgid, int timeout_ms,
                              uint32_t *result);

/* Reply to an MD->AP CMD frame (msgid = req->msgid + 1, same txid and type). */
int mipc_chan_send_rsp(struct mipc_chan *c, const struct mipc_hdr *req_hdr,
                       const void *payload, size_t plen);

/* Frame kind predicates. */
int mipc_frame_is_ind(const struct mipc_frame *f);
int mipc_frame_is_cmd(const struct mipc_frame *f);

/* Drain one pending frame (used for asynchronous indications). Returns 1 when
 * a frame was returned, 0 on timeout, -1 on error. */
int mipc_chan_poll(struct mipc_chan *c, int timeout_ms, struct mipc_frame *out);

#ifdef __cplusplus
}
#endif

#endif /* MIPC_H */
