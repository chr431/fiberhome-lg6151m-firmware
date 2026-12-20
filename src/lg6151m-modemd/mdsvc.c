/* mdsvc - the modem's own services: codecs and the IMS decision.
 *
 * Original code, MIT. mdsvc.h owns the wire facts; this unit has no I/O.
 */
#define _POSIX_C_SOURCE 200809L

#include "mdsvc.h"

#include "mipc.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

const uint8_t mdsvc_ims_config_want[MDSVC_IMS_CONFIG_LEN] = { 1, 0, 0, 0, 1, 1 };

/* ---- scheduling ---- */
#define IMS_STATE_PERIOD_MS 15000ULL  /* registered: how long a reading holds */
#define IMS_STATE_FAST_MS 5000ULL     /* not registered: asked this often */
#define IMS_QUERY_RETRY_MS 3000ULL    /* a read without an answer */
#define IMS_WRITE_RETRY_MS 30000ULL   /* a configuration write */
#define IMS_STUCK_MS 180000ULL        /* written, and still not registered */
#define IMS_CSMS_RETRY_MS 10000ULL
#define IMS_CSMS_RECHECK_MS 60000ULL
/* Not registered: the configuration is read this often, so a modem start
 * that lost it is repaired at the next reading and not three minutes on. */
#define IMS_CONFIG_RECHECK_MS 30000ULL

static uint32_t rd_val(const uint8_t *v, size_t len)
{
    uint32_t x = 0;

    for (size_t i = 0; i < len && i < 4; i++) {
        x |= (uint32_t)v[i] << (8u * i);
    }
    return x;
}

static void wr_u32(uint8_t out[4], uint32_t v)
{
    out[0] = (uint8_t)v;
    out[1] = (uint8_t)(v >> 8);
    out[2] = (uint8_t)(v >> 16);
    out[3] = (uint8_t)(v >> 24);
}

/* ---- IMS codecs ---- */
int mdsvc_ims_query_payload(uint8_t *out, size_t outsz)
{
    static const uint8_t zero[4] = { 0, 0, 0, 0 };
    size_t off = 0;

    if (out == NULL || mipc_tlv_put(out, outsz, 0, 0x0100u, zero, 4, &off) != 0) {
        return -1;
    }
    return (int)off;
}

int mdsvc_ims_set_config_payload(const uint8_t cfg[MDSVC_IMS_CONFIG_LEN], uint8_t *out,
                                 size_t outsz)
{
    static const uint8_t zero[4] = { 0, 0, 0, 0 };
    size_t off = 0;

    if (cfg == NULL || out == NULL || mipc_tlv_put(out, outsz, 0, 0x0100u, zero, 4, &off) != 0 ||
        mipc_tlv_put(out, outsz, off, 0x0102u, cfg, MDSVC_IMS_CONFIG_LEN, &off) != 0) {
        return -1;
    }
    return (int)off;
}

int mdsvc_ims_config_parse(const uint8_t *pay, size_t n, uint8_t cfg[MDSVC_IMS_CONFIG_LEN])
{
    const uint8_t *v = NULL;
    size_t vlen = 0;

    if (pay == NULL || cfg == NULL || mipc_tlv_get(pay, n, 0x0100u, &v, &vlen) != 0 ||
        vlen < MDSVC_IMS_CONFIG_LEN) {
        return -1;
    }
    memcpy(cfg, v, MDSVC_IMS_CONFIG_LEN);
    return 0;
}

int mdsvc_ims_config_is_want(const uint8_t cfg[MDSVC_IMS_CONFIG_LEN])
{
    return cfg != NULL && memcmp(cfg, mdsvc_ims_config_want, MDSVC_IMS_CONFIG_LEN) == 0;
}

int mdsvc_ims_state_parse(const uint8_t *pay, size_t n, int *state)
{
    const uint8_t *v = NULL;
    size_t vlen = 0;

    if (pay == NULL || state == NULL || mipc_tlv_get(pay, n, 0x0101u, &v, &vlen) != 0 ||
        vlen < 1) {
        return -1;
    }
    *state = (int)rd_val(v, vlen);
    return 0;
}

int mdsvc_csms_service(const char *at_resp)
{
    const char *p;

    if (at_resp == NULL || (p = strstr(at_resp, "+CSMS:")) == NULL) {
        return -1;
    }
    p += 6;
    while (*p == ' ') {
        p++;
    }
    if (*p < '0' || *p > '9') {
        return -1;
    }
    {
        char *end = NULL;
        long v;

        errno = 0;
        v = strtol(p, &end, 10);
        if (errno != 0 || end == p || v < 0 || v > INT_MAX) {
            return -1;
        }
        return (int)v;
    }
}

/* ---- the clock ---- */
int mdsvc_time_set_payload(int year, int month, int mday, int hour, int min, int sec,
                           uint8_t *out, size_t outsz)
{
    const int vals[6] = { year, month, mday, hour, min, sec };
    size_t off = 0;

    if (out == NULL) {
        return -1;
    }
    for (int i = 0; i < 6; i++) {
        uint8_t b[4];

        if (vals[i] < 0) {
            return -1;
        }
        wr_u32(b, (uint32_t)vals[i]);
        if (mipc_tlv_put(out, outsz, off, (uint16_t)(0x0100u + (unsigned)i), b, 4, &off) != 0) {
            return -1;
        }
    }
    return (int)off;
}

/* ---- SMS codecs ---- */
int mdsvc_sms_read_payload(int index, uint8_t *out, size_t outsz)
{
    uint8_t mode = 0;    /* PDU */
    uint8_t select = 5;  /* one message by index */
    uint8_t idx[2];
    size_t off = 0;

    if (index < 0 || index > 0xffff || out == NULL) {
        return -1;
    }
    idx[0] = (uint8_t)index;
    idx[1] = (uint8_t)(index >> 8);
    if (mipc_tlv_put(out, outsz, 0, 0x0100u, &mode, 1, &off) != 0 ||
        mipc_tlv_put(out, outsz, off, 0x0101u, &select, 1, &off) != 0 ||
        mipc_tlv_put(out, outsz, off, 0x0102u, idx, 2, &off) != 0) {
        return -1;
    }
    return (int)off;
}

int mdsvc_sms_read_parse(const uint8_t *pay, size_t n, uint32_t *result, int *count,
                         struct mdsvc_sms_record *rec)
{
    const uint8_t *v = NULL;
    size_t vlen = 0;

    if (pay == NULL || result == NULL || count == NULL) {
        return -1;
    }
    if (mipc_tlv_get(pay, n, 0x0000u, &v, &vlen) == 0 && vlen >= 1) {
        *result = rd_val(v, vlen);
    } else {
        *result = 0;
    }
    *count = 0;
    if (mipc_tlv_get(pay, n, 0x0103u, &v, &vlen) == 0 && vlen >= 1) {
        *count = (int)rd_val(v, vlen);
    }
    if (rec == NULL) {
        return 0;
    }
    memset(rec, 0, sizeof(*rec));
    rec->index = -1;
    if (mipc_tlv_get(pay, n, 0x8104u, &v, &vlen) != 0 || vlen < 9) {
        return 0; /* an empty slot: a result and a count, no record */
    }
    rec->index = (int)(v[0] | ((unsigned)v[1] << 8));
    rec->tp_len = v[2];
    rec->status = v[3];
    {
        size_t have = vlen - 8u;
        size_t sca = v[8];
        size_t len = 1u + sca + (size_t)rec->tp_len;

        if (have > sizeof(rec->pdu)) {
            have = sizeof(rec->pdu);
        }
        memcpy(rec->pdu, v + 8, have);
        /* The record is a fixed 256-byte field: its length is the service
         * centre's and the TPDU's, not the field's. */
        rec->pdu_len = (len >= 1u && len <= have) ? len : 0u;
    }
    return 0;
}

int mdsvc_sms_delete_payload(int index, uint8_t *out, size_t outsz)
{
    uint8_t flag = 5;
    uint8_t idx[2];
    size_t off = 0;

    if (index < 0 || index > 0xffff || out == NULL) {
        return -1;
    }
    idx[0] = (uint8_t)index;
    idx[1] = (uint8_t)(index >> 8);
    if (mipc_tlv_put(out, outsz, 0, 0x0100u, &flag, 1, &off) != 0 ||
        mipc_tlv_put(out, outsz, off, 0x0101u, idx, 2, &off) != 0) {
        return -1;
    }
    return (int)off;
}

int mdsvc_sms_store_ind_parse(const uint8_t *pay, size_t n, uint32_t *flag, unsigned *index)
{
    const uint8_t *v = NULL;
    size_t vlen = 0;

    if (pay == NULL || flag == NULL || index == NULL) {
        return -1;
    }
    *flag = 0;
    *index = 0;
    if (mipc_tlv_get(pay, n, 0x0100u, &v, &vlen) == 0) {
        *flag = rd_val(v, vlen);
    }
    if (mipc_tlv_get(pay, n, 0x0101u, &v, &vlen) != 0 || vlen < 1) {
        return -1;
    }
    *index = (unsigned)rd_val(v, vlen);
    return 0;
}

/* ---- the IMS decision ---- */
void mdsvc_ims_init(struct mdsvc_ims *m, unsigned long long now_ms)
{
    memset(m, 0, sizeof(*m));
    m->reg = -1;
    m->csms = -1;
    m->due_ms = now_ms;
}

int mdsvc_ims_next(const struct mdsvc_ims *m, unsigned long long now_ms)
{
    unsigned long long period = m->reg == 1 ? IMS_STATE_PERIOD_MS : IMS_STATE_FAST_MS;

    if (now_ms < m->due_ms) {
        return MDSVC_IMS_NOTHING;
    }
    /* The registration reading first: nothing else is decided on a stale
     * one, and IND 0x4A01 keeps it fresh between reads. */
    if (m->reg < 0 || now_ms - m->state_ms >= period) {
        return MDSVC_IMS_QUERY_STATE;
    }
    if (m->reg == 0) {
        if (!m->cfg_known || now_ms - m->cfg_ms >= IMS_CONFIG_RECHECK_MS) {
            return MDSVC_IMS_QUERY_CONFIG;
        }
        if (!m->cfg_ok) {
            if (m->config_ms != 0u && now_ms - m->config_ms < IMS_WRITE_RETRY_MS) {
                return MDSVC_IMS_NOTHING;
            }
            return MDSVC_IMS_WRITE_CONFIG;
        }
        /* Configured and not registering: once past the window the box
         * measured (six seconds), write it again this often. */
        if (m->config_ms != 0u && now_ms - m->config_ms >= IMS_STUCK_MS) {
            return MDSVC_IMS_WRITE_CONFIG;
        }
        return MDSVC_IMS_NOTHING;
    }
    /* Registered: the SMS domain is a setting, and a modem start or a
     * re-registration can forget it. */
    if (m->csms != MDSVC_CSMS_SERVICE || now_ms - m->csms_ms >= IMS_CSMS_RECHECK_MS) {
        if (m->csms != MDSVC_CSMS_SERVICE && m->csms_ms != 0u &&
            now_ms - m->csms_ms < IMS_CSMS_RETRY_MS) {
            return MDSVC_IMS_NOTHING;
        }
        return MDSVC_IMS_ENSURE_CSMS;
    }
    return MDSVC_IMS_NOTHING;
}

int mdsvc_ims_state_result(struct mdsvc_ims *m, unsigned long long now_ms, int reg)
{
    int changed = m->reg != reg;

    m->reg = reg;
    m->state_ms = now_ms;
    if (reg == 1 && changed) {
        m->due_ms = now_ms; /* the SMS domain at once */
    }
    return changed;
}

void mdsvc_ims_config_result(struct mdsvc_ims *m, unsigned long long now_ms,
                             const uint8_t cfg[MDSVC_IMS_CONFIG_LEN])
{
    m->cfg_known = 1;
    m->cfg_ok = mdsvc_ims_config_is_want(cfg);
    m->cfg_ms = now_ms;
    m->due_ms = now_ms; /* a reading is to be acted on */
}

void mdsvc_ims_config_written(struct mdsvc_ims *m, unsigned long long now_ms)
{
    m->config_ms = now_ms;
    m->cfg_writes++;
    m->cfg_known = 0; /* read it back before trusting it */
    m->due_ms = now_ms;
}

void mdsvc_ims_csms_result(struct mdsvc_ims *m, unsigned long long now_ms, int service)
{
    m->csms = (service == MDSVC_CSMS_SERVICE) ? 1 : 0;
    m->csms_ms = now_ms;
    m->due_ms = now_ms;
}

void mdsvc_ims_failed(struct mdsvc_ims *m, unsigned long long now_ms, int action)
{
    unsigned long long retry = IMS_QUERY_RETRY_MS;

    if (action == MDSVC_IMS_WRITE_CONFIG) {
        retry = IMS_WRITE_RETRY_MS;
        m->config_ms = now_ms; /* the wait counts from the attempt */
        m->cfg_known = 0;
    } else if (action == MDSVC_IMS_ENSURE_CSMS) {
        retry = IMS_CSMS_RETRY_MS;
        m->csms_ms = now_ms;
    } else if (action == MDSVC_IMS_QUERY_CONFIG) {
        m->cfg_known = 0;
    }
    m->due_ms = now_ms + retry;
}
