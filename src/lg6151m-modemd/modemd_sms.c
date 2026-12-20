/* lg6151m-modemd - SMS over MIPC AT/PDU CLI commands. Original code, MIT. */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

#include "modemd_internal.h"

#include "lg_json.h"
#include "lg_sink.h"
#include "lg_util.h"
#include "mdsvc.h"
#include "sms.h"
#include "sms_pdu.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void sms_err_json(const char *schema, const char *msg)
{
    struct lg_buf b;
    lg_buf_init(&b);
    lg_buf_puts(&b, "{\"schema\":");
    lg_buf_put_json_string(&b, schema);
    lg_buf_puts(&b, ",\"ok\":false,\"error\":");
    lg_buf_put_json_string(&b, msg != NULL ? msg : "sms operation failed");
    lg_buf_puts(&b, "}\n");
    fputs(lg_buf_cstr(&b), stdout);
    lg_buf_free(&b);
}

/* The store read the way the stock firmware reads it: MIPC 0x0607, the PDU
 * of one slot by index, decoded by sms_pdu.c. No AT mode is touched.
 * Returns 0 with the list printed, 3 with an error printed, and 1 when the
 * modem did not answer the first read - then the text-mode reader below is
 * the fallback (it was the path proved on this box first). */
static int sms_list_pdu_mode(void)
{
    struct mipc_chan chan;
    struct sms_cpms cpms;
    struct sms_raw_part *parts = NULL;
    struct sms_msg *msgs = NULL;
    int nparts = 0;
    int nmsgs = 0;
    char text[1536];
    struct lg_buf out;
    int max_slot;
    int rc = 1;

    memset(&cpms, 0, sizeof cpms);
    memset(&chan, 0, sizeof chan);
    chan.fd = -1;
    if (modemd_doc_open_chan(&chan) != 0) {
        sms_err_json("lg6151m.sms.list.v1", "the modem has no free MIPC channel");
        return 3;
    }
    if (modemd_at_query(&chan, "AT+CPMS?", text, sizeof text) != 0 ||
        sms_parse_cpms(text, &cpms) != 0) {
        mipc_chan_close(&chan);
        sms_err_json("lg6151m.sms.list.v1", "cannot query SMS storage (AT+CPMS?)");
        return 3;
    }
    parts = calloc(SMS_MAX_MSGS * 2, sizeof(*parts));
    msgs = calloc(SMS_MAX_MSGS, sizeof(*msgs));
    if (parts == NULL || msgs == NULL) {
        rc = 3;
        sms_err_json("lg6151m.sms.list.v1", "out of memory");
        goto out;
    }
    max_slot = cpms.total > 0 ? cpms.total : cpms.used;
    if (max_slot > 255) {
        max_slot = 255;
    }
    for (int i = 1; i <= max_slot && nparts < cpms.used && nparts < SMS_MAX_MSGS * 2; i++) {
        uint8_t pay[32];
        uint8_t rsp[MIPC_MAX_PAYLOAD];
        struct mdsvc_sms_record rec;
        uint32_t result = 0;
        int count = 0;
        int n;
        int got;

        n = mdsvc_sms_read_payload(i, pay, sizeof pay);
        got = n > 0 ? mipc_chan_xact_typed(&chan, MDSVC_REQ_SMS_READ, MDSVC_SIM_TYPE, pay,
                                          (size_t)n, 2500, 0, rsp, sizeof rsp, NULL)
                    : -1;
        if (got < 0) {
            /* Not answered: with nothing read yet the text mode may;
             * with something read, that something is the list. */
            if (nparts > 0) {
                rc = 0;
            }
            goto out;
        }
        (void)mdsvc_sms_read_parse(rsp, (size_t)got, &result, &count, &rec);
        if (result != 0 || rec.pdu_len == 0) {
            continue;
        }
        if (sms_pdu_parse_deliver(rec.pdu, rec.pdu_len, rec.index, rec.status,
                                  &parts[nparts]) == 0) {
            nparts++;
        }
    }
    rc = 0;
out:
    mipc_chan_close(&chan);
    if (rc == 0) {
        nmsgs = sms_reassemble(parts, nparts, msgs, SMS_MAX_MSGS);
        lg_buf_init(&out);
        (void)sms_format_list_json(&cpms, msgs, nmsgs, &out);
        printf("%s\n", lg_buf_cstr(&out));
        lg_buf_free(&out);
    }
    free(parts);
    free(msgs);
    return rc;
}

static int sms_list_text_mode(void)
{
    struct mipc_chan chan;
    struct sms_cpms cpms;
    struct sms_raw_part *parts = NULL;
    struct sms_msg *msgs = NULL;
    int nparts = 0;
    int nmsgs = 0;
    char text[1536];
    struct lg_buf out;

    memset(&chan, 0, sizeof chan);
    chan.fd = -1;
    if (modemd_doc_open_chan(&chan) != 0) {
        sms_err_json("lg6151m.sms.list.v1", "the modem has no free MIPC channel");
        return 3;
    }
    if (modemd_at_query(&chan, "AT+CMGF=1", text, sizeof text) != 0 || strstr(text, "OK") == NULL) {
        mipc_chan_close(&chan);
        sms_err_json("lg6151m.sms.list.v1", "modem refused text mode (AT+CMGF=1)");
        return 3;
    }
    (void)modemd_at_query(&chan, "AT+CSCS=\"GSM\"", text, sizeof text);
    (void)modemd_at_query(&chan, "AT+CSDH=1", text, sizeof text);

    memset(&cpms, 0, sizeof cpms);
    if (modemd_at_query(&chan, "AT+CPMS?", text, sizeof text) != 0 ||
        sms_parse_cpms(text, &cpms) != 0) {
        (void)modemd_at_query(&chan, "AT+CMGF=0", text, sizeof text);
        mipc_chan_close(&chan);
        sms_err_json("lg6151m.sms.list.v1", "cannot query SMS storage (AT+CPMS?)");
        return 3;
    }

    parts = calloc(SMS_MAX_MSGS * 2, sizeof(*parts));
    msgs = calloc(SMS_MAX_MSGS, sizeof(*msgs));
    if (parts == NULL || msgs == NULL) {
        (void)modemd_at_query(&chan, "AT+CMGF=0", text, sizeof text);
        mipc_chan_close(&chan);
        free(parts);
        free(msgs);
        sms_err_json("lg6151m.sms.list.v1", "out of memory");
        return 3;
    }

    if (cpms.used > 0) {
        int max_slot = cpms.total > 0 ? cpms.total : (cpms.used + 10);
        if (max_slot > 100) {
            max_slot = 100;
        }
        for (int i = 1; i <= max_slot && nparts < cpms.used && nparts < SMS_MAX_MSGS * 2; i++) {
            char cmd[32];
            snprintf(cmd, sizeof cmd, "AT+CMGR=%d", i);
            if (modemd_at_query(&chan, cmd, text, sizeof text) == 0) {
                if (sms_parse_cmgr(i, text, &parts[nparts]) == 0) {
                    nparts++;
                }
            }
        }
    }
    (void)modemd_at_query(&chan, "AT+CMGF=0", text, sizeof text);
    mipc_chan_close(&chan);

    nmsgs = sms_reassemble(parts, nparts, msgs, SMS_MAX_MSGS);
    lg_buf_init(&out);
    (void)sms_format_list_json(&cpms, msgs, nmsgs, &out);
    printf("%s\n", lg_buf_cstr(&out));
    lg_buf_free(&out);
    free(parts);
    free(msgs);
    return 0;
}

/* The send as TS 27.005 has it in PDU mode: AT+CMGS=<length>, the PDU and
 * Ctrl-Z. Measured on the box 2026-11-30: the modem takes the PDU of one
 * message and answers in about half a second, and refuses every other PDU at
 * once with +CMS ERROR: 513 - a first octet that asks for a status report,
 * carries a validity period or a user-data header - and refuses the same
 * PDU through MIPC 0x0605 (cause 0x00210201, the same 513, whichever port,
 * service centre or length field it is given), the request the stock
 * firmware's own sender builds. So a text is one message here.
 *
 * Returns 0 sent (*message_ref set), 1 refused by the modem (nothing went
 * out), -1 no answer - which may have gone out, and is never asked again. */
static int sms_send_cmgs(struct mipc_chan *chan, const uint8_t *pdu, size_t len, int *message_ref)
{
    char line[64];
    char hex[SMS_PDU_MAX * 2 + 1];
    char text[512];
    size_t used = 0;
    int tp = sms_pdu_tp_len(pdu, len);
    int ok = 0;

    if (message_ref != NULL) {
        *message_ref = -1;
    }
    if (tp <= 0 || len > SMS_PDU_MAX) {
        return 1;
    }
    snprintf(line, sizeof line, "AT+CMGS=%d", tp);
    if (modemd_at_xchg(chan, line, strlen(line), 1, text, sizeof text, 3000, ">", &used) != 1 ||
        lg_mem_find(text, used, ">") == NULL) {
        /* No prompt: a final code that is not a prompt is the modem's word. */
        return lg_at_final(text, used, &ok) ? 1 : -1;
    }
    for (size_t i = 0; i < len; i++) {
        snprintf(hex + i * 2, 3, "%02x", pdu[i]);
    }
    hex[len * 2] = 0x1a; /* Ctrl-Z ends the PDU; no line end after it */
    if (modemd_at_xchg(chan, hex, len * 2 + 1, 0, text, sizeof text, 25000, NULL, &used) != 1) {
        return -1;
    }
    if (!lg_at_final(text, used, &ok) || !ok) {
        return ok ? -1 : 1;
    }
    {
        const char *p = lg_mem_find(text, used, "+CMGS:");

        if (message_ref != NULL && p != NULL) {
            int val = 0;
            if (lg_parse_int_prefix(p + 6, &val) == 0) {
                *message_ref = val;
            }
        }
    }
    return 0;
}

static void modemd_cli_log(const char *level, const char *msg)
{
    lg_sink_t s;

    if (lg_sink_init(&s, NULL, NULL, NULL, "lg6151m-modemd") == 0) {
        (void)lg_sink_log(&s, level, msg, 200);
    }
}

static int sms_send_emgs(struct mipc_chan *chan, const char *num, const char *body);

static int sms_send_cmd(const char *num, const char *body)
{
    struct mipc_chan chan;
    struct sms_pdu_part parts[SMS_MAX_PARTS];
    enum sms_pdu_enc enc = SMS_PDU_ENC_GSM7;
    char err[160] = "";
    char text[64];
    char masked[16];
    char logbuf[220];
    unsigned long long started = lg_mono_ms();
    int mr = -1;
    int nparts;
    int rc;

    if (sms_validate_number(num) != 0) {
        sms_err_json("lg6151m.sms.send.v1", "invalid destination number (3-20 digits, optional +)");
        return 2;
    }
    nparts = sms_pdu_build_submit(num, body, parts, SMS_MAX_PARTS, &enc, err, sizeof err);
    if (nparts < 0) {
        sms_err_json("lg6151m.sms.send.v1", err[0] != '\0' ? err : "invalid message text");
        return 2;
    }
    if (nparts != 1) {
        sms_err_json("lg6151m.sms.send.v1",
                     "the text is more than one message (160 GSM 7-bit or 70 UCS2 characters), "
                     "and this modem refuses a concatenated message");
        return 2;
    }

    memset(&chan, 0, sizeof chan);
    chan.fd = -1;
    if (modemd_doc_open_chan(&chan) != 0) {
        sms_err_json("lg6151m.sms.send.v1", "the modem has no free MIPC channel");
        return 3;
    }
    /* The stock sender's first lines: PDU mode, unchecked there as here (the
     * modem is in it unless something left it elsewhere), and the service
     * domain (see AT+EMGS below). */
    (void)modemd_at_query(&chan, "AT+CMGF=0", text, sizeof text);
    (void)modemd_at_query(&chan, "AT+CGSMS=2", text, sizeof text);
    rc = sms_send_cmgs(&chan, parts[0].pdu, parts[0].len, &mr);
    sms_mask_number(num, masked, sizeof masked);
    if (rc == 1) {
        /* The text form takes the channel over and closes it. */
        snprintf(logbuf, sizeof logbuf, "sms send: AT+CMGS refused the message; asking AT+EMGS");
        modemd_cli_log("info", logbuf);
        return sms_send_emgs(&chan, num, body);
    }
    snprintf(logbuf, sizeof logbuf, "sms send to=%s len=%zu enc=%s via=at-cmgs-pdu sent=%d%s in %llu ms",
             masked, strlen(body), enc == SMS_PDU_ENC_UCS2 ? "ucs2" : "gsm7", rc == 0,
             rc == 0 ? "" : " (no answer)", lg_mono_ms() - started);
    modemd_cli_log(rc == 0 ? "info" : "warn", logbuf);
    mipc_chan_close(&chan);
    if (rc == 0) {
        printf("{\"schema\":\"lg6151m.sms.send.v1\",\"ok\":true,\"via\":\"at-cmgs-pdu\","
               "\"encoding\":\"%s\",\"message_ref\":%d,\"ms\":%llu}\n",
               enc == SMS_PDU_ENC_UCS2 ? "ucs2" : "gsm7", mr, lg_mono_ms() - started);
        return 0;
    }
    sms_err_json("lg6151m.sms.send.v1", "the modem did not answer the SMS send");
    return 3;
}

/* The text form: AT+EMGS, which V4's record has delivering on this modem
 * (CLM-RIL-ZERO). One message, 480 GSM 7-bit or 140 UCS2 characters. It
 * closes the channel. */
static int sms_send_emgs(struct mipc_chan *chan, const char *num, const char *body)
{
    enum sms_enc enc = SMS_ENC_GSM7;
    char encoded[SMS_MAX_SEND_HEX + 16];
    char cmd[SMS_MAX_SEND_HEX + 96];
    char resp[512];
    char err[128] = "";
    char masked[16];
    int ok = 0;

    if (sms_encode_send(body, &enc, encoded, sizeof encoded, err, sizeof err) != 0) {
        mipc_chan_close(chan);
        sms_err_json("lg6151m.sms.send.v1", err[0] != '\0' ? err : "invalid message text");
        return 2;
    }
    if (modemd_at_query(chan, "AT+CMGF=1", resp, sizeof resp) != 0 || strstr(resp, "OK") == NULL) {
        mipc_chan_close(chan);
        sms_err_json("lg6151m.sms.send.v1", "modem refused text mode (AT+CMGF=1)");
        return 3;
    }
    /* Modem defaults to CGSMS=1 (CS only), which fails with +CME ERROR: 331
     * ("no network service") when camped on 5G NR SA (+C5GREG: 0,1, +CREG: 0,0).
     * CGSMS=2 selects Packet Domain (5G NAS/PS) preferred with CS fallback. */
    (void)modemd_at_query(chan, "AT+CGSMS=2", resp, sizeof resp);
    if (enc == SMS_ENC_UCS2) {
        (void)modemd_at_query(chan, "AT+CSMP=37,71,0,25", resp, sizeof resp);
        (void)modemd_at_query(chan, "AT+CSCS=\"UCS2\"", resp, sizeof resp);
    } else {
        (void)modemd_at_query(chan, "AT+CSMP=37,71,0,241", resp, sizeof resp);
        (void)modemd_at_query(chan, "AT+CSCS=\"GSM\"", resp, sizeof resp);
    }
    snprintf(cmd, sizeof cmd, "AT+EMGS=\"%s\",\"%s\"", num, encoded);
    resp[0] = '\0';
    if (modemd_at_query_ex(chan, cmd, resp, sizeof resp, 25000) == 0 &&
        strstr(resp, "OK") != NULL && strstr(resp, "ERROR") == NULL) {
        ok = 1;
    }
    (void)modemd_at_query(chan, "AT+CMGF=0", err, sizeof err);
    mipc_chan_close(chan);

    sms_mask_number(num, masked, sizeof masked);
    {
        char flat[96];
        size_t fi = 0;
        for (size_t ri = 0; resp[ri] != '\0' && fi + 1 < sizeof flat; ri++) {
            char ch = resp[ri];
            if (ch == '\r' || ch == '\n' || ch == '\t') {
                if (fi > 0 && flat[fi - 1] != ' ') {
                    flat[fi++] = ' ';
                }
            } else if ((unsigned char)ch >= 0x20 && (unsigned char)ch < 0x7F) {
                flat[fi++] = ch;
            }
        }
        while (fi > 0 && flat[fi - 1] == ' ') {
            fi--;
        }
        flat[fi] = '\0';
        {
            char logbuf[220];
            snprintf(logbuf, sizeof logbuf, "sms send %s to=%s len=%zu enc=%s rsp=%s",
                     ok ? "ok" : "failed", masked, strlen(body),
                     enc == SMS_ENC_UCS2 ? "ucs2" : "gsm7",
                     flat[0] != '\0' ? flat : "timeout");
            modemd_cli_log(ok ? "info" : "warn", logbuf);
        }
        if (!ok) {
            char emsg[160];
            snprintf(emsg, sizeof emsg, "modem failed to send SMS (%s)",
                     flat[0] != '\0' ? flat : "timeout");
            sms_err_json("lg6151m.sms.send.v1", emsg);
            return 3;
        }
    }
    printf("{\"schema\":\"lg6151m.sms.send.v1\",\"ok\":true,\"via\":\"at-emgs\",\"encoding\":\"%s\"}\n",
           enc == SMS_ENC_UCS2 ? "ucs2" : "gsm7");
    return 0;
}

static int sms_delete_cmd(int argc, char **argv)
{
    struct mipc_chan chan;
    int idxs[SMS_MAX_PARTS];
    int nidx = 0;
    char text[256];
    struct lg_buf out;

    if (argc < 4) {
        sms_err_json("lg6151m.sms.delete.v1", "delete requires at least one slot index");
        return 2;
    }
    for (int i = 3; i < argc && nidx < SMS_MAX_PARTS; i++) {
        char *end = NULL;
        long v = strtol(argv[i], &end, 10);
        if (end == argv[i] || *end != '\0' || v < 1 || v > 255) {
            sms_err_json("lg6151m.sms.delete.v1", "slot index must be an integer between 1 and 255");
            return 2;
        }
        idxs[nidx++] = (int)v;
    }

    memset(&chan, 0, sizeof chan);
    chan.fd = -1;
    if (modemd_doc_open_chan(&chan) != 0) {
        sms_err_json("lg6151m.sms.delete.v1", "the modem has no free MIPC channel");
        return 3;
    }
    /* MIPC 0x0609 is the stock deleter; AT+CMGD is the form proved on this
     * box first, and answers when the modem will not take the request. */
    (void)modemd_at_query(&chan, "AT+CMGF=0", text, sizeof text);
    for (int i = 0; i < nidx; i++) {
        uint8_t pay[16];
        uint8_t rsp[256];
        uint32_t result = 0;
        char cmd[32];
        int n = mdsvc_sms_delete_payload(idxs[i], pay, sizeof pay);
        int got = n > 0 ? mipc_chan_xact_typed(&chan, MDSVC_REQ_SMS_DELETE, MDSVC_SIM_TYPE,
                                              pay, (size_t)n, 3000, 0, rsp, sizeof rsp, NULL)
                        : -1;

        if (got >= 0) {
            (void)mipc_tlv_result(rsp, (size_t)got, &result);
            if (result == 0) {
                continue;
            }
        }
        snprintf(cmd, sizeof cmd, "AT+CMGD=%d", idxs[i]);
        (void)modemd_at_query(&chan, "AT+CMGF=1", text, sizeof text);
        if (modemd_at_query(&chan, cmd, text, sizeof text) != 0 || strstr(text, "ERROR") != NULL) {
            (void)modemd_at_query(&chan, "AT+CMGF=0", text, sizeof text);
            mipc_chan_close(&chan);
            sms_err_json("lg6151m.sms.delete.v1", "modem failed to delete SMS slot");
            return 3;
        }
        (void)modemd_at_query(&chan, "AT+CMGF=0", text, sizeof text);
    }
    mipc_chan_close(&chan);

    lg_buf_init(&out);
    lg_buf_puts(&out, "{\"schema\":\"lg6151m.sms.delete.v1\",\"ok\":true,\"deleted\":[");
    for (int i = 0; i < nidx; i++) {
        if (i > 0) {
            lg_buf_putc(&out, ',');
        }
        lg_buf_put_json_int(&out, idxs[i]);
    }
    lg_buf_puts(&out, "]}");
    printf("%s\n", lg_buf_cstr(&out));
    lg_buf_free(&out);
    return 0;
}

int modemd_sms_cmd(int argc, char **argv)
{
    const char *sub = argc > 2 ? argv[2] : NULL;

    if (sub == NULL) {
        sms_err_json("lg6151m.sms.error.v1", "sms needs list|send|delete");
        return 2;
    }
    if (strcmp(sub, "list") == 0) {
        if (sms_list_pdu_mode() == 1) {
            return sms_list_text_mode();
        }
        return 0;
    }
    if (strcmp(sub, "send") == 0) {
        if (argc < 5) {
            sms_err_json("lg6151m.sms.send.v1", "sms send requires NUMBER and TEXT");
            return 2;
        }
        return sms_send_cmd(argv[3], argv[4]);
    }
    if (strcmp(sub, "delete") == 0) {
        return sms_delete_cmd(argc, argv);
    }
    sms_err_json("lg6151m.sms.error.v1", "unknown sms subcommand (use list|send|delete)");
    return 2;
}
