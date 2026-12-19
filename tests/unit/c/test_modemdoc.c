/* The cellular document's decisions (ADR-0032), on the host:
 *
 *  - which AT+ERAT value each network mode means, and which MIPC 0x042d value
 *    each SA/NSA mode means (both read back from the modem on 2026-11-20);
 *  - the band bitmap: band n is bit n-1, little-endian words, LTE 8 words and
 *    NR 32, with the empty list meaning every band;
 *  - the vendor's mutual exclusion between a band lock and a cell lock;
 *  - a document that does not mean anything is refused, with a reason.
 */
#include "modemdoc.h"

#include <stdio.h>
#include <string.h>

static int checks;
static int failures;

#define CHECK(cond)                                                                 \
    do {                                                                            \
        checks++;                                                                   \
        if (!(cond)) {                                                              \
            failures++;                                                             \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                  \
        }                                                                           \
    } while (0)

static void test_modes(void)
{
    struct modem_doc d;

    CHECK(modem_doc_parse("{\"network_mode\":\"auto\",\"nr_mode\":\"sa_nsa\"}", &d) == 0);
    CHECK(modem_doc_erat(&d) == 19);   /* the shipped ERAT: 5G preferred */
    CHECK(modem_doc_endc(&d) == 7);    /* SA+NSA */
    CHECK(d.have_net_mode == 1 && d.have_nr_mode == 1);

    CHECK(modem_doc_parse("{\"network_mode\":\"5g_only\"}", &d) == 0);
    CHECK(modem_doc_erat(&d) == 15);   /* measured: AcT 11 stays NR */
    CHECK(modem_doc_parse("{\"network_mode\":\"4g_only\"}", &d) == 0);
    CHECK(modem_doc_erat(&d) == 3);    /* measured: AcT 7 = LTE */
    CHECK(modem_doc_parse("{\"nr_mode\":\"sa\"}", &d) == 0);
    CHECK(modem_doc_endc(&d) == 3);
    CHECK(modem_doc_parse("{\"nr_mode\":\"nsa\"}", &d) == 0);
    CHECK(modem_doc_endc(&d) == 5);

    /* The defaults are the box as it shipped: no lock, no mode change. */
    CHECK(modem_doc_parse("{}", &d) == 0);
    CHECK(d.have_net_mode == 0 && d.have_nr_mode == 0);
    CHECK(d.band_enabled == 0 && d.cell_enabled == 0);
    CHECK(d.have_band_lock == 0 && d.have_cell_lock == 0);
    CHECK(modem_doc_parse("{\"network_mode\":\"4g_only\"}", &d) == 0);
    CHECK(d.have_net_mode == 1 && d.have_band_lock == 0 && d.have_cell_lock == 0);

    /* Presence is distinct from enabled: an explicit unlock is an action, an
     * absent object leaves the modem's current lock alone. */
    CHECK(modem_doc_parse("{\"band_lock\":{\"enabled\":false},"
                          "\"cell_lock\":{\"enabled\":false}}", &d) == 0);
    CHECK(d.have_band_lock == 1 && d.have_cell_lock == 1);
    CHECK(d.band_enabled == 0 && d.cell_enabled == 0);

    CHECK(modem_doc_parse("{\"network_mode\":\"5g4g\"}", &d) != 0);
    CHECK(strstr(d.err, "network_mode") != NULL);
    CHECK(modem_doc_parse("{\"nr_mode\":\"sa_nsa_only\"}", &d) != 0);
    CHECK(modem_doc_parse("not json", &d) != 0);
    CHECK(modem_doc_parse("[]", &d) != 0);
}

static void test_band_payload(void)
{
    struct modem_doc d;
    unsigned char buf[256];
    int n;
    uint32_t lte[8], nr[32];

    /* Every band: all-ones in the three TLVs, 184 bytes on the wire. */
    CHECK(modem_doc_parse("{\"band_lock\":{\"enabled\":false}}", &d) == 0);
    n = modem_doc_band_payload(&d, buf, sizeof buf);
    CHECK(n == 184);
    CHECK(buf[0] == 0x01 && buf[1] == 0x01 && buf[2] == 0x04 && buf[3] == 0x00);
    CHECK(buf[4] == 0xff && buf[7] == 0xff);
    /* tag 0x0102, len 32, then 32 bytes of 0xff */
    CHECK(buf[8] == 0x02 && buf[9] == 0x01 && buf[10] == 0x20 && buf[11] == 0x00);
    CHECK(buf[12] == 0xff && buf[43] == 0xff);

    /* NR41 and NR79: word 1 bit 8 and word 2 bit 14, LTE left at every band. */
    CHECK(modem_doc_parse("{\"band_lock\":{\"enabled\":true,\"nr\":\"41,79\"}}", &d) == 0);
    n = modem_doc_band_payload(&d, buf, sizeof buf);
    CHECK(n == 184);
    CHECK(buf[3] == 0x00);
    memset(lte, 0, sizeof lte);
    memset(nr, 0, sizeof nr);
    memcpy(lte, buf + 12, 32);   /* TLV 0x0102: 8-byte header at 8, value at 12 */
    memcpy(nr, buf + 52, 128);   /* TLV 0x0103: header at 48, value at 52 */
    CHECK(lte[0] == 0xffffffffu);           /* lte list empty = every band */
    CHECK(nr[0] == 0u);
    CHECK(nr[1] == (1u << 8));              /* 41 - 1 = 40 -> word 1 bit 8 */
    CHECK(nr[2] == (1u << 14));             /* 79 - 1 = 78 -> word 2 bit 14 */

    /* A single LTE band 3: word 0 bit 2. */
    CHECK(modem_doc_parse("{\"band_lock\":{\"enabled\":true,\"lte\":\"3\"}}", &d) == 0);
    n = modem_doc_band_payload(&d, buf, sizeof buf);
    CHECK(n == 184);
    memcpy(lte, buf + 12, 32);
    CHECK(lte[0] == (1u << 2));
    memcpy(nr, buf + 52, 128);
    CHECK(nr[0] == 0xffffffffu);            /* nr list empty = every band */

    /* Out-of-range values are the document's error, not the modem's. */
    CHECK(modem_doc_parse("{\"band_lock\":{\"enabled\":true,\"nr\":\"97\"}}", &d) != 0);
    CHECK(strstr(d.err, "outside") != NULL);
    CHECK(modem_doc_parse("{\"band_lock\":{\"enabled\":true,\"lte\":\"0\"}}", &d) != 0);
    CHECK(modem_doc_parse("{\"band_lock\":{\"enabled\":true,\"lte\":\"a\"}}", &d) != 0);
    CHECK(modem_doc_parse("{\"band_lock\":{\"enabled\":true}}", &d) != 0);
    CHECK(strstr(d.err, "at least one band") != NULL);
}

static void test_cell_lock(void)
{
    struct modem_doc d;

    CHECK(modem_doc_parse("{\"cell_lock\":{\"enabled\":true,\"cells\":["
                          "{\"rat\":\"nr\",\"arfcn\":533070,\"pci\":838},"
                          "{\"rat\":\"lte\",\"arfcn\":1650,\"pci\":100}]}}",
                          &d) == 0);
    CHECK(d.cell_enabled == 1);
    CHECK(d.ncells == 2);
    CHECK(d.cells[0].rat == 11);      /* the AT AcT the write sends */
    CHECK(d.cells[0].arfcn == 533070);
    CHECK(d.cells[0].pci == 838);
    CHECK(d.cells[1].rat == 7);

    CHECK(modem_doc_parse("{\"cell_lock\":{\"enabled\":true}}", &d) != 0);
    CHECK(modem_doc_parse("{\"cell_lock\":{\"enabled\":true,\"cells\":["
                          "{\"rat\":\"nr\",\"arfcn\":1,\"pci\":1008}]}}", &d) != 0);
    CHECK(modem_doc_parse("{\"cell_lock\":{\"enabled\":true,\"cells\":["
                          "{\"rat\":\"wifi\",\"arfcn\":1,\"pci\":1}]}}", &d) != 0);
    CHECK(modem_doc_parse("{\"cell_lock\":{\"enabled\":true,\"cells\":["
                          "{\"rat\":\"nr\",\"arfcn\":-1,\"pci\":1}]}}", &d) != 0);

    /* The vendor's rule: one lock at a time. */
    CHECK(modem_doc_parse("{\"band_lock\":{\"enabled\":true,\"nr\":\"41\"},"
                          "\"cell_lock\":{\"enabled\":true,\"cells\":["
                          "{\"rat\":\"nr\",\"arfcn\":533070,\"pci\":838}]}}",
                          &d) != 0);
    CHECK(strstr(d.err, "mutually exclusive") != NULL);
}

int main(void)
{
    test_modes();
    test_band_payload();
    test_cell_lock();
    printf("test_modemdoc: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
