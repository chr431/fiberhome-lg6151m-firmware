/* Internal declarations shared across lg6151m-modemd C units. */
#ifndef LG_MODEMD_INTERNAL_H
#define LG_MODEMD_INTERNAL_H

#include "mipc.h"

#include <stddef.h>

#define AT_MSGID   0x0003
#define AT_TLV     0x8100
/* The modem answers on tag 0x0100 (observed on hardware: 00 01 05 00 4f 4b 0d 0a
 * for "OK\r\n"); 0x8100 is accepted as well because older notes used it. */
#define AT_RSP_TLV    0x0100
#define MODEM_DOC_MAX (32 * 1024)

/* lg6151m-modemd.c */
int modemd_at_xchg(struct mipc_chan *c, const char *data, size_t len, int cr,
                   char *out, size_t outsz, int first_timeout_ms,
                   const char *stop, size_t *used_out);
int modemd_at_query_ex(struct mipc_chan *c, const char *cmd, char *out,
                       size_t outsz, int first_timeout_ms);
int modemd_at_query(struct mipc_chan *c, const char *cmd, char *out,
                    size_t outsz);

/* modemd_doc_cli.c */
int modemd_doc_open_chan(struct mipc_chan *chan);
int modemd_doc_cmd(int argc, char **argv);
int modemd_reattach_cmd(void);

/* modemd_sms.c */
int modemd_sms_cmd(int argc, char **argv);

#endif
