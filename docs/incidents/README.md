# Incidents

Use [the template](../templates/incident.md). Record timeline, impact, root
cause, response, prevention, and evidence pointers. Do not paste credentials,
MACs, or private network details.

**The lifecycle, from the ledger** ([charter](../charter.md) section 3.1,
added 2026-11-21, audit R4): every SEV1/SEV2 row in
`/data/v5/incidents.tsv` becomes a page here within the month, or is recorded
in the "later events" section of an existing page. SEV3 rows do not require
one. Each prevention item must land in an owner document or a check gate; an
incident whose prevention is only this page is not closed.

- [2026-11-18: the health plane read a status client as a second daemon](2026-11-18-health-process-identity.md)
  - the four SEV1 rows the ledger carried before this rule existed.
- [2026-12-02: uncommanded reboot on alpha.41 from SLUB corruption during dpmaif TX release](2026-12-02-dpmaif-tx-slub-panic.md)
  - `kmalloc-1k` / `skb->head` corruption (`usercopy_abort` + `free_large_kmalloc` in `dpmaif_relase_tx_buffer`), unrelated to the LAN TX stall.
- [2026-12-15: uncommanded reboot on V6 Slot B from SLUB folio-theft panic](2026-12-15-v6-slub-folio-theft-panic.md)
  - Crash #5 of the same `folio_put()` SLUB folio-theft lineage (`kmalloc-16` / `page_pool` page conflict) plus audit confirming `mtk_soc_eth` TX patches `0016`/`0018`–`0021` remain necessary on V6.
