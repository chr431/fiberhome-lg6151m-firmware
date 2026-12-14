PYTHON ?= python3
LEAK_TERMS_FILE ?= _local/leak_terms.txt
# Optional extra terms file for local maintainer checks; generic and public
# structure rules always run in CI and clean checkouts.
LEAK_ARGS ?=
# Set to 1 by the workflow where the private terms are expected - a push, or a
# pull request from this repository. There the terms' absence is a refusal, not
# a quiet generic-pattern-only pass. A workstation leaves it unset, so a fresh
# public clone can still run `make check`.
LEAK_REQUIRE_TERMS ?=

.PHONY: check check-fast gates-loop gates-gate docindex doccheck archive_freeze refcheck v6_pin_check v6_single_source_check no_v5_identifiers v6_boundary_check v6_security_check compile linkcheck toollint repocheck keycheck keycheck-strict cvecheck cve-refresh leak checklist hygiene sbom release-check unit unit-loop contracts testlint test doctor report checklist-views drill deploy v6-prepare v6-build v6-audit

# The tiers are owned by docs/reference/test-discipline.md (ADR-0045). The
# loop gates are cheap and run on every iteration; the gate's two scans read
# the whole tree and the history, and run before a merge and in CI.
GATES_LOOP = docindex doccheck archive_freeze refcheck v6_pin_check v6_single_source_check no_v5_identifiers v6_boundary_check v6_security_check compile toollint repocheck keycheck cvecheck checklist testlint hygiene
GATES_GATE = linkcheck leak

# The gate: CI runs this, and a change is done when it is green.
check: gates-loop gates-gate unit

gates-loop: $(GATES_LOOP)

gates-gate: $(GATES_GATE)

# The loop, from any shell: lgt finds the proving venue by itself (a tree on
# a 9p mount is mirrored to a Linux filesystem first) and judges the loop
# tier against its budget. `make check-fast` is the old name of the same run.
test check-fast:
	$(PYTHON) tools/test/lgt.py loop

docindex:
	$(PYTHON) tools/check/docindex.py --check

doccheck:
	$(PYTHON) tools/check/doccheck.py

# docs/archive/ is frozen (charter 3.5): the manifest pins every file there to
# the SHA-256 of its content, and --update prints the manifest diff a pull
# request that changes the archive must carry.
archive_freeze:
	$(PYTHON) tools/check/archive_freeze.py

# A document path named outside docs/ must be a file in the tree. linkcheck
# reads Markdown links; this reads a source comment, a config note, a Python
# docstring and a Makefile echo too, so a moved document leaves no mention
# behind (charter 3.5). The two directories whose documents live on
# release/5.0 - releases/baseline/ and patches/ - are the tool's exceptions.
refcheck:
	$(PYTHON) tools/check/refcheck.py

# Audit W1: the gate judged Python artefacts while 14 of the 79 C files were
# compiled nowhere. Compiles every src/**/*.c on the host cc; the image build
# (build_services.sh, -Werror cross gcc) stays the authority for the binary.
compile:
	$(PYTHON) tools/check/compile_check.py

linkcheck:
	$(PYTHON) tools/check/linkcheck.py

toollint:
	$(PYTHON) tools/check/toollint.py --strict

repocheck:
	$(PYTHON) tools/check/repocheck.py

# ADR-0037: the baked public keys parse, no private key material is tracked,
# and the custody page still names every asset. With _local/keys present it
# also proves the pairing and that the backup archive is header-encrypted;
# --strict additionally requires the archive (run it before a release).
keycheck:
	$(PYTHON) tools/check/keycheck.py

keycheck-strict:
	$(PYTHON) tools/check/keycheck.py --strict

# The CVE gate reads a committed advisory view (packages/cve-*.tsv) and never
# fetches: CI has no network. The fetch is the operator's step below, and its
# draft lands under _local/ because a raw feed response is evidence, not state.
# The rule, the refresh schedule and that split: docs/reference/cve-gate.md.
cvecheck:
	$(PYTHON) tools/check/cvecheck.py

cve-refresh:
	$(PYTHON) tools/build/cve_refresh.py

# The worktree scan is the generic-shape gate; --history adds the one thing
# the worktree cannot see - a rotated private term or a key header already in
# a commit (audit W5). It fails closed on a shallow clone, so CI fetches the
# full history. Where the terms are expected, LEAK_REQUIRE_TERMS turns their
# absence into a refusal (leak_check --require-terms).
leak:
	$(PYTHON) tools/check/leak_check.py --terms-file $(LEAK_TERMS_FILE) $(if $(filter 1,$(LEAK_REQUIRE_TERMS)),--require-terms) $(LEAK_ARGS) --history

# One process per module, modules in flight: the critical path is the slowest
# module, not the sum. The set is tests/TESTS.tsv: every module of tier `loop`
# and `gate` runs here, and a module names the needs it may skip on, its
# budget and its tier there. The measured cost and the tiers:
# docs/reference/test-discipline.md.
unit:
	$(PYTHON) tools/check/unit_run.py

# The real-time contracts, a job of their own: real daemons, real seconds.
contracts:
	$(PYTHON) tools/test/lgt.py contracts

# The discipline's mechanical checks (R1 R2 R3 R7, and the linters' test cap).
# A finding is fixed, deleted, or carries a `# lgt:` marker with its reason.
testlint:
	$(PYTHON) tools/check/testlint.py

# The V6 input pins: every feed at a full commit, and the base tree's URL
# carrying its commit, so a fetch path can tie the bytes to the row. What it
# judges, and the rows it leaves to their owners: the tool's docstring;
# openwrt/feeds.lock owns the feed values.
v6_pin_check:
	$(PYTHON) tools/check/v6_pin_check.py

# The single-source rule: a file under openwrt/target/ is the registry or a
# source a row names, and every row has a real source and a reason.
v6_single_source_check:
	$(PYTHON) tools/check/v6_single_source_check.py

no_v5_identifiers:
	$(PYTHON) tools/check/no_v5_identifiers.py

v6_boundary_check:
	$(PYTHON) tools/check/v6_boundary_check.py

v6_security_check:
	$(PYTHON) tools/check/v6_security_check.py

report:
	$(PYTHON) tools/test/lgt.py report

doctor:
	$(PYTHON) tools/test/lgt.py doctor

checklist:
	$(PYTHON) tools/checklist/checklist.py check

# Derived views are gitignored; build them on demand, not in CI check.
checklist-views:
	$(PYTHON) tools/checklist/checklist.py all

hygiene:
	$(PYTHON) tools/check/hygiene.py

sbom:
	$(PYTHON) tools/build/sbom.py

release-check:
	$(PYTHON) tools/check/repocheck.py --release --generation v6

# The whole flash loop as one command: pre-state, stage, lk_flash's trap, boot,
# acceptance, evidence file. It holds the device lock, so do not run two.
# tools/devkit/drill.py says what it will and will not do; --dry-run prints the plan.
drill:
	$(PYTHON) tools/devkit/drill.py

# The normal image path as one command (audit W16: the exemption had a target,
# the normal path did not). ROOTFS is the target rootfs image; the boot image is
# derived from what flash-state says is current unless BOOT pins one.
deploy:
	@test -n "$(ROOTFS)" || { echo 'deploy: ROOTFS=<rootfs image> required (BOOT optional)'; exit 2; }
	$(PYTHON) tools/devkit/deploy.py --rootfs $(ROOTFS) $(if $(BOOT),--boot $(BOOT),)

v6-prepare:
	bash openwrt/scripts/v6_prepare_tree.sh $(ARGS)

v6-build:
	bash openwrt/scripts/v6_build_fast.sh $(ARGS)

v6-audit:
	@test -n "$(IMG)" || { echo 'v6-audit: IMG=<sysupgrade tar or boot.img> required'; exit 2; }
	$(PYTHON) tools/build/v6_image_audit.py $(IMG) $(ARGS)
