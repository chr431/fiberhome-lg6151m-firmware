# TTL and MAC Rewrite Design
> **Retired on `main`.** The authoritative copy of this V5 document is branch `release/5.0`, path `docs/reference/ttl-mac-design.md`; see [what `docs/archive/` means](../README.md).

**Conclusion:** TTL and MAC rewriting are declarative nft model features in
alpha.7 only; no device result is claimed.

The renderer expresses TTL set/match and link-layer source/destination match
as typed plan fields. It never infers a device MAC, never stores a real MAC
address in git, and never shells out. Test fixtures use only locally
administered synthetic identifiers in a non-colon canonical form. Applying
the plan requires the nftables package and an attended device window.
