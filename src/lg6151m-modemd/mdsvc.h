/* mdsvc - the modem's own services on the netagent port: the IMS bring-up,
 * the modem clock, and the native SMS store (ADR-0047).
 *
 * Original code, MIT. Pure functions: the MIPC codecs and the decision of
 * what to do next, with no I/O, so a host test walks every branch. The
 * runtime that sends and receives is netagent_run.c.
 *
 * Wire facts, each measured on the box or read from the vendor binaries on
 * 2026-11-30 (docs/investigations/modem-ims-netagent.md, the evening
 * resolution; _local/evidence/2026-11-30-static-substitution-audit/):
 *   - IMS configuration: REQ 0x0A00 (TLV 0x0100 u32 = 0, 0x0102 = 6 bytes),
 *     read back with 0x0A02 (answer 0x0A03, TLV 0x0100 = 6 bytes); the
 *     registration state is 0x0A04 (answer 0x0A05, TLV 0x0101 u8: 1 is
 *     registered), and IND 0x4A01 carries the same TLV.
 *   - The clock: REQ 0x0041, six u32 - year, month, day, hour, minute,
 *     second - answered by 0x0042 (scd@0x00401eb0; the 48-byte form is the
 *     one the modem answered).
 *   - SMS: read 0x0607 (0x0100 u8 = 0, 0x0101 u8 = 5, 0x0102 u16 = the
 *     index), answer 0x0608 (0x0103 u16 = the count, 0x0104 = a 264-byte
 *     record); delete 0x0609 (0x0100 u8 = 5, 0x0101 u16 = the index);
 *     new-message indication 0x4603 (0x0100 u32 store flag, 0x0101 u16
 *     message index). All ql_ril_service, all type 0x10. The stock sender's
 *     0x0605 is not here: this modem refuses it (2026-11-30, cause 0x00210201
 *     for every form; the send is AT+CMGS in lg6151m-modemd.c).
 */
#ifndef LG_MDSVC_H
#define LG_MDSVC_H

#include <stddef.h>
#include <stdint.h>

#define MDSVC_REQ_IMS_SET_CONFIG 0x0A00u
#define MDSVC_RSP_IMS_SET_CONFIG 0x0A01u
#define MDSVC_REQ_IMS_GET_CONFIG 0x0A02u
#define MDSVC_RSP_IMS_GET_CONFIG 0x0A03u
#define MDSVC_REQ_IMS_GET_STATE 0x0A04u
#define MDSVC_RSP_IMS_GET_STATE 0x0A05u
#define MDSVC_IND_IMS_STATE 0x4A01u
#define MDSVC_REQ_TIME_SET 0x0041u
#define MDSVC_RSP_TIME_SET 0x0042u
#define MDSVC_IND_SMS_STORE 0x4603u
#define MDSVC_REQ_SMS_READ 0x0607u
#define MDSVC_RSP_SMS_READ 0x0608u
#define MDSVC_REQ_SMS_DELETE 0x0609u
#define MDSVC_RSP_SMS_DELETE 0x060Au

#define MDSVC_SIM_TYPE 0x10u
#define MDSVC_IMS_CONFIG_LEN 6
/* The configuration that registered IMS on this box within six seconds
 * (2026-11-30). The modem starts with all six bytes zero and IMS never
 * leaves "disabled"; the two trailing bytes are what AT+CSMS=1 needs. */
extern const uint8_t mdsvc_ims_config_want[MDSVC_IMS_CONFIG_LEN];

/* The service AT+CSMS selects: 1 is the one this modem's IMS domain
 * answers for ("+CSMS: 1, 1, 1"). */
#define MDSVC_CSMS_SERVICE 1

/* ---- IMS ---- */
/* TLV 0x0100 = 0: the payload of the state and configuration reads. */
int mdsvc_ims_query_payload(uint8_t *out, size_t outsz);
int mdsvc_ims_set_config_payload(const uint8_t cfg[MDSVC_IMS_CONFIG_LEN], uint8_t *out,
                                 size_t outsz);
/* 0x0A03: TLV 0x0100, six bytes. Returns 0, -1 absent or short. */
int mdsvc_ims_config_parse(const uint8_t *pay, size_t n, uint8_t cfg[MDSVC_IMS_CONFIG_LEN]);
/* 0x0A05 and 0x4A01: TLV 0x0101. Returns 0, -1 absent. */
int mdsvc_ims_state_parse(const uint8_t *pay, size_t n, int *state);
int mdsvc_ims_config_is_want(const uint8_t cfg[MDSVC_IMS_CONFIG_LEN]);
/* "+CSMS: <service>,<mt>,<mo>,<bm>": the service, or -1. */
int mdsvc_csms_service(const char *at_resp);

enum mdsvc_ims_action {
    MDSVC_IMS_NOTHING = 0,
    MDSVC_IMS_QUERY_STATE,  /* 0x0A04 */
    MDSVC_IMS_QUERY_CONFIG, /* 0x0A02 */
    MDSVC_IMS_WRITE_CONFIG, /* 0x0A00 */
    MDSVC_IMS_ENSURE_CSMS    /* AT+CSMS?, then AT+CSMS=1 unless it reads 1 */
};

/* What the netagent knows and when it last knew it. */
struct mdsvc_ims {
    int reg;       /* -1 unknown, 0 not registered, 1 registered */
    int cfg_known; /* a 0x0A02 answer was read */
    int cfg_ok;    /* and it equals mdsvc_ims_config_want */
    int csms;      /* -1 unknown, 0 another service, 1 MDSVC_CSMS_SERVICE */
    unsigned cfg_writes;
    unsigned long long due_ms;    /* nothing before this */
    unsigned long long state_ms;  /* when reg was last learned */
    unsigned long long cfg_ms;    /* when the configuration was last read */
    unsigned long long config_ms; /* when the configuration was last written */
    unsigned long long csms_ms;   /* when CSMS was last read or set */
};

void mdsvc_ims_init(struct mdsvc_ims *m, unsigned long long now_ms);
/* The next action, NOTHING until due_ms. Returns 1 from the result
 * functions when the registration they report changed. */
int mdsvc_ims_next(const struct mdsvc_ims *m, unsigned long long now_ms);
int mdsvc_ims_state_result(struct mdsvc_ims *m, unsigned long long now_ms, int reg);
void mdsvc_ims_config_result(struct mdsvc_ims *m, unsigned long long now_ms,
                             const uint8_t cfg[MDSVC_IMS_CONFIG_LEN]);
void mdsvc_ims_config_written(struct mdsvc_ims *m, unsigned long long now_ms);
void mdsvc_ims_csms_result(struct mdsvc_ims *m, unsigned long long now_ms, int service);
/* The request or the AT line got no usable answer: try again later. */
void mdsvc_ims_failed(struct mdsvc_ims *m, unsigned long long now_ms, int action);

/* ---- the clock ---- */
/* Six u32: year, month 1..12, day, hour, minute, second. */
int mdsvc_time_set_payload(int year, int month, int mday, int hour, int min, int sec,
                           uint8_t *out, size_t outsz);

/* ---- SMS ---- */
int mdsvc_sms_read_payload(int index, uint8_t *out, size_t outsz);
/* The 0x0608 record: index u16 at +0, TPDU length u8 at +2, store status
 * u8 at +3, the PDU (its service centre first) from +8. */
#define MDSVC_SMS_RECORD_LEN 264
struct mdsvc_sms_record {
    int index;
    int tp_len;
    int status;
    uint8_t pdu[256];
    size_t pdu_len;
};
/* 0x0608: the result, the stored count (TLV 0x0103) and, when one message
 * is in the answer, its record. Returns 0, -1 malformed; rec may be NULL. */
int mdsvc_sms_read_parse(const uint8_t *pay, size_t n, uint32_t *result, int *count,
                         struct mdsvc_sms_record *rec);
int mdsvc_sms_delete_payload(int index, uint8_t *out, size_t outsz);
/* 0x4603. Returns 0, -1 malformed. */
int mdsvc_sms_store_ind_parse(const uint8_t *pay, size_t n, uint32_t *flag, unsigned *index);

#endif /* LG_MDSVC_H */
