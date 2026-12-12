/* sms_pdu - SMS-SUBMIT encoding and SMS-DELIVER parsing in PDU mode.
 *
 * Original code, MIT. Pure functions, no I/O. The octets are the ones
 * AT+CMGS carries out and AT+CMGR and the modem's native read (MIPC 0x0607)
 * carry in - measured 2026-11-30, a 0x0607 read matched AT+CMGL=4 byte for
 * byte - so this unit turns V5's text into octets and a stored message's
 * octets into the fields sms_reassemble() already groups.
 *
 * One message carries 160 GSM 7-bit septets or 140 octets; a longer text is
 * split into concatenated parts (UDH information element 0x00, an 8-bit
 * reference), at most SMS_MAX_PARTS of them.
 */
#ifndef LG_SMS_PDU_H
#define LG_SMS_PDU_H

#include "sms.h"

#include <stddef.h>
#include <stdint.h>

/* The MIPC 0x8101 field and AT+CMGS both cap a message at 256 octets. */
#define SMS_PDU_MAX 256
/* One concatenated part's user-data header: 05 00 03 <ref> <total> <seq>. */
#define SMS_PDU_UDH_LEN 6
#define SMS_PDU_GSM7_SINGLE 160
#define SMS_PDU_GSM7_PART 153 /* 160 less the 7 septets the header occupies */
#define SMS_PDU_UCS2_SINGLE 70
#define SMS_PDU_UCS2_PART 67  /* 140 less 6 octets, in 2-octet units */

enum sms_pdu_enc {
    SMS_PDU_ENC_GSM7 = 0,
    SMS_PDU_ENC_UCS2 = 1
};

struct sms_pdu_part {
    uint8_t pdu[SMS_PDU_MAX];
    size_t len;
    uint8_t ref;
    uint8_t total;
    uint8_t seq; /* 1..total */
};

/* Pack UTF-8 text as default-alphabet septets (TS 23.038, extension table
 * for form feed and ^ { } \ | ~ and the euro sign). Returns 0 with the octet
 * and septet counts, 1 when a character is outside the alphabet (the caller
 * sends UCS2 instead), -1 on invalid UTF-8 or no room. */
int sms_gsm7_pack(const char *text, uint8_t *out, size_t out_max, size_t *octets,
                  size_t *septets);

/* Unpack septets to UTF-8. septets is the user-data length; skip_septets
 * steps over a user-data header that shares the first octets. Returns the
 * UTF-8 length (>= 0) or -1. */
int sms_gsm7_unpack(const uint8_t *ud, size_t ud_octets, size_t septets,
                    size_t skip_septets, char *out, size_t out_sz);

/* Build one SMS-SUBMIT, or concatenated parts, to dest with the
 * subscription's default service centre (sca length 0), no validity period
 * and no status report asked - what this modem's PDU path takes - GSM 7-bit
 * when the alphabet carries every character, UCS2 otherwise. Returns the
 * part count (>= 1), or -1 with a sentence in err. */
int sms_pdu_build_submit(const char *dest, const char *text, struct sms_pdu_part *parts,
                         int max_parts, enum sms_pdu_enc *enc, char *err, size_t err_sz);

/* The length AT+CMGS names: the TPDU's octets, the service centre excluded. */
int sms_pdu_tp_len(const uint8_t *pdu, size_t len);

/* The store status byte of the 0x0607 record as the name AT+CMGR prints. */
const char *sms_pdu_status_name(int status);

/* Parse a stored message (SMS-DELIVER, or a stored SMS-SUBMIT) with its
 * service centre into a raw part for sms_reassemble(): body is the GSM 7-bit
 * text or the hex of an 8-bit / UCS2 user data. Returns 0, -1 malformed, 1
 * when the TPDU is of another type (a status report, for instance). */
int sms_pdu_parse_deliver(const uint8_t *pdu, size_t len, int idx, int status,
                          struct sms_raw_part *out);

#endif /* LG_SMS_PDU_H */
