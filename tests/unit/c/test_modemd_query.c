/* Host unit tests for the lg6151m-modemd read-only query decoders.
 *
 * Original code, MIT. The vectors are synthetic and built to the offsets
 * documented in docs/investigations/p5-modem.md (E5), so a change in the
 * decoding constants fails here first.
 */
#include "modemd_query.h"

#include "mipc.h"

#include <stdio.h>
#include <string.h>

static int failures;
static int checks;

static void ok(int cond, const char *what)
{
    checks++;
    if (!cond) {
        failures++;
        printf("FAIL %s\n", what);
    }
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff);
    p[3] = (uint8_t)((v >> 24) & 0xff);
}

static void build_cell(uint8_t *rec, int serving, const char *plmn, uint32_t cid,
                       uint32_t ta, uint32_t pci, uint32_t arfcn, uint32_t tac,
                       int rsrp_dbm, int sinr_db, int rsrq_db, uint32_t band)
{
    memset(rec, 0, MODEM_CELL_REC);
    rec[0] = (uint8_t)(serving ? 1 : 0);
    memcpy(rec + 1, plmn, strlen(plmn) > 7 ? 7 : strlen(plmn));
    put32(rec + 8, cid);
    put32(rec + 0x0c, ta);
    put32(rec + 0x10, pci);
    put32(rec + 0x14, arfcn);
    put32(rec + 0x18, tac);
    put32(rec + 0x1c, (uint32_t)(rsrp_dbm + 156));
    put32(rec + 0x20, (uint32_t)((rsrq_db + 43) * 2));
    put32(rec + 0x24, (uint32_t)((sinr_db + 23) * 2));
    put32(rec + 0x38, band);
}

static int build_cells_payload(uint8_t *buf, size_t bufsz)
{
    uint8_t cnt[4];
    uint8_t arr[2 * MODEM_CELL_REC];
    size_t off = 0;

    build_cell(arr, 1, "460015", 0x1234, 2, 17, 504990, 0x1234, -80, 20, -10, 41);
    build_cell(arr + MODEM_CELL_REC, 0, "460000", 0x5678, 5, 99, 12345, 0x9999, -95, 8, -14, 78);
    put32(cnt, 2);
    if (mipc_tlv_put(buf, bufsz, 0, 0x010a, cnt, 4, &off) != 0) {
        return -1;
    }
    if (mipc_tlv_put(buf, bufsz, off, 0x010b, arr, sizeof arr, &off) != 0) {
        return -1;
    }
    return (int)off;
}

static void test_cells_decode(void)
{
    uint8_t payload[1024];
    struct modem_cell cells[MODEM_CELL_MAX];
    int n = build_cells_payload(payload, sizeof payload);
    int k;

    ok(n > 0, "cells payload built");
    k = modem_cells_decode(payload, (size_t)n, cells, MODEM_CELL_MAX);
    ok(k == 2, "two cell records decoded");
    if (k == 2) {
        ok(cells[0].serving == 1, "first record is the serving cell");
        ok(strcmp(cells[0].plmn, "460015") == 0, "serving plmn");
        ok(cells[0].cid == 0x1234, "serving cid");
        ok(cells[0].ta == 2, "serving timing advance");
        ok(cells[0].pci == 17, "serving pci");
        ok(cells[0].arfcn == 504990, "serving arfcn");
        ok(cells[0].tac == 0x1234, "serving tac");
        ok(cells[0].rsrp == -80, "serving rsrp offset 156");
        ok(cells[0].sinr == 20, "serving sinr halving and 23 offset");
        ok(cells[0].rsrq == -10, "serving rsrq halving and 43 offset");
        ok(cells[0].band == 41, "serving band");
        ok(cells[1].serving == 0, "second record is a neighbour");
        ok(cells[1].band == 78, "neighbour band");
        ok(cells[1].rsrp == -95, "neighbour rsrp");
    }

    /* Live AT+CESQ cross-check vector:
     * +CESQ: ...,63,69,58 => SS-RSRQ -11.5 dB, SS-RSRP -87 dBm, SS-SINR +6.0 dB.
     * Integer division truncates (63/2)-43 = -12, 69-156 = -87, (58/2)-23 = 6. */
    {
        uint8_t cesq_payload[256];
        uint8_t cnt[4];
        uint8_t rec[MODEM_CELL_REC];
        size_t off = 0;

        memset(rec, 0, sizeof rec);
        rec[0] = 1;
        put32(rec + 0x1c, 69);
        put32(rec + 0x20, 63);
        put32(rec + 0x24, 58);
        put32(rec + 0x38, 41);
        put32(cnt, 1);
        ok(mipc_tlv_put(cesq_payload, sizeof cesq_payload, 0, 0x010a, cnt, 4, &off) == 0 &&
           mipc_tlv_put(cesq_payload, sizeof cesq_payload, off, 0x010b, rec, sizeof rec, &off) == 0,
           "cesq vector built");
        k = modem_cells_decode(cesq_payload, off, cells, MODEM_CELL_MAX);
        ok(k == 1, "cesq vector decoded");
        if (k == 1) {
            ok(cells[0].rsrp == -87, "cesq vector rsrp -87");
            ok(cells[0].rsrq == -12, "cesq vector rsrq -12");
            ok(cells[0].sinr == 6, "cesq vector sinr +6");
        }
    }
}

static void test_cells_missing_array(void)
{
    uint8_t payload[64];
    size_t off = 0;
    uint8_t cnt[4] = { 1, 0, 0, 0 };
    struct modem_cell cells[MODEM_CELL_MAX];

    ok(mipc_tlv_put(payload, sizeof payload, 0, 0x010a, cnt, 4, &off) == 0, "count TLV only");
    ok(modem_cells_decode(payload, off, cells, MODEM_CELL_MAX) == -1,
       "missing array tag reports -1");
    ok(modem_cells_decode(NULL, 0, cells, MODEM_CELL_MAX) == -1, "null payload reports -1");
}

static void test_band_decode(void)
{
    uint8_t payload[128];
    uint8_t v[24];
    size_t off = 0;
    struct modem_band b;

    memset(v, 0, sizeof v);
    v[5] = 12;
    v[8] = 78;
    v[9] = 0;
    put32(v + 0x0c, 632640);
    memcpy(v + 0x10, "100M", 4);
    ok(mipc_tlv_put(payload, sizeof payload, 0, 0x0109, v, sizeof v, &off) == 0, "band TLV");
    ok(modem_band_decode(payload, off, &b) == 0, "band decode");
    ok(b.valid == 1, "band marked valid");
    ok(b.cqi == 12, "band cqi at offset 5");
    ok(b.band == 78, "band value at offsets 8..9");
    ok(b.arfcn == 632640, "band arfcn at offset 12");
    ok(strcmp(b.bw, "100M") == 0, "bandwidth text copied");
    ok(modem_band_decode(payload, 0, &b) == -1, "absent band TLV reports -1");
}

static void test_band_query(void)
{
    uint8_t q[8];

    modem_band_query(q, 1);
    ok(q[0] == 0 && q[1] == 1 && q[2] == 1 && q[3] == 0, "band query header bytes");
    ok(q[4] == 1, "band query LTE selector");
    modem_band_query(q, 2);
    ok(q[4] == 2, "band query NR selector");
}

/* The registration reports (TS 27.007), one <stat> for three RATs, and the
 * one fact made of them. Every shape below was read on the modem on
 * 2026-12-03 (+C5GREG: 0,1 with +CEREG, +CREG and +CGREG at 0,0 on an NR SA
 * bearer) or is a code the standard names. */
static void test_reg_reports(void)
{
    static const int nr[MODEM_REG_RATS] = { 1, -1, -1 };
    static const int lte[MODEM_REG_RATS] = { 0, 1, 0 };
    static const int off[MODEM_REG_RATS] = { 0, 0, 0 };
    static const int searching[MODEM_REG_RATS] = { 2, 0, -1 };
    static const int denied[MODEM_REG_RATS] = { 0, 3, -1 };
    static const int none[MODEM_REG_RATS] = { -1, -1, -1 };
    static const int roaming[MODEM_REG_RATS] = { 0, 0, 5 };
    static const int sms_only[MODEM_REG_RATS] = { 6, 0, -1 };
    int i;

    /* the parser reads each report and only its own */
    ok(modem_parse_reg("+C5GREG: 0,1") == 1, "c5greg home");
    ok(modem_parse_reg("+C5GREG: 0,5") == 5, "c5greg roaming");
    ok(modem_parse_reg("+CEREG: 0,0") == 0, "cereg none");
    ok(modem_parse_reg("+CREG: 0,2") == 2, "creg searching");
    ok(modem_parse_reg("+CREG: 2") == 2, "creg stat alone");
    ok(modem_parse_reg("\r\n+C5GREG: 0,1\r\n\r\nOK\r\n") == 1, "c5greg in a whole answer");
    ok(modem_parse_reg("AT+CSQ: 14,99") == -1, "no report in the text");
    ok(modem_parse_reg("+CGREG: 0,0") == -1, "cgreg is not one of the three");
    ok(modem_parse_reg(NULL) == -1, "reg null");

    /* one fact from the three */
    ok(modem_reg_from_rats(nr, MODEM_REG_RATS) == MODEM_REG_HOME, "nr registered");
    ok(modem_reg_from_rats(lte, MODEM_REG_RATS) == MODEM_REG_HOME, "lte registered under nr none");
    ok(modem_reg_from_rats(roaming, MODEM_REG_RATS) == MODEM_REG_ROAMING, "roaming is kept apart");
    ok(modem_reg_from_rats(off, MODEM_REG_RATS) == MODEM_REG_NONE, "every rat says none");
    ok(modem_reg_from_rats(searching, MODEM_REG_RATS) == MODEM_REG_SEARCHING, "searching outranks none");
    ok(modem_reg_from_rats(denied, MODEM_REG_RATS) == MODEM_REG_DENIED, "denied outranks none");
    ok(modem_reg_from_rats(none, MODEM_REG_RATS) == MODEM_REG_UNKNOWN, "no rat answered");
    ok(modem_reg_from_rats(sms_only, MODEM_REG_RATS) == MODEM_REG_NONE, "sms-only is no bearer");
    ok(modem_reg_from_rats(NULL, MODEM_REG_RATS) == MODEM_REG_UNKNOWN, "reg null stats");
    for (i = 0; i < MODEM_REG_RATS; i++) {
        /* the registered RAT wins wherever it sits, and the asking may stop
         * after it: the rest are "did not answer" */
        int partial[MODEM_REG_RATS] = { -1, -1, -1 };

        partial[i % MODEM_REG_RATS] = MODEM_REG_HOME;
        ok(modem_reg_from_rats(partial, MODEM_REG_RATS) == MODEM_REG_HOME, "registered anywhere");
    }
    ok(modem_reg_from_rats(nr, 0) == MODEM_REG_UNKNOWN, "no rat asked is no reading");
}

static void test_at_parsers(void)
{
    ok(modem_parse_creg("+CREG: 0,1") == 1, "creg home");
    ok(modem_parse_creg("+CREG: 0,5") == 5, "creg roaming");
    ok(modem_parse_creg("+CREG: 2") == 2, "creg searching");
    ok(modem_parse_creg("+CREG: 0,3") == 3, "creg denied");
    ok(modem_parse_creg("OK") == -1, "creg absent");
    ok(modem_parse_creg(NULL) == -1, "creg null");
    test_reg_reports();
    ok(modem_parse_csq("+CSQ: 23,99") == 23, "csq rssi");
    ok(modem_parse_csq("+CSQ: 0,99") == 0, "csq zero");
    ok(modem_parse_csq("+CSQ: ") == -1, "csq empty");
    ok(modem_parse_csq(NULL) == -1, "csq null");
    ok(modem_parse_cpin("+CPIN: READY\r\nOK\r\n") == MODEM_SIM_READY,
       "cpin ready");
    ok(modem_parse_cpin("+CME ERROR: 10\r\n") == MODEM_SIM_ABSENT,
       "cpin error 10 is absence");
    ok(modem_parse_cpin("+CME ERROR: 14\r\n") == MODEM_SIM_BUSY,
       "cpin error 14 is busy");
    ok(modem_parse_cpin("+CME ERROR: SIM busy\r\n") == MODEM_SIM_BUSY,
       "cpin text SIM busy is busy");
    ok(modem_parse_cpin("+CPIN: SIM PIN\r\n") == MODEM_SIM_LOCKED,
       "cpin pin lock");
    ok(modem_parse_cpin("+CPIN: SIM PUK\r\n") == MODEM_SIM_LOCKED,
       "cpin puk lock");
    ok(modem_parse_cpin("+CPIN: NOT READY\r\n") == MODEM_SIM_UNKNOWN,
       "cpin not ready is not a verdict");
    ok(modem_parse_cpin("OK\r\n") == MODEM_SIM_UNKNOWN, "cpin absent answer");
    ok(modem_parse_cpin(NULL) == MODEM_SIM_UNKNOWN, "cpin null");
    ok(strcmp(modem_sim_name(MODEM_SIM_ABSENT), "absent") == 0, "sim name absent");
    ok(strcmp(modem_sim_name(MODEM_SIM_READY), "ready") == 0, "sim name ready");
    ok(strcmp(modem_sim_name(MODEM_SIM_LOCKED), "locked") == 0, "sim name locked");
    ok(strcmp(modem_sim_name(MODEM_SIM_BUSY), "busy") == 0, "sim name busy");
    ok(strcmp(modem_sim_name(MODEM_SIM_UNKNOWN), "unknown") == 0, "sim name unknown");
}

static void test_neighbor_band_inference(void)
{
    uint8_t buf[1024];
    uint8_t cnt[4];
    uint8_t arr[5 * MODEM_CELL_REC];
    struct modem_cell cells[MODEM_CELL_MAX];
    char bstr[16];
    size_t off = 0;
    int k;

    build_cell(arr + 0 * MODEM_CELL_REC, 1, "46000", 1, 2, 509, 504990, 10, -84, 7, -12, 41);
    build_cell(arr + 1 * MODEM_CELL_REC, 0, "", 0, 0, 838, 504990, 0, -88, 1, -13, 0);
    build_cell(arr + 2 * MODEM_CELL_REC, 0, "", 0, 0, 99, 721824, 0, -102, 3, -13, 0);
    build_cell(arr + 3 * MODEM_CELL_REC, 0, "", 0, 0, 12, 1850, 0, -90, 5, -11, 0);
    build_cell(arr + 4 * MODEM_CELL_REC, 0, "", 0, 0, 34, 0, 0, -99, 0, -15, 0);
    put32(cnt, 5);
    ok(mipc_tlv_put(buf, sizeof buf, 0, 0x010a, cnt, 4, &off) == 0 &&
       mipc_tlv_put(buf, sizeof buf, off, 0x010b, arr, sizeof arr, &off) == 0,
       "neighbor band vector built");
    k = modem_cells_decode(buf, off, cells, MODEM_CELL_MAX);
    ok(k == 5, "five cells decoded for band inference");
    if (k == 5) {
        modem_format_cell_band(&cells[0], bstr, sizeof bstr);
        ok(strcmp(bstr, "N41") == 0, "serving cell formatted as N41");
        modem_format_cell_band(&cells[1], bstr, sizeof bstr);
        ok(strcmp(bstr, "N41") == 0, "same-ARFCN neighbor inherits N41");
        modem_format_cell_band(&cells[2], bstr, sizeof bstr);
        ok(strcmp(bstr, "N79") == 0, "721824 neighbor inferred as N79");
        modem_format_cell_band(&cells[3], bstr, sizeof bstr);
        ok(strcmp(bstr, "B3") == 0, "1850 LTE neighbor inferred as B3");
        modem_format_cell_band(&cells[4], bstr, sizeof bstr);
        ok(strcmp(bstr, "-") == 0, "unknown arfcn formats as -");
    }
}


/* /proc/net/route: a real table, an idle bearer, a look-alike iface and a
 * header-only read. The rule protects the plane from reading a stray IPv6
 * frame on an unused bearer as a down path (2026-11-25), and since the 24 h
 * soak it asks whether the kernel would *pick* the bearer, not whether a
 * route exists on it: that soak filed 19 false downs against an idle standby
 * that did carry a default, at metric 1000 beside the wire's 100
 * (docs/investigations/soak24-alpha38.md). */
static void test_default_route(void)
{
#define ROUTE_HEADER \
    "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\tMTU\tWindow\tIRTT\n"
    /* the wire's default at metric 100; the bearer holds only its connected
     * route, which also keeps a stray IPv6 frame off the plane's counters */
    static const char table[] = ROUTE_HEADER
        "eth1\t00000000\t6E28A87E\t0003\t0\t0\t100\t00000000\t0\t0\t0\n"
        "wwan0\t1017B30A\t00000000\t0001\t0\t0\t0\t00FFFFFF\t0\t0\t0\n";
    /* an iface name is a field, not a prefix */
    static const char lookalike[] = ROUTE_HEADER
        "wwan0\t1017B30A\t00000000\t0001\t0\t0\t0\t00FFFFFF\t0\t0\t0\n"
        "wwan01\t00000000\t00000000\t0001\t0\t0\t0\t00000000\t0\t0\t0\n";
    /* ethernet_preferred's steady state on the soak box: the bearer's
     * default stands by at 1000 and `ip route get` answers eth1 */
    static const char standby[] = ROUTE_HEADER
        "wwan0\t1017B30A\t00000000\t0001\t0\t0\t0\t00FFFFFF\t0\t0\t0\n"
        "eth1\t00000000\t6E28A87E\t0003\t0\t0\t100\t00000000\t0\t0\t0\n"
        "wwan0\t00000000\tFAE3E30A\t0007\t0\t0\t1000\t00000000\t0\t0\t0\n";
    /* the split's equal pair: the kernel balances, so both carry */
    static const char balanced[] = ROUTE_HEADER
        "eth1\t00000000\t6E28A87E\t0003\t0\t0\t100\t00000000\t0\t0\t0\n"
        "wwan0\t00000000\tFAE3E30A\t0007\t0\t0\t100\t00000000\t0\t0\t0\n";
    /* a tunnel's /1 is not a default route, whatever its Destination says */
    static const char half[] = ROUTE_HEADER
        "tun0\t00000000\t00000000\t0001\t0\t0\t5\t80000000\t0\t0\t0\n"
        "eth1\t00000000\t6E28A87E\t0003\t0\t0\t100\t00000000\t0\t0\t0\n";
    static const char bearer_default[] = ROUTE_HEADER
        "eth1\t1017B30A\t00000000\t0001\t0\t0\t0\t00FFFFFF\t0\t0\t0\n"
        "wwan0\t00000000\t00000000\t0001\t0\t0\t0\t00000000\t0\t0\t0\n";
    static const char header_only[] = ROUTE_HEADER;

    ok(modem_default_route_is(table, "wwan0") == 0,
       "a wire default leaves the bearer out");
    ok(modem_default_route_is(table, "eth1") == 1,
       "the wire carries the default");
    ok(modem_default_route_is(lookalike, "wwan01") == 1,
       "an iface name is a field, not a prefix");
    ok(modem_default_route_is(lookalike, "wwan0") == 0,
       "the look-alike's default is not the bearer's");
    ok(modem_default_route_is(standby, "wwan0") == 0,
       "a standby route beside a lower metric is not the path");
    ok(modem_default_route_is(standby, "eth1") == 1,
       "the wire is the path beside the standby");
    ok(modem_default_route_is(balanced, "wwan0") == 1 &&
       modem_default_route_is(balanced, "eth1") == 1,
       "an equal metric is a share of the path");
    ok(modem_default_route_is(half, "eth1") == 1,
       "a /1 route does not outrank a default");
    ok(modem_default_route_is(bearer_default, "wwan0") == 1,
       "the bearer carries the default after a failover");
    ok(modem_default_route_is(header_only, "eth1") == 0, "header only is no route");
    ok(modem_default_route_is("", "eth1") == 0, "empty text is no route");
    ok(modem_default_route_is(table, "") == 0, "empty iface is no route");
    ok(modem_default_route_is(NULL, "eth1") == 0, "null text is no route");
#undef ROUTE_HEADER
}

static void test_cgpaddr_has_ip(void)
{
    static const char v4[] = "+CGPADDR: 2,\"10.5.92.89\",\"\"\r\nOK\r\n";
    static const char v6[] = "+CGPADDR: 1,\"0.0.0.0.0.0.0.0.24.241.158.126.6.235.10.183\",\"\"\r\nOK\r\n";

    ok(modem_cgpaddr_has_ip(v4, "10.5.92.89") == 1, "cgpaddr exact v4 match");
    ok(modem_cgpaddr_has_ip(v4, "10.5.92.8") == 0, "cgpaddr prefix does not match");
    ok(modem_cgpaddr_has_ip(v4, "0.5.92.89") == 0, "cgpaddr suffix does not match");
    ok(modem_cgpaddr_has_ip(v6, "0.0.0.0.0.0.0.0.24.241.158.126.6.235.10.183") == 1,
       "cgpaddr v6 token match");
    ok(modem_cgpaddr_has_ip("+CME ERROR: 0\r\n", "10.5.92.89") == 0, "cgpaddr cme error");
    ok(modem_cgpaddr_has_ip(NULL, "10.5.92.89") == 0, "cgpaddr null text");
    ok(modem_cgpaddr_has_ip(v4, NULL) == 0, "cgpaddr null ip");
    ok(modem_cgpaddr_has_ip(v4, "") == 0, "cgpaddr empty ip");
}

static void test_band_20_dl_ranges(void)
{
    int is_lte = -1;

    /* 3GPP TS 36.101 LTE Band 20 DL (791-821 MHz): EARFCN 6150..6449. */
    ok(modem_infer_band_from_arfcn(6150, &is_lte) == 20 && is_lte == 1,
       "LTE B20 DL lower edge EARFCN 6150");
    ok(modem_infer_band_from_arfcn(6449, &is_lte) == 20 && is_lte == 1,
       "LTE B20 DL upper edge EARFCN 6449");

    /* 3GPP TS 38.104 NR Band n20 DL (791-821 MHz): NR-ARFCN 158200..164200.
     * n28 (151600..160600) overlaps the lower slice and takes precedence;
     * 166400..172400 is UL (832-862 MHz) and is intentionally absent. */
    ok(modem_infer_band_from_arfcn(160601, &is_lte) == 20 && is_lte == 0,
       "NR n20 DL non-overlapping lower edge NR-ARFCN 160601");
    ok(modem_infer_band_from_arfcn(164200, &is_lte) == 20 && is_lte == 0,
       "NR n20 DL upper edge NR-ARFCN 164200");
    ok(modem_infer_band_from_arfcn(158200, &is_lte) == 28 && is_lte == 0,
       "NR n28 overlaps n20 lower edge 158200 and takes precedence");
    ok(modem_infer_band_from_arfcn(166400, &is_lte) == 0 && is_lte == 0,
       "NR n20 UL NR-ARFCN 166400 is not in DL table");
}

int main(void)
{
    test_cells_decode();
    test_cells_missing_array();
    test_band_decode();
    test_band_query();
    test_at_parsers();
    test_neighbor_band_inference();
    test_band_20_dl_ranges();
    test_default_route();
    test_cgpaddr_has_ip();
    printf("modemd_query host tests: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
