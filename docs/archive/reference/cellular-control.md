# Cellular control: the document, the four writes, and what proves them
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/reference/cellular-control.md`; see [what `docs/archive/` means](../README.md).

The decision is [ADR-0032](../adr/0032-egress-cellular-and-radio-control.md);
this page is the contract an operator and the page both read. The modem's
read-only facts are [modem-api.md](modem-api.md)'s; the health rows are
[v5health](health-plane.md)'s.

## 1. The document

`/data/v5/etc/modem.json`, `v5.modem.v1`, 0600, owned by
[v5modemd](../../../src/lg6151m-modemd/lg6151m-modemd.c):

```json
{
  "network_mode": "auto" | "5g_only" | "4g_only",
  "nr_mode": "sa_nsa" | "sa" | "nsa",
  "band_lock": {"enabled": true, "lte": "1,3,8", "nr": "41,79"},
  "cell_lock": {"enabled": true, "cells": [{"rat": "nr", "arfcn": 533070, "pci": 838}]}
}
```

Every field is optional; an absent one means "leave the modem as it is". A
band list is comma-separated numbers, empty means every band; a cell entry is
an ARFCN and a PCI as an operator reads them off a scan.

## 2. What each field is, on the wire

| field | mechanism | read-back |
|---|---|---|
| `network_mode` | `AT+ERAT=` 19 (auto/5G preferred), 15 (5G only), 3 (4G only) | `AT+ERAT?`: `<act>,<..>,<setting>,<..>,<..>` |
| `nr_mode` | MIPC `0x042d`, TLV `0x0100` len 1: 7 both, 3 SA, 5 NSA | MIPC `0x0451`, the same TLV |
| `band_lock` | MIPC `0x0433`: TLV `0x0101` UMTS 4 B, `0x0102` LTE 32 B, `0x0103` NR 128 B, 8-byte aligned; band *n* is bit *n-1* | no getter on this modem: the proof is the result TLV (`0x0000` = 0) and the serving band (`--query band`) |
| `cell_lock` | `AT+EMMCHLCK=1,<act>,0,<arfcn>,<pci>,0` per cell, `AT+EMMCHLCK=0` to unlock; act 11 NR, 7 LTE | `AT+EMMCHLCK?` |

The values are measured, not assumed (2026-11-20, on the unit):

- `AT+ERAT=3` answered `OK`, `AT+ERAT?` then read `+ERAT: 7,0,3,0,0` - AcT 7
  (LTE) and setting 3; `AT+ERAT=15` read back `+ERAT: 11,0,15,0,0` (still NR);
  `AT+ERAT=19,0` read `+ERAT: 11,0,19,0,0` (the shipped state).
- `AT+ERAT=23` normalizes to 15 and `27` to 19; `31` answers
  `+CME ERROR: 4`. The second parameter of `AT+ERAT` is not a preference:
  `19,1` reads back as `19,0`.
- `AT+QNWPREFCFG` and the rest of the Quectel family answer
  `+CME ERROR: 4` on this modem; the band mask has no AT face at all.
- MIPC `0x042d` with value 5 (NSA) read back 5 and the modem camped LTE
  (`AT+COPS?` AcT 7 - no NR anchor on this network); value 3 read back 3 and it
  camped NR again (AcT 11).
- `AT+EMMCHLCK=1,11,0,533070,838,0` read back
  `+EMMCHLCK: 1,11,7,533070,838,0`; `AT+EMMCHLCK=0` read `+EMMCHLCK: 0`.

## 3. The controls, and their limits

- **A band lock and a cell lock are mutually exclusive.** The modem keeps the
  last one written; the vendor enforced the exclusion in its own page and V4
  did the same. A document that enables both is refused with a 400, and the
  applier clears the other lock before setting one.
- **`4g_preferred` is not offered.** There is no proven `AT+ERAT` value for
  "LTE preferred with NR allowed" (the four candidates measured either
  normalized to 15/19 or did not change the camped RAT). V4's "4G 优先" sent
  the same code as "5G 优先", so it never worked there either; V5 does not
  claim what it cannot prove. The three modes are `auto` (5G preferred, the
  shipped state), `5g_only` and `4g_only`.
- **A RAT or SA/NSA change re-attaches the modem.** `doc apply` forks
  `v5modemd reattach` (`AT+CFUN=0`, 8 s, `AT+CFUN=1`) after it has read the
  new values back, because rewriting the setting does not move a camped modem.
  The bearer is back in about half a minute and the answer says
  `"reattach": true`.
- **The document is re-applied at every modem bring-up** (`v5modem-up.sh`,
  detached after the bearer is up, because the modem keeps these settings in
  RAM and forgets them on a reset).
- **Band lock's proof stops at acceptance.** The modem has no getter for the
  mask, so the control answers "the modem accepted it" and the serving band is
  read separately. A page must not present that as "the mask is what you
  typed".

## 4. The control domain

`modem` in the [control plane](../../reference/control-plane.md): `GET` returns
`{data, defaults, live}` where `live` is `v5modemd doc show` (camped AcT,
ERAT setting, SA/NSA, cell-lock state); `POST` stages the document, has
`v5modemd doc check` judge it, installs it, runs `doc apply`, and answers
with the modem's read-back. `DELETE` removes the operator's document and
re-applies the image default (which changes nothing on the modem).
