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

.PHONY: check check-fast gates-loop gates-gate docindex doccheck archive_freeze refcheck v6_pin_check v6_single_source_check no_v5_identifiers v6_boundary_check v6_security_check compile capcheck linkcheck webcheck toollint v5check netwriter storagecheck healthcheck keycheck keycheck-strict cvecheck cve-refresh leak checklist wheelcheck p1check hygiene sbom release-check unit unit-loop contracts testlint test doctor report checklist-views health-coverage drill deploy image image-plan v6_single_source_check

# The tiers are owned by docs/reference/test-discipline.md (ADR-0045). The
# loop gates are cheap and run on every iteration; the gate's two scans read
# the whole tree and the history, and run before a merge and in CI.
GATES_LOOP = docindex doccheck archive_freeze refcheck v6_pin_check v6_single_source_check no_v5_identifiers v6_boundary_check v6_security_check compile capcheck webcheck toollint v5check netwriter storagecheck healthcheck keycheck cvecheck checklist p1check testlint wheelcheck hygiene
GATES_GATE = linkcheck leak

# The gate: CI runs this, and a change is done when it is green.
check: gates-loop gates-gate unit

gates-loop: $(GATES_LOOP)

gates-gate: $(GATES_GATE)

# The loop, from any shell: v5t finds the proving venue by itself (a tree on
# a 9p mount is mirrored to a Linux filesystem first) and judges the loop
# tier against its budget. `make check-fast` is the old name of the same run.
test check-fast:
	$(PYTHON) tools/test/v5t.py loop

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

capcheck:
	$(PYTHON) tools/check/capcheck.py

linkcheck:
	$(PYTHON) tools/check/linkcheck.py

webcheck:
	$(PYTHON) tools/check/webcheck.py

toollint:
	$(PYTHON) tools/check/toollint.py --strict

v5check:
	$(PYTHON) tools/check/v5check.py

# ADR-0035 rule 1: a shell script under rc.d/, usr/sbin/ or usr/bin/ that
# writes kernel network state outside the sanctioned appliers fails here -
# the single-writer partition as a gate, not a memory.
netwriter:
	$(PYTHON) tools/check/netwriter_check.py

storagecheck:
	$(PYTHON) tools/check/storagecheck.py

healthcheck:
	$(PYTHON) tools/check/healthcheck.py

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

# The R4.1 coverage table is a build artifact, not CI output (like the
# checklist views).
health-coverage:
	$(PYTHON) tools/check/healthcheck.py --coverage out/health/coverage.tsv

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
	$(PYTHON) tools/test/v5t.py contracts

# The discipline's mechanical checks (R1 R2 R3 R7, and the linters' test cap).
# A finding is fixed, deleted, or carries a `# v5t:` marker with its reason.
testlint:
	$(PYTHON) tools/check/testlint.py

wheelcheck:
	$(PYTHON) tools/check/wheelcheck.py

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
	$(PYTHON) tools/test/v5t.py report

doctor:
	$(PYTHON) tools/test/v5t.py doctor

checklist:
	$(PYTHON) tools/checklist/checklist.py check

# Derived views are gitignored; build them on demand, not in CI check.
checklist-views:
	$(PYTHON) tools/checklist/checklist.py all

p1check:
	$(PYTHON) tools/build/p1check.py

p1-busybox:
	bash tools/build/busybox_build.sh

p1-services:
	bash tools/build/build_services.sh

p1-kernel:
	@echo 'use tools/build/kernel_build.sh with a disposable SRC/BUILD; see docs/archive/runbooks/p1-build.md'

p1-rootfs:
	$(PYTHON) tools/build/rootfs.py --busybox _local/build/busybox-p1 --applet-list _local/build/busybox-p1.links --v5state _local/build/p1/bin/v5state --v5logd _local/build/p1/bin/v5logd --out _local/build/rootfs-dev --force

p1-bootimg:
	$(PYTHON) tools/build/bootimg.py --config configs/boot/lg6151m-boot-v2.json --kernel _local/build/p1/kernel-v5/Image --dtb _local/build/p1/kernel-v5/mt6990-fiberhome-lg6151m.dtb --out _local/build/p1/boot-v5-unsigned.img --report _local/build/p1/boot-v5-unsigned.json

hygiene:
	$(PYTHON) tools/check/hygiene.py

sbom:
	$(PYTHON) tools/build/sbom.py

release-check:
	$(PYTHON) tools/check/v5check.py --release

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

# The complete image build as one command (audit W15): the stage order lives in
# tools/build/image_build.py, and docs/runbooks/image-build.md owns the recipe.
# VERSION and BASE are required for the default path; ARGS carries opt-in
# stages and their flags (--stages kernel,wifi-modules,boot --kernel-src ...).
# OUT defaults to a directory named for the version: reusing out/release
# across versions was how dev.1 nearly shipped dev.0's bin/ and wifi-overlay/.
OUT ?= out/$(VERSION)
BASE ?= _local/baseline/base.squashfs

image:
	@test -n "$(VERSION)" || { echo 'image: VERSION=<image version> required'; exit 2; }
	@test -f "$(BASE)" || { echo "image: BASE=$(BASE) missing - run python3 tools/build/fetch_inputs.py --baseline <dir> (docs/runbooks/first-image.md)"; exit 2; }
	$(PYTHON) tools/build/image_build.py --version $(VERSION) --out $(OUT) --base-image $(BASE) $(ARGS)

# The same plan, nothing run: checks every selected stage's input first.
image-plan:
	@test -n "$(VERSION)" || { echo 'image-plan: VERSION=<image version> required'; exit 2; }
	$(PYTHON) tools/build/image_build.py --version $(VERSION) --out $(OUT) $(if $(BASE),--base-image $(BASE),) $(ARGS) --plan
