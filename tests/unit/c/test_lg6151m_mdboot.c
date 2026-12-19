/* Host unit tests for the CCCI bootstrap helpers. Original code, MIT. */
#define _POSIX_C_SOURCE 200809L
#include "ccb.h"
#include "mdboot.h"
#include "monitor.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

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

static void test_boot_data_defaults(void)
{
    struct mdboot_boot_data bd;
    uint32_t w[MDBOOT_BOOT_DATA_WORDS];
    size_t i;
    int all_zero = 1;

    mdboot_boot_data_defaults(&bd);
    ok(bd.mdlog_mode == 0, "default mdlog mode 0");
    ok(bd.sbp_code == 0, "default sbp 0");
    ok(bd.dbg_dump == MDBOOT_DBG_DUMP_INVALID, "default dump flag invalid");
    ok(bd.boot_mode == 0, "default boot mode 0");

    mdboot_pack_boot_data(&bd, w);
    ok(w[MDBOOT_W_MDLOG_MODE] == 0, "word0 mdlog");
    ok(w[MDBOOT_W_SBP_CODE] == 0, "word1 sbp");
    ok(w[MDBOOT_W_DUMP_FLAG] == 0xFFFFFFFFu, "word2 dump flag");
    ok(w[MDBOOT_W_BOOT_MODE] == 0, "word3 boot mode");
    for (i = 4; i < MDBOOT_BOOT_DATA_WORDS; i++)
        if (w[i] != 0)
            all_zero = 0;
    ok(all_zero, "words 4..15 are zero");
}

static void test_boot_data_override(void)
{
    struct mdboot_boot_data bd;
    uint32_t w[MDBOOT_BOOT_DATA_WORDS];

    bd.mdlog_mode = 1;
    bd.sbp_code = 2;
    bd.dbg_dump = 3;
    bd.boot_mode = 4;
    mdboot_pack_boot_data(&bd, w);
    ok(w[0] == 1 && w[1] == 2 && w[2] == 3 && w[3] == 4, "overrides land in 0..3");

    /* A null input still yields a defined, zeroed array. */
    mdboot_pack_boot_data(NULL, w);
    ok(w[0] == 0 && w[3] == 0 && w[15] == 0, "null input zeroes the array");
    mdboot_pack_boot_data(&bd, NULL); /* must not crash */
}

static void test_md_state(void)
{
    const char *live = "md1:4 | md2:n/a | md3:n/a | md4:n/a | md5:n/a\n";
    const char *exc = "md1:5 | md2:n/a | md3:n/a | md4:n/a | md5:n/a";
    const char *zero = "md1:0";

    ok(mdboot_parse_md_state(live, 1) == 4, "live line md1=4");
    ok(mdboot_parse_md_state(live, 2) == -1, "md2 is n/a");
    ok(mdboot_parse_md_state(exc, 1) == 5, "exception state 5");
    ok(mdboot_parse_md_state(zero, 1) == 0, "state 0");
    ok(mdboot_parse_md_state("md1: 3", 1) == 3, "space after the colon");
    ok(mdboot_parse_md_state("md11:2 | md1:4", 11) == 2, "two-digit index");
    ok(mdboot_parse_md_state("md11:2 | md1:4", 1) == 4, "md1 is not md11");
    ok(mdboot_parse_md_state("md1:4", 0) == -1, "index 0 is invalid");
    ok(mdboot_parse_md_state("", 1) == -1, "empty line");
    ok(mdboot_parse_md_state(NULL, 1) == -1, "null line");
    ok(mdboot_parse_md_state("md1:4x", 1) == 4, "trailing junk after digits");
}

static void test_marker(void)
{
    static const unsigned char one[] = { 0x31 };
    static const unsigned char one_nl[] = { 0x31, 0x0a };
    static const unsigned char zero_b[] = { 0x30 };
    static const unsigned char other[] = { 0x32 };
    static const unsigned char two[] = { 0x31, 0x31 };

    ok(mdboot_parse_nvram_marker(one, sizeof one) == 1, "marker '1'");
    ok(mdboot_parse_nvram_marker(one_nl, sizeof one_nl) == 1, "marker '1\\n'");
    ok(mdboot_parse_nvram_marker(two, sizeof two) == 1, "marker '11' reads first byte");
    ok(mdboot_parse_nvram_marker(zero_b, sizeof zero_b) == 0, "marker '0' is refused");
    ok(mdboot_parse_nvram_marker(other, sizeof other) == -1, "marker '2' is unknown");
    ok(mdboot_parse_nvram_marker(one, 0) == -1, "empty marker is unknown");
    ok(mdboot_parse_nvram_marker(NULL, 1) == -1, "null marker");
}

static void test_state_name(void)
{
    ok(!strcmp(mdboot_state_name(4), "4"), "name 4");
    ok(!strcmp(mdboot_state_name(-1), "unknown"), "name -1");
    ok(!strcmp(mdboot_state_name(9), "unknown"), "name 9");
}


static void test_ccb_slot_layout(void)
{
    /* byte-faithful to libccci cci_ccb_ctrl_put: 64 bytes, all zero except
     * the sizes and the 0xEEFF0011 end guards (2026-11-13 disassembly). */
    struct ccb_config cfg;
    unsigned char slot[CCB_SLOT_BYTES];
    unsigned i;

    memset(&cfg, 0, sizeof cfg);
    cfg.user_id = 7;
    cfg.dl_page_size = 0x1000;
    cfg.ul_page_size = 0x2000;
    cfg.dl_buff_size = 0x30000;
    cfg.ul_buff_size = 0x40000;

    ok(sizeof cfg == 24, "ccb_config is 24 bytes");
    ok(sizeof(struct ccb_ctrl_info) == 16, "ccb_ctrl_info is 16 bytes");

    memset(slot, 0xAA, sizeof slot);
    ccb_fill_slot(slot, &cfg);
    for (i = 0; i < sizeof slot; i++) {
        int used = (i >= 20 && i <= 31) || (i >= 52 && i <= 63);
        if (!used && slot[i] != 0) {
            ok(0, "ccb slot byte outside fields is zero");
            return;
        }
    }
    ok(1, "ccb slot bytes outside fields are zero");
    ok(slot[20] == 0x00 && slot[21] == 0x10 && slot[22] == 0 && slot[23] == 0,
       "dl_page_size at +20");
    ok(slot[24] == 0x00 && slot[25] == 0x00 && slot[26] == 0x03 && slot[27] == 0,
       "dl_buff_size at +24");
    ok(slot[28] == 0x11 && slot[29] == 0x00 && slot[30] == 0xFF && slot[31] == 0xEE,
       "dl guard magic at +28");
    ok(slot[52] == 0x00 && slot[53] == 0x20 && slot[54] == 0 && slot[55] == 0,
       "ul_page_size at +52");
    ok(slot[56] == 0x00 && slot[57] == 0x00 && slot[58] == 0x04 && slot[59] == 0,
       "ul_buff_size at +56");
    ok(slot[60] == 0x11 && slot[61] == 0x00 && slot[62] == 0xFF && slot[63] == 0xEE,
       "ul guard magic at +60");
}

static void test_ccb_write_user_slots(void)
{
    struct ccb_config cfgs[3];
    unsigned char map[4 * CCB_SLOT_BYTES];
    uint32_t *w;
    size_t n;

    memset(cfgs, 0, sizeof cfgs);
    cfgs[0].user_id = 1;
    cfgs[0].dl_page_size = 0x11;
    cfgs[1].user_id = 0; /* not user 2: must be skipped */
    cfgs[2].user_id = 2;
    cfgs[2].ul_buff_size = 0x22;

    memset(map, 0x5A, sizeof map);
    n = ccb_write_user_slots(map, 1, cfgs, 3, 2);
    ok(n == 1, "one slot written for the user");
    w = (uint32_t *)(map + 1 * CCB_SLOT_BYTES);
    ok(w[5] == 0, "skipped user dl_page zero");
    ok(map[0] == 0x5A, "before ctrl_offset untouched");
    w = (uint32_t *)(map + 1 * CCB_SLOT_BYTES); /* first slot of the user */
    ok(w[14] == 0x22, "matching slot ul_buff_size written");
    ok(w[15] == CCB_GUARD_MAGIC, "matching slot ul guard written");
    ok(map[2 * CCB_SLOT_BYTES + 1] == 0x5A, "after last slot untouched");
}

/* ---- monitor event contract (vendor cci_mdinit dispatch) ---- */

static void mkmsg(struct ccci_msg *m, uint32_t id)
{
    m->data[0] = 0xFFFFFFFFu;
    m->data[1] = id;
    m->channel = 0xF0000000u;
    m->reserved = 0;
}

static void test_monitor_decode(void)
{
    struct ccci_msg m;

    mkmsg(&m, 0xFAF50001u);
    ok(monitor_decode(&m) == MON_FORCE_STOP, "msg 1 force stop");
    mkmsg(&m, 0xFAF50002u);
    ok(monitor_decode(&m) == MON_FLIGHT_STOP, "msg 2 flight stop");
    mkmsg(&m, 0xFAF50003u);
    ok(monitor_decode(&m) == MON_FORCE_START, "msg 3 force start");
    mkmsg(&m, 0xFAF50004u);
    ok(monitor_decode(&m) == MON_FLIGHT_START, "msg 4 flight start");
    mkmsg(&m, 0xFAF50005u);
    ok(monitor_decode(&m) == MON_RESET_REQUEST, "msg 5 reset");
    mkmsg(&m, 0xFAF50006u);
    ok(monitor_decode(&m) == MON_EXCEPTION, "msg 6 exception");
    mkmsg(&m, 0xFAF50007u);
    ok(monitor_decode(&m) == MON_BATTERY, "msg 7 battery");
    mkmsg(&m, 0xFAF50008u);
    ok(monitor_decode(&m) == MON_STORE_MD_TYPE, "msg 8 store type");
    mkmsg(&m, 0xFAF5000Au);
    ok(monitor_decode(&m) == MON_RANDOM_PATTERN, "msg a pattern");
    /* The vendor logs "Invalid message" for CFG_UPDATE (9) and anything else. */
    mkmsg(&m, 0xFAF50009u);
    ok(monitor_decode(&m) == MON_INVALID_MSG, "msg 9 invalid");
    mkmsg(&m, 0xFAF5000Bu);
    ok(monitor_decode(&m) == MON_INVALID_MSG, "msg b invalid");
    mkmsg(&m, 0x12345678u);
    ok(monitor_decode(&m) == MON_INVALID_MSG, "unknown id invalid");
    /* Wrong magic or wrong channel: the vendor prints "Invalid pattern". */
    mkmsg(&m, 0xFAF50006u);
    m.data[0] = 0xFAF5u;
    ok(monitor_decode(&m) == MON_IGNORED, "wrong magic ignored");
    mkmsg(&m, 0xFAF50006u);
    m.channel = 0x1u;
    ok(monitor_decode(&m) == MON_IGNORED, "wrong channel ignored");
    ok(monitor_decode(NULL) == MON_IGNORED, "null ignored");
}

static void test_monitor_pattern(void)
{
    /* Hand-derived from the vendor sequence (annot 004018cc..00401a40):
     * rev16-halfwords both ids, swap(a1.b1,b.b0) and (a1.b2,b.b3), xor.
     * 0x11223344 -> 0x22114433 (bytes 33 44 11 22),
     * 0x55667788 -> 0x66558877 (bytes 77 88 55 66),
     * swaps: a bytes 33 77 66 22 (0x22667733), b bytes 44 88 55 11 (0x11558844),
     * xor = 0x3333FF77. */
    ok(monitor_simlock_pattern(0x11223344u, 0x55667788u) == 0x3333FF77u,
       "pattern vector 1");
    /* Identity inputs: a==b after the same transform and symmetric swaps ->
     * swaps are between the two words, so xor cancels to 0 only when the
     * swapped bytes match pairwise; pick inputs where they do not. */
    ok(monitor_simlock_pattern(0, 0) == 0, "pattern zero ids");
    ok(monitor_simlock_pattern(0xFFFFFFFFu, 0xFFFFFFFFu) == 0,
       "pattern equal ids cancel");
}

static void test_monitor_persist_md_type(void)
{
    char path[] = "/tmp/v5-mdboot-mdtype-XXXXXX";
    char buf[32];
    FILE *f;
    int mk;

    mk = mkstemp(path);
    ok(mk >= 0, "mkstemp md_type");
    if (mk < 0)
        return;
    close(mk);
    ok(monitor_persist_md_type(path, 42u) == 0, "md_type written");
    f = fopen(path, "r");
    ok(f != NULL, "md_type file readable");
    if (f) {
        ok(fgets(buf, sizeof(buf), f) != NULL && atoi(buf) == 42,
           "md_type content 42");
        fclose(f);
    }
    ok(monitor_persist_md_type(path, 42u) == 1, "md_type unchanged detected");
    ok(monitor_persist_md_type(path, 7u) == 0, "md_type rewritten");
    remove(path);
}

static void test_monitor_ensure_fsd_scan(void)
{
    char root[] = "/tmp/v5-mdboot-proc-XXXXXX";
    char pidpath[192];
    char cmdfile[224];
    int mk, fd;

    mk = mkstemp(root);
    ok(mk >= 0, "mkstemp proc root");
    if (mk < 0)
        return;
    close(mk);
    remove(root);
    ok(mkdir(root, 0700) == 0, "mkdir proc root");
    snprintf(pidpath, sizeof(pidpath), "%s/123", root);
    ok(mkdir(pidpath, 0700) == 0, "mkdir fake pid dir");

    snprintf(cmdfile, sizeof(cmdfile), "%s/cmdline", pidpath);
    fd = open(cmdfile, O_WRONLY | O_CREAT, 0644);
    ok(fd >= 0, "create cmdline");
    if (fd >= 0) {
        ssize_t n = write(fd, "/data/v5/modem/ccci_fsd", 24);
        (void)n;
        close(fd);
    }
    ok(monitor_ensure_fsd(root, NULL) == 1, "full-path argv0 found");
    fd = open(cmdfile, O_WRONLY | O_TRUNC);
    if (fd >= 0) {
        ssize_t n = write(fd, "ccci_fsd", 8);
        (void)n;
        close(fd);
    }
    ok(monitor_ensure_fsd(root, NULL) == 1, "basename argv0 found");
    /* substring lookalikes must NOT match (judgment discipline) */
    fd = open(cmdfile, O_WRONLY | O_TRUNC);
    if (fd >= 0) {
        ssize_t n = write(fd, "/usr/sbin/my_ccci_fsd_x", 24);
        (void)n;
        close(fd);
    }
    ok(monitor_ensure_fsd(root, NULL) == -1, "substring lookalike not found");
    snprintf(cmdfile, sizeof(cmdfile), "%s/cmdline", pidpath);
    remove(cmdfile);
    rmdir(pidpath);
    rmdir(root);
}

int main(void)
{
    test_boot_data_defaults();
    test_boot_data_override();
    test_md_state();
    test_marker();
    test_state_name();
    test_ccb_slot_layout();
    test_ccb_write_user_slots();
    test_monitor_decode();
    test_monitor_pattern();
    test_monitor_persist_md_type();
    test_monitor_ensure_fsd_scan();
    if (failures) {
        printf("%d/%d checks failed\n", failures, checks);
        return 1;
    }
    printf("test_lg6151m_mdboot: %d checks passed\n", checks);
    return 0;
}
