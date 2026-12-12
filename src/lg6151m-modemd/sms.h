/* sms - pure SMS codec, AT response parser, and multipart reassembler.
 *
 * Original code, MIT. No I/O or sockets: host unit tests exercise every
 * parser, encoder, decoder, and reassembly branch without a modem.
 *
 * Wire facts inherited from V4 field measurements on MT6990/T830:
 *   - Modem boots in PDU mode (AT+CMGF=0); text-mode reads and sends set
 *     AT+CMGF=1 idempotently and restore AT+CMGF=0 when finished.
 *   - Reading uses AT+CPMS? + per-slot AT+CMGR=<i> (never CMGL, which had a
 *     vendor RIL crash history and cannot beat bounded early-stop slot scan).
 *   - Sending uses AT+EMGS="<num>","<content>" with CSCS="GSM"/CSMP=37,71,0,241
 *     for GSM7 and CSCS="UCS2"/CSMP=37,71,0,25 for UTF-16BE/UCS2 hex, avoiding
 *     interactive Ctrl-Z AT+CMGS prompts over MIPC.
 */
#ifndef LG_SMS_H
#define LG_SMS_H

#include "lg_json.h"

#include <stddef.h>
#include <stdint.h>

#define SMS_MAX_ADDR 32
#define SMS_MAX_STATUS 24
#define SMS_MAX_TIME 40
#define SMS_MAX_RAW_BODY 1024
#define SMS_MAX_TEXT 2048
#define SMS_MAX_PARTS 8
#define SMS_MAX_MSGS 64
#define SMS_MAX_SEND_GSM7 480
#define SMS_MAX_SEND_UCS2_UNITS 140
#define SMS_MAX_SEND_HEX (SMS_MAX_SEND_UCS2_UNITS * 4)

enum sms_enc {
    SMS_ENC_GSM7 = 0,
    SMS_ENC_UCS2 = 1
};

struct sms_cpms {
    char storage[16];
    int used;
    int total;
};

struct sms_raw_part {
    int idx;
    char status[SMS_MAX_STATUS];
    char from[SMS_MAX_ADDR * 2];
    char time[SMS_MAX_TIME];
    int has_dcs;
    int dcs;
    int has_udh;
    uint16_t udh_ref;
    uint8_t udh_total;
    uint8_t udh_seq;
    char body[SMS_MAX_RAW_BODY];
};

struct sms_msg {
    int idx;
    int indices[SMS_MAX_PARTS];
    int nindices;
    char status[SMS_MAX_STATUS];
    char from[SMS_MAX_ADDR * 2];
    char time[SMS_MAX_TIME];
    char text[SMS_MAX_TEXT];
};

/* Validate destination number: ^\+?[0-9]{3,20}$. Returns 0 ok, -1 invalid. */
int sms_validate_number(const char *num);

/* Encode UTF-8 message text for AT+EMGS.
 * Chooses GSM7 for plain printable ASCII without quotes/control chars (<=480 B),
 * otherwise UTF-16BE uppercase hex (<=140 code units = 560 hex chars).
 * Returns 0 on success, -1 on validation error (reason in err). */
int sms_encode_send(const char *text, enum sms_enc *enc, char *encoded, size_t enc_sz,
                    char *err, size_t err_sz);

/* Decode UTF-16BE/UCS2 hex string to UTF-8 (handles surrogate pairs).
 * Returns decoded byte length (>=0) or -1 on invalid hex or buffer overflow. */
int sms_decode_ucs2_hex(const char *hex, size_t hex_len, char *out, size_t out_sz);

/* Parse AT+CPMS? response ("+CPMS: \"SM\",2,50,..."). Returns 0 ok, -1 error. */
int sms_parse_cpms(const char *resp, struct sms_cpms *out);

/* Parse one AT+CMGR=<idx> response into a raw part (handles optional CSDH=1
 * detailed header and 8-bit/16-bit concat UDH prefixes). Returns 0 ok, -1 empty/err. */
int sms_parse_cmgr(int idx, const char *resp, struct sms_raw_part *out);

/* Group and sort multipart SMS segments by (from, udh_ref, udh_total), decode
 * UCS2-BE payloads to UTF-8, and write reassembled messages into out[].
 * Returns number of messages written (0..max_out). */
int sms_reassemble(const struct sms_raw_part *parts, int nparts,
                   struct sms_msg *out, int max_out);

/* UTF-8 helpers shared by the codec units: decode one code point at *p
 * (0 ok, -1 invalid), and append one code point at *pos (0 ok, -1 no room). */
int sms_utf8_next(const unsigned char **p, uint32_t *cp);
int sms_utf8_emit(uint32_t cp, char *out, size_t out_sz, size_t *pos);

/* Privacy-safe phone number mask for logs: "***1234" (last 4 chars only). */
void sms_mask_number(const char *num, char *out, size_t out_sz);

/* Serialize lg6151m.sms.list.v1 JSON document into out. Returns 0 ok, -1 error. */
int sms_format_list_json(const struct sms_cpms *cpms, const struct sms_msg *msgs,
                         int nmsgs, struct lg_buf *out);

#endif /* LG_SMS_H */
