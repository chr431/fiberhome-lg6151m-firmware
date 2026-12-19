/* modemdoc - the cellular control document (lg6151m.modem.v1) and its vocabulary.
 *
 * Pure logic: parsing, validation and the wire encodings the AT/MIPC layer
 * sends. No I/O, so the host tests exercise the same decisions the daemon
 * makes (ADR-0032; docs/archive/reference/cellular-control.md owns the contract).
 *
 * The document is one JSON object. Every field is optional; an absent one
 * means "leave it as the modem has it":
 *
 *   {
 *     "network_mode": "auto" | "5g_only" | "4g_only",
 *     "nr_mode": "sa_nsa" | "sa" | "nsa",
 *     "band_lock": {"enabled": true, "lte": "1,3", "nr": "41,79"},
 *     "cell_lock": {"enabled": true,
 *                   "cells": [{"rat": "nr", "arfcn": 533070, "pci": 838}]}
 *   }
 *
 * Band and cell lock are mutually exclusive: the vendor enforces it and the
 * modem behaves as if the last writer won, so this module refuses a document
 * that asks for both (V4 made the same call, api_cell.sh).
 *
 * Original code, MIT.
 */
#ifndef MODEMDOC_H
#define MODEMDOC_H

#include <stddef.h>
#include <stdint.h>

#define MODEM_DOC_CELLS_MAX 8
#define MODEM_DOC_BANDS_MAX 128
#define MODEM_DOC_ERRLEN 160

enum modem_net_mode {
    MODEM_NET_AUTO = 0,   /* 5G preferred: AT+ERAT=19 (the shipped default) */
    MODEM_NET_5G_ONLY,    /* AT+ERAT=15 */
    MODEM_NET_4G_ONLY     /* AT+ERAT=3  */
};

enum modem_nr_mode {
    MODEM_NR_SA_NSA = 0,  /* MIPC 0x042d value 7 */
    MODEM_NR_SA,          /* value 3 */
    MODEM_NR_NSA          /* value 5 */
};

struct modem_doc_cell {
    int rat;              /* 7 = LTE, 11 = NR (3GPP TS 27.007 AcT) */
    unsigned arfcn;
    unsigned pci;
};

struct modem_doc {
    int have_net_mode;
    enum modem_net_mode net_mode;
    int have_nr_mode;
    enum modem_nr_mode nr_mode;
    int have_band_lock;            /* the document contained band_lock */
    int have_cell_lock;            /* the document contained cell_lock */
    int band_enabled;
    char lte[MODEM_DOC_BANDS_MAX];   /* "1,3" ; empty = every band */
    char nr[MODEM_DOC_BANDS_MAX];
    int cell_enabled;
    struct modem_doc_cell cells[MODEM_DOC_CELLS_MAX];
    int ncells;
    char err[MODEM_DOC_ERRLEN];
};

void modem_doc_defaults(struct modem_doc *d);

/* Parse and validate one document. 0 ok; -1 refused with d->err set. */
int modem_doc_parse(const char *text, struct modem_doc *d);

/* The wire values, one fact each. */
int modem_doc_erat(const struct modem_doc *d);      /* 19 / 15 / 3 */
int modem_doc_endc(const struct modem_doc *d);      /* 7 / 3 / 5 */

/* The 184-byte set_band_mode payload (MIPC 0x0433: TLV 0x0101 UMTS 4 B,
 * 0x0102 LTE 32 B, 0x0103 NR 128 B, 8-byte aligned). Returns the length or -1. */
int modem_doc_band_payload(const struct modem_doc *d, uint8_t *buf, size_t bufsz);

/* "<name>" for the view and the log. */
const char *modem_net_mode_name(enum modem_net_mode m);
const char *modem_nr_mode_name(enum modem_nr_mode m);

#endif
