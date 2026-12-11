# P5 Read-only Modem API
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/reference/modem-api.md`; see [what `docs/archive/` means](../README.md).

**Conclusion:** alpha.7 exposes only source-controlled read-only query
utilities; it does not start md1 or issue a data call.

| API | meaning |
|---|---|
| `--ports` | enumerate CCCI/MIPC port facts |
| `--query band` | decode a captured band TLV |
| `--query cells` | decode a captured cell TLV |
| `--query registration` / `signal` | decode captured AT-style facts |
| future cellular GUI | reads state only; no write API |

Identity strings (IMSI/ICCID/APN/MSISDN) are redacted before logs or state
publication. Unknown or truncated MIPC frames fail closed. See ADR-0009 for
the stop/B2 decision.
