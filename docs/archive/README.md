# What `docs/archive/` means

A document here is **retired on `main`**: a historical record that no longer
describes what `main` builds. Its content is pinned by a gate, and that gate's
own document - not this page - owns how the pinning works.

For a retired V5 document the authoritative copy is branch `release/5.0`, at
the path named in the first line under its title. Read it there; the copy here
is what `main` used to carry.

A document that an active gate, test or tool on `main` still reads is not
retired yet, however V5-specific it looks: it stays in place until the change
that retires its consumer. `docindex.py` keeps retired pages out of the
catalog, and `checklist.py` refuses one as capability evidence.
