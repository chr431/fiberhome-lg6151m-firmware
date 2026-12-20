/* modemdoc - parsing and wire encodings for the cellular document. MIT. */
#include "modemdoc.h"

#include "mipc.h"
#include "lg_json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void modem_doc_defaults(struct modem_doc *d)
{
    if (d == NULL) {
        return;
    }
    memset(d, 0, sizeof(*d));
    d->net_mode = MODEM_NET_AUTO;
    d->nr_mode = MODEM_NR_SA_NSA;
}

const char *modem_net_mode_name(enum modem_net_mode m)
{
    switch (m) {
    case MODEM_NET_AUTO:
        return "auto";
    case MODEM_NET_5G_ONLY:
        return "5g_only";
    case MODEM_NET_4G_ONLY:
        return "4g_only";
    }
    return "?";
}

const char *modem_nr_mode_name(enum modem_nr_mode m)
{
    switch (m) {
    case MODEM_NR_SA_NSA:
        return "sa_nsa";
    case MODEM_NR_SA:
        return "sa";
    case MODEM_NR_NSA:
        return "nsa";
    }
    return "?";
}

/* Band list: "1,3,41" of numbers separated by commas or spaces. An empty or
 * "all" list means every band (the all-ones bitmap, which is how the vendor
 * unlocks). Anything else is the document's own error. */
static int bands_strict(const char *text, int maxband, char *dst, size_t dstsz, char *err,
                        size_t errsz)
{
    const char *p = text;
    size_t used = 0;

    dst[0] = '\0';
    if (text == NULL || text[0] == '\0' || strcmp(text, "all") == 0) {
        return 0;
    }
    while (*p != '\0') {
        char *end = NULL;
        long b;

        while (*p == ' ' || *p == ',' || *p == '\t') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        b = strtol(p, &end, 10);
        if (end == p) {
            snprintf(err, errsz, "band list '%s' is not a list of numbers", text);
            return -1;
        }
        if (b < 1 || b > maxband) {
            snprintf(err, errsz, "band %ld is outside 1..%d", b, maxband);
            return -1;
        }
        if (used > 0) {
            if (used + 1 >= dstsz) {
                snprintf(err, errsz, "band list is too long (max %d entries)", MODEM_DOC_BANDS_MAX);
                return -1;
            }
            dst[used++] = ',';
        }
        {
            int n = snprintf(dst + used, dstsz - used, "%ld", b);
            if (n < 0 || (size_t)n >= dstsz - used) {
                snprintf(err, errsz, "band list is too long (max %d entries)", MODEM_DOC_BANDS_MAX);
                return -1;
            }
            used += (size_t)n;
        }
        p = end;
    }
    return 0;
}

static int cell_rat(const char *s)
{
    if (s == NULL) {
        return 11;
    }
    if (strcmp(s, "nr") == 0 || strcmp(s, "5g") == 0) {
        return 11;
    }
    if (strcmp(s, "lte") == 0 || strcmp(s, "4g") == 0) {
        return 7;
    }
    return -1;
}

int modem_doc_parse(const char *text, struct modem_doc *d)
{
    struct lg_json *root;
    const struct lg_json *v;
    const struct lg_json *band;
    const struct lg_json *cell;
    const char *s;
    char jerr[96];

    modem_doc_defaults(d);
    if (text == NULL) {
        snprintf(d->err, sizeof(d->err), "the document is empty");
        return -1;
    }
    root = lg_json_parse(text, jerr, sizeof(jerr));
    if (root == NULL) {
        snprintf(d->err, sizeof(d->err), "the document does not parse: %s", jerr);
        return -1;
    }
    if (root->type != LG_JSON_OBJ) {
        snprintf(d->err, sizeof(d->err), "the document must be an object");
        lg_json_free(root);
        return -1;
    }

    s = lg_json_get_str(root, "network_mode", NULL);
    if (s != NULL) {
        if (strcmp(s, "auto") == 0) {
            d->net_mode = MODEM_NET_AUTO;
        } else if (strcmp(s, "5g_only") == 0) {
            d->net_mode = MODEM_NET_5G_ONLY;
        } else if (strcmp(s, "4g_only") == 0) {
            d->net_mode = MODEM_NET_4G_ONLY;
        } else {
            snprintf(d->err, sizeof(d->err), "network_mode '%s' is not auto|5g_only|4g_only", s);
            lg_json_free(root);
            return -1;
        }
        d->have_net_mode = 1;
    }

    s = lg_json_get_str(root, "nr_mode", NULL);
    if (s != NULL) {
        if (strcmp(s, "sa_nsa") == 0) {
            d->nr_mode = MODEM_NR_SA_NSA;
        } else if (strcmp(s, "sa") == 0) {
            d->nr_mode = MODEM_NR_SA;
        } else if (strcmp(s, "nsa") == 0) {
            d->nr_mode = MODEM_NR_NSA;
        } else {
            snprintf(d->err, sizeof(d->err), "nr_mode '%s' is not sa_nsa|sa|nsa", s);
            lg_json_free(root);
            return -1;
        }
        d->have_nr_mode = 1;
    }

    band = lg_json_obj_get(root, "band_lock");
    if (band != NULL && band->type == LG_JSON_OBJ) {
        d->have_band_lock = 1;
        d->band_enabled = lg_json_get_bool(band, "enabled", 0);
        s = lg_json_get_str(band, "lte", "");
        if (bands_strict(s, 64, d->lte, sizeof(d->lte), d->err, sizeof(d->err)) != 0) {
            lg_json_free(root);
            return -1;
        }
        s = lg_json_get_str(band, "nr", "");
        if (bands_strict(s, 96, d->nr, sizeof(d->nr), d->err, sizeof(d->err)) != 0) {
            lg_json_free(root);
            return -1;
        }
        if (d->band_enabled && d->lte[0] == '\0' && d->nr[0] == '\0') {
            snprintf(d->err, sizeof(d->err),
                     "band_lock.enabled needs at least one band in lte or nr");
            lg_json_free(root);
            return -1;
        }
    }

    cell = lg_json_obj_get(root, "cell_lock");
    if (cell != NULL && cell->type == LG_JSON_OBJ) {
        d->have_cell_lock = 1;
        d->cell_enabled = lg_json_get_bool(cell, "enabled", 0);
        v = lg_json_obj_get(cell, "cells");
        if (v != NULL) {
            if (v->type != LG_JSON_ARR) {
                snprintf(d->err, sizeof(d->err), "cell_lock.cells must be an array");
                lg_json_free(root);
                return -1;
            }
            for (size_t i = 0; i < v->count; i++) {
                const struct lg_json *e = v->values[i];
                int rat;
                long long arfcn, pci;

                if (d->ncells >= MODEM_DOC_CELLS_MAX) {
                    snprintf(d->err, sizeof(d->err), "at most %d locked cells",
                             MODEM_DOC_CELLS_MAX);
                    lg_json_free(root);
                    return -1;
                }
                if (e->type != LG_JSON_OBJ) {
                    snprintf(d->err, sizeof(d->err), "each locked cell must be an object");
                    lg_json_free(root);
                    return -1;
                }
                rat = cell_rat(lg_json_get_str(e, "rat", "nr"));
                if (rat < 0) {
                    snprintf(d->err, sizeof(d->err), "rat must be nr|lte");
                    lg_json_free(root);
                    return -1;
                }
                arfcn = lg_json_get_int(e, "arfcn", -1);
                pci = lg_json_get_int(e, "pci", -1);
                /* The AT test surface says ARFCN 0..2279165 and PCI 0..1007;
                 * the page sends what an operator read off a scan, so a value
                 * outside the modem's own range is refused here, not by the
                 * modem's ERROR. */
                if (arfcn < 0 || arfcn > 2279165) {
                    snprintf(d->err, sizeof(d->err), "cell arfcn must be 0..2279165");
                    lg_json_free(root);
                    return -1;
                }
                if (pci < 0 || pci > 1007) {
                    snprintf(d->err, sizeof(d->err), "cell pci must be 0..1007");
                    lg_json_free(root);
                    return -1;
                }
                d->cells[d->ncells].rat = rat;
                d->cells[d->ncells].arfcn = (unsigned)arfcn;
                d->cells[d->ncells].pci = (unsigned)pci;
                d->ncells++;
            }
        }
        if (d->cell_enabled && d->ncells == 0) {
            snprintf(d->err, sizeof(d->err), "cell_lock.enabled needs at least one cell");
            lg_json_free(root);
            return -1;
        }
    }

    lg_json_free(root);
    /* The vendor's own constraint: a band lock and a cell lock cannot both be
     * in force, and the modem keeps whichever was written last. */
    if (d->band_enabled && d->cell_enabled) {
        snprintf(d->err, sizeof(d->err),
                 "band_lock and cell_lock are mutually exclusive (the modem keeps the last one)");
        return -1;
    }
    return 0;
}

int modem_doc_erat(const struct modem_doc *d)
{
    switch (d->net_mode) {
    case MODEM_NET_5G_ONLY:
        return 15;
    case MODEM_NET_4G_ONLY:
        return 3;
    case MODEM_NET_AUTO:
    default:
        return 19;
    }
}

int modem_doc_endc(const struct modem_doc *d)
{
    switch (d->nr_mode) {
    case MODEM_NR_SA:
        return 3;
    case MODEM_NR_NSA:
        return 5;
    case MODEM_NR_SA_NSA:
    default:
        return 7;
    }
}

/* Band n is bit (n-1) of a little-endian word array: n 1..32 in word 0, 33..64
 * in word 1, and so on (the vendor's 168-byte structure; V4's measurement kept
 * NR41 at word 1 bit 8 and NR79 at word 2 bit 14). */
static void band_bits(const char *list, uint32_t *words, int nwords)
{
    const char *p = list;

    for (int i = 0; i < nwords; i++) {
        words[i] = 0;
    }
    if (list[0] == '\0') {
        for (int i = 0; i < nwords; i++) {
            words[i] = 0xffffffffu;
        }
        return;
    }
    while (*p != '\0') {
        char *end = NULL;
        long b = strtol(p, &end, 10);

        if (end == p) {
            break;
        }
        if (b >= 1) {
            int idx = (int)((b - 1) / 32);
            int bit = (int)((b - 1) % 32);
            if (idx < nwords) {
                words[idx] |= 1u << bit;
            }
        }
        p = end;
        while (*p == ',') {
            p++;
        }
    }
}

int modem_doc_band_payload(const struct modem_doc *d, uint8_t *buf, size_t bufsz)
{
    uint32_t umts[1], lte[8], nr[32];
    uint8_t val[4 + 32 + 128];
    size_t off = 0;

    band_bits("", umts, 1);          /* UMTS: every band, unused on this modem */
    band_bits(d->lte, lte, 8);
    band_bits(d->nr, nr, 32);
    memcpy(val, umts, 4);
    for (int i = 0; i < 8; i++) {
        uint32_t w = lte[i];
        memcpy(val + 4 + i * 4, &w, 4);
    }
    for (int i = 0; i < 32; i++) {
        uint32_t w = nr[i];
        memcpy(val + 36 + i * 4, &w, 4);
    }
    if (mipc_tlv_put(buf, bufsz, off, 0x0101, val, 4, &off) != 0 ||
        mipc_tlv_put(buf, bufsz, off, 0x0102, val + 4, 32, &off) != 0 ||
        mipc_tlv_put(buf, bufsz, off, 0x0103, val + 36, 128, &off) != 0) {
        return -1;
    }
    return (int)off;
}
