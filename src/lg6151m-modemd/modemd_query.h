/* lg6151m-modemd read-only MIPC queries (cells / band / AT).
 *
 * Original code, MIT. Payload layouts come from the V4 client evidence in
 * docs/investigations/p5-modem.md (E5). The offsets are documented there and
 * are unit tested with synthetic vectors. The AT answers this file parses
 * (CPIN/COPS/CSQ) were measured on the device on 2026-11-23; the three
 * registration reports (+C5GREG: 0,1 with +CEREG, +CREG and +CGREG at 0,0 on
 * an NR SA bearer) on 2026-12-03.
 */
#ifndef MODEMD_QUERY_H
#define MODEMD_QUERY_H

#include "modem_fsm.h"

#include <stddef.h>
#include <stdint.h>

#define MODEM_CELL_MAX 24
#define MODEM_CELL_REC 0xB8

struct modem_cell {
    int serving;
    int is_lte;
    char plmn[8];
    uint32_t cid;
    uint32_t ta;
    uint32_t pci;
    uint32_t arfcn;
    uint32_t tac;
    int rsrp;
    int sinr;
    int rsrq;
    uint32_t band;
};

struct modem_band {
    int valid;
    int cqi;
    unsigned band;
    uint32_t arfcn;
    char bw[8];
};

/* Decode a cells response payload (TLV stream holding a 0xB8-byte record
 * array). Returns the number of records decoded, or -1 when the array tag is
 * absent. */
int modem_cells_decode(const uint8_t *payload, size_t len, struct modem_cell *out, int maxout);

/* Infer 3GPP NR (TS 38.104) or LTE (TS 36.101) band number from DL ARFCN.
 * Sets *is_lte_out to 1 for LTE EARFCN matches and 0 for NR-ARFCN matches.
 * Returns 0 when the ARFCN does not fall in a known range. */
unsigned modem_infer_band_from_arfcn(uint32_t arfcn, int *is_lte_out);

/* Format a decoded cell's band ("N41", "B3", or "-" when unknown). */
void modem_format_cell_band(const struct modem_cell *c, char *buf, size_t sz);

/* Decode a get_band_info response payload (TLV 0x0109). */
int modem_band_decode(const uint8_t *payload, size_t len, struct modem_band *out);

/* Build the 8-byte get_band_info query value (RAT selector: 1 = LTE, 2 = NR). */
void modem_band_query(uint8_t out[8], unsigned rat);

/* The registration reports of TS 27.007, one per RAT, in the order asked:
 * +C5GREG is NG-RAN (NR SA), +CEREG E-UTRA, +CREG GERAN and UTRAN. Each
 * answers "<n>,<stat>" with the same <stat> code as enum modem_reg. */
#define MODEM_REG_RATS 3

/* Parse "+C5GREG: <n>,<stat>", "+CEREG: ..." or "+CREG: ..." into the stat
 * the answer carries; -1 when the text is none of the three. */
int modem_parse_reg(const char *text);

/* One registration fact from the RAT reports. stats[i] is the stat RAT i
 * answered with (in the MODEM_REG_RATS order), -1 when it did not answer. A
 * RAT that reports registered outranks the rest, the first of them in order;
 * then searching, then denied; every RAT that answered saying "none" is none;
 * a stat the three codes do not name (SMS-only, emergency) is not an answer
 * for the bearer. No RAT answering is MODEM_REG_UNKNOWN: a query that failed
 * is not a registration that ended. */
int modem_reg_from_rats(const int *stats, int n);

/* Parse "+CREG: <n>,<stat>" into a modem_reg value; -1 when absent. */
int modem_parse_creg(const char *text);

/* Parse "+CSQ: <rssi>,<ber>" into rssi; -1 when absent. */
int modem_parse_csq(const char *text);

/* 1 when <ifname> carries a default route in this /proc/net/route text.
 *
 * The bearer's packet counters only mean something while the box routes
 * through it. On a wire-default box the kernel still emits a few frames on
 * the idle bearer (IPv6 ND/DAD), which move tx with no rx; the plane's delta
 * pair read that as "traffic offered, nothing back" and held a healthy bearer
 * down (measured 2026-11-25: rx=0 tx=7, while ping -I wwan0 answered 3/3).
 * So the counter facts are published only while this returns 1. */
int modem_default_route_is(const char *text, const char *ifname);

/* SIM presence from AT+CPIN?. Returns one of enum modem_sim: a ready card,
 * a positively absent card (+CME ERROR: 10 / "not inserted"), a card that is
 * present but locked by a PIN/PUK, or unknown when the answer says neither.
 * "Unknown" is not "absent": the panel must not redden on a query it could
 * not read. */
enum modem_sim {
    MODEM_SIM_UNKNOWN = -1,
    MODEM_SIM_ABSENT = 0,
    MODEM_SIM_READY = 1,
    MODEM_SIM_LOCKED = 2,
    MODEM_SIM_BUSY = 3
};

int modem_parse_cpin(const char *text);
const char *modem_sim_name(int sim);

/* 1 when AT+CGPADDR response text carries <ip> as a whole address token
 * (bounded by start/quote/comma/whitespace), 0 otherwise. */
int modem_cgpaddr_has_ip(const char *text, const char *ip);

#endif /* MODEMD_QUERY_H */
