# SPDX-License-Identifier: MIT
# geforce-sriov top-level build. Components:
#   geforce-sriov                  host CLI            (src/)
#   hook/libgeforce_sriov.so       nvidia-vgpud hook   (hook/Makefile)
#   driver/geforce-sriov-patch     driver patcher      (driver/)
#   kernel/geforce_sriov.ko        livepatch module    (kernel/Makefile, `make module`)

VERSION := 0.5.1

CC ?= cc
CFLAGS ?= -O2 -g
WARNFLAGS := -std=c11 -Wall -Wextra -Werror
# Stricter warnings for the CLI sources.
CLI_WARNFLAGS := -Wshadow -Wformat=2 -Wstrict-prototypes -Wmissing-prototypes
# The SHA-256 of the guest tools ISO, one line in guest-tools/iso.sha256: built into the CLI, and a prerequisite of every build that has the CLI sources, so a new pin rebuilds them.
GUEST_TOOLS_PIN := guest-tools/iso.sha256
ALL_CPPFLAGS := -D_GNU_SOURCE -Iinclude -DGS_GUEST_TOOLS_SHA256='"$(shell tr -d ' \n' < $(GUEST_TOOLS_PIN))"' $(CPPFLAGS)
# The debug information names the folder it was built in. Mapping that folder to "." makes the same sources and options give
# the same binaries in any folder: the driver step's patch-set digest covers the patcher, and a digest that changed with the
# folder would rebuild NVIDIA's modules for an unchanged patch set. The compiler names the folder by $(PWD) when that is this
# folder reached through a symlink, else by its real path, $(CURDIR); both are mapped. Not in CFLAGS, so a CFLAGS of one's own keeps it.
BUILD_DIR_MAP := -ffile-prefix-map=$(CURDIR)=. $(if $(filter-out $(CURDIR),$(PWD)),$(if $(filter $(CURDIR),$(realpath $(PWD))),-ffile-prefix-map=$(PWD)=.))
ALL_CFLAGS := $(WARNFLAGS) $(BUILD_DIR_MAP) $(CFLAGS)
CLI_CFLAGS := $(ALL_CFLAGS) $(CLI_WARNFLAGS)

PREFIX ?= /usr/local
DESTDIR ?=
DEVICES ?=
VFS ?=
KDIR ?= /lib/modules/$(shell uname -r)/build

CLI_SRCS := src/activate.c src/bundle.c src/cardplan.c src/cardview.c src/cliopts.c src/config.c src/frl.c src/guesttools.c src/hostinfo.c src/install.c src/inputs.c src/nvpackage.c src/dkms.c src/nvlibs.c src/uninstall.c src/lifecycle.c src/hostcheck.c src/status.c src/report.c src/check.c src/modules.c src/notify.c src/pci.c src/plan.c src/scheduler.c src/setup.c src/sha256.c src/stack.c src/typetable.c src/unselected.c src/util.c src/vfuse.c src/vm.c src/vmlint.c src/vmcmd.c src/pvemap.c src/window.c src/deskmem.c
# The confirmed NVIDIA versions: one table, read by the driver step as it is and turned into the
# CLI's rows here, so that a version is added in one place.
VERSIONS_TBL := scripts/gs-driver-versions.tbl
VERSIONS_INC := src/gs_versions.inc
LIMITS_SH := scripts/gs-driver-limits.sh
# The guest tools the host builds its ISO from (with NVIDIA's guest drivers, src/guesttools.c): every file of guest-tools/ but the pin,
# installed below <prefix>/share/geforce-sriov/guest-tools, and each one's SHA-256 built into the CLI, which checks the installed copy
# before it builds. The release ISO is made from the same files (scripts/build-guest-tools-iso.sh).
GUEST_TREE := $(sort $(filter-out $(GUEST_TOOLS_PIN),$(shell find guest-tools -type f ! -name '.*')))
GUEST_TREE_INC := src/gs_guest_tree.inc
CLI_HDRS := include/gs_lifecycle.h include/gs_devices.h include/gs_hook.h include/gs_inputs.h include/gs_bundle.h include/gs_plan.h include/gs_cardview.h include/gs_vm.h include/gs_guesttools.h include/gs_window.h include/gs_typetable.h src/gs_internal.h $(VERSIONS_INC) $(GUEST_TREE_INC) $(GUEST_TOOLS_PIN)
# Patcher: driver/main.c holds main(); every other driver/*.c is library code that the
# patcher tests (tests/test_patch*.c) link against.
PATCH_MAIN := driver/main.c
PATCH_LIB := $(filter-out $(PATCH_MAIN),$(wildcard driver/*.c))
PATCH_HDRS := $(wildcard driver/*.h)
PATCH_TESTS := $(patsubst %.c,%,$(wildcard tests/test_patch*.c tests/test_modcheck.c tests/test_insn_find.c))

TESTS := tests/test_lifecycle tests/test_uniform tests/test_lifecycle_fix tests/test_devices tests/test_contracts tests/test_window tests/test_inputs tests/test_bundle tests/test_plan tests/test_cardview tests/test_vm tests/test_verify tests/test_typetable tests/test_deskmem $(PATCH_TESTS)
# Shell fixtures for the driver step and its libraries; they build synthetic trees in a
# temporary directory and never touch NVIDIA's files.
DRIVER_FIXTURE := tests/fixtures-driver/test-driver.sh
FIXTURES := $(filter-out $(DRIVER_FIXTURE),$(wildcard tests/fixtures-driver/test-*.sh tests/hw/test-*.sh tests/setup-tty/test-*.sh tests/docs/test-*.sh tests/guest-tools/test-*.sh))
DRIVER_SHARDS := 1 2 3 4
DRIVER_SHARD_SUITES := $(addprefix test-driver.sh@,$(DRIVER_SHARDS))
CASE_SHARD_1 := plain restore_gone stock_replaced signed_reinstall restore_modified_and_replaced layout_shift
CASE_SHARD_2 := after_display cuda_libs identity_refused rollback gr_caps display_idx39
CASE_SHARD_3 := placement_elf power_loss kernel_update plugin_rows plugin_strays
CASE_SHARD_4 := cuda desktop_libs two_kernels plain_gate cuda_crc_and_provider display any_version signed_reinstall_elf plain_other_version ada_placement ada_refusals blackwell_vfcount blackwell_refusals restore_companion site_refused interrupted_commit package_notice preflight_only

.PHONY: all hook module check test check-report hw-sync trace trace-diff trace-v044 verify install uninstall clean dist

all: geforce-sriov hook driver/geforce-sriov-patch

# The values the shell steps (the driver step, its tests) share with the CLI, each defined once in a header: GS_VFS_MAX of
# include/gs_devices.h, the one VF limit, and GS_CUDA_LIBS and GS_DESKTOP_EXTRA_LIBS of include/gs_lifecycle.h, the
# library lists of the host CUDA and host desktop sets.
# Made with the patch tool, which the driver step ships beside it.
$(LIMITS_SH): include/gs_devices.h include/gs_lifecycle.h Makefile
	awk 'BEGIN { print "# Written by make from include/gs_devices.h and include/gs_lifecycle.h; do not edit." } \
	     $$1 == "#define" && $$2 == "GS_VFS_MAX" { v = $$3; sub(/u$$/, "", v); if (v !~ /^[0-9]+$$/) exit 1; vfs = 1; print "GS_VFS_MAX=" v } \
	     $$1 == "#define" && ($$2 == "GS_CUDA_LIBS" || $$2 == "GS_DESKTOP_EXTRA_LIBS") { v = $$0; sub(/^[^"]*"/, "", v); sub(/".*$$/, "", v); \
	         if (v !~ /^[a-z0-9 _-]+$$/) exit 1; libs++; print $$2 "=\047" v "\047" } \
	     END { exit !(vfs && libs == 2) }' include/gs_devices.h include/gs_lifecycle.h >$@.tmp
	mv $@.tmp $@

# One initializer per block of the table, with the fields the CLI uses. A value becomes a C string
# as it is, so a quote or a backslash in the table stops the build.
$(VERSIONS_INC): $(VERSIONS_TBL) Makefile
	awk '/^#/ || /^[ \t]*$$/ { next } \
	     /["\\]/ { print "$<: line " NR ": a quote or a backslash cannot be used" >"/dev/stderr"; bad = 1; exit 1 } \
	     { key = $$0; sub(/=.*/, "", key); value = $$0; sub(/^[^=]*=/, "", value) } \
	     key == "host" { if (rows++) print "},"; printf "{ " } \
	     key ~ /^(host|second|public|guest|second_grid|open_public_url|open_public_sha256|host_sha256|windows|windows_sha256)$$/ { \
	         if (!rows) { print "$<: line " NR ": a block starts with its host= line" >"/dev/stderr"; bad = 1; exit 1 } \
	         printf ".%s = \"%s\", ", key, value } \
	     END { if (bad || !rows) exit 1; print "}," }' $(VERSIONS_TBL) >$@.tmp
	mv $@.tmp $@

# One { "name", "sha256" } initializer per file of GUEST_TREE, the name below guest-tools/. A name with a quote, a backslash or a space stops the build.
$(GUEST_TREE_INC): $(GUEST_TREE) Makefile
	sha256sum $(GUEST_TREE) | awk '{ n = $$2; if (sub(/^guest-tools\//, "", n) != 1 || n ~ /["\\ ]/ || $$1 !~ /^[0-9a-f]+$$/) exit 1; \
	     printf "{ \"%s\", \"%s\" },\n", n, $$1 }' >$@.tmp
	mv $@.tmp $@

geforce-sriov: src/main.c $(CLI_SRCS) $(CLI_HDRS)
	$(CC) $(ALL_CPPFLAGS) $(CLI_CFLAGS) -o $@ src/main.c $(CLI_SRCS) $(LDFLAGS)

hook:
	$(MAKE) -C hook all

hook/libgeforce_sriov.so: hook

driver/geforce-sriov-patch: $(PATCH_MAIN) $(PATCH_LIB) $(PATCH_HDRS) | $(LIMITS_SH)
	$(CC) $(ALL_CPPFLAGS) -Idriver $(ALL_CFLAGS) -o $@ $(PATCH_MAIN) $(PATCH_LIB) $(LDFLAGS)

module:
	$(MAKE) -C kernel KDIR=$(KDIR)

tests/test_lifecycle: tests/test_lifecycle.c tests/tmpdir.h $(CLI_SRCS) $(CLI_HDRS)
	$(CC) $(ALL_CPPFLAGS) $(CLI_CFLAGS) -o $@ tests/test_lifecycle.c $(CLI_SRCS) $(LDFLAGS)

# Sections of their own on test_lifecycle.c's simulated host (as tests/test_verify.c): every generation behaving the same, and the
# install/uninstall lifecycle fixes.
tests/test_uniform: tests/test_uniform.c tests/test_lifecycle.c tests/tmpdir.h $(CLI_SRCS) $(CLI_HDRS)
	$(CC) $(ALL_CPPFLAGS) $(CLI_CFLAGS) -O1 -o $@ tests/test_uniform.c $(CLI_SRCS) $(LDFLAGS)

tests/test_lifecycle_fix: tests/test_lifecycle_fix.c tests/test_lifecycle.c tests/tmpdir.h $(CLI_SRCS) $(CLI_HDRS)
	$(CC) $(ALL_CPPFLAGS) $(CLI_CFLAGS) -O1 -o $@ tests/test_lifecycle_fix.c $(CLI_SRCS) $(LDFLAGS)

# The vGPU type table nvidia-vgpud reads (src/typetable.c), on test_lifecycle.c's simulated host.
tests/test_typetable: tests/test_typetable.c tests/test_lifecycle.c tests/tmpdir.h $(CLI_SRCS) $(CLI_HDRS)
	$(CC) $(ALL_CPPFLAGS) $(CLI_CFLAGS) -O1 -o $@ tests/test_typetable.c $(CLI_SRCS) $(LDFLAGS)

# The host matrix, the VF-fit property and the staged install cycle of `make verify` (tests/test_verify.c includes
# tests/test_lifecycle.c for its simulated host). -O1: it is built for every run of the verify and nothing in it is timed.
tests/test_verify: tests/test_verify.c tests/test_lifecycle.c tests/tmpdir.h $(CLI_SRCS) $(CLI_HDRS)
	$(CC) $(ALL_CPPFLAGS) $(CLI_CFLAGS) -O1 -o $@ tests/test_verify.c $(CLI_SRCS) $(LDFLAGS)

tests/test_devices: tests/test_devices.c include/gs_devices.h
	$(CC) $(ALL_CPPFLAGS) $(ALL_CFLAGS) -o $@ tests/test_devices.c $(LDFLAGS)

tests/test_window: tests/test_window.c tests/tmpdir.h $(CLI_SRCS) $(CLI_HDRS)
	$(CC) $(ALL_CPPFLAGS) $(CLI_CFLAGS) -o $@ tests/test_window.c $(CLI_SRCS) $(LDFLAGS)

tests/test_inputs: tests/test_inputs.c tests/tmpdir.h $(CLI_SRCS) $(CLI_HDRS)
	$(CC) $(ALL_CPPFLAGS) $(CLI_CFLAGS) -o $@ tests/test_inputs.c $(CLI_SRCS) $(LDFLAGS)

# NVIDIA's vGPU software download (src/bundle.c), on small zips the test makes with python3; nothing of NVIDIA's is read.
tests/test_bundle: tests/test_bundle.c tests/tmpdir.h $(CLI_SRCS) $(CLI_HDRS)
	$(CC) $(ALL_CPPFLAGS) $(CLI_CFLAGS) -o $@ tests/test_bundle.c $(CLI_SRCS) $(LDFLAGS)

# The host of the scripted terminal sessions (tests/setup-tty/): test_lifecycle.c's simulated host with a main of its own.
tests/test_setup_tty_host: tests/test_setup_tty_host.c tests/test_lifecycle.c tests/tmpdir.h $(CLI_SRCS) $(CLI_HDRS)
	$(CC) $(ALL_CPPFLAGS) $(CLI_CFLAGS) -O1 -o $@ tests/test_setup_tty_host.c $(CLI_SRCS) $(LDFLAGS)

check/tests/setup-tty/test-setup-tty.sh: tests/test_setup_tty_host

tests/test_plan: tests/test_plan.c tests/test_lifecycle.c tests/tmpdir.h $(CLI_SRCS) $(CLI_HDRS)
	$(CC) $(ALL_CPPFLAGS) $(CLI_CFLAGS) -O1 -o $@ tests/test_plan.c $(CLI_SRCS) $(LDFLAGS)

tests/test_cardview: tests/test_cardview.c tests/test_lifecycle.c tests/tmpdir.h $(CLI_SRCS) $(CLI_HDRS)
	$(CC) $(ALL_CPPFLAGS) $(CLI_CFLAGS) -O1 -o $@ tests/test_cardview.c $(CLI_SRCS) $(LDFLAGS)

tests/test_vm: tests/test_vm.c tests/test_lifecycle.c tests/tmpdir.h $(CLI_SRCS) $(CLI_HDRS)
	$(CC) $(ALL_CPPFLAGS) $(CLI_CFLAGS) -O1 -o $@ tests/test_vm.c $(CLI_SRCS) $(LDFLAGS)

# The host display's memory against the VMs' (src/deskmem.c, D172), on a small tree of its own.
tests/test_deskmem: tests/test_deskmem.c tests/tmpdir.h $(CLI_SRCS) $(CLI_HDRS)
	$(CC) $(ALL_CPPFLAGS) $(CLI_CFLAGS) -O1 -o $@ tests/test_deskmem.c $(CLI_SRCS) $(LDFLAGS)

tests/test_contracts: tests/test_contracts.c src/main.c src/cliopts.c src/config.c src/frl.c src/scheduler.c $(CLI_HDRS)
	$(CC) $(ALL_CPPFLAGS) $(CLI_CFLAGS) -ffunction-sections -Wl,--gc-sections -o $@ tests/test_contracts.c src/cliopts.c src/config.c src/frl.c src/scheduler.c $(LDFLAGS)

$(PATCH_TESTS): %: %.c tests/tmpdir.h $(PATCH_LIB) $(PATCH_HDRS)
	$(CC) $(ALL_CPPFLAGS) -Idriver $(ALL_CFLAGS) -o $@ $< $(PATCH_LIB) $(LDFLAGS)

# `make check` runs every suite as a target of its own, check/<suite>, through tests/run-suite.sh:
# the suite gets a scratch directory of its own as TMPDIR, and its log, exit status and one summary
# line stay in CHECK_OUT. The order of the suites is the order of this list; `make -jN check` runs
# them side by side.
CHECK_OUT ?= $(CURDIR)/check-out
SUITES := $(TESTS) $(FIXTURES) $(DRIVER_SHARD_SUITES) test-driver-cases hook
CHECK_TARGETS := $(addprefix check/,$(SUITES))
RUN_SUITE := tests/run-suite.sh "$(CHECK_OUT)"

.PHONY: $(CHECK_TARGETS)

check test: $(CHECK_TARGETS)

$(addprefix check/,$(TESTS)): check/%: all %
	@GS_CLI="$(CURDIR)/geforce-sriov" GS_SRC="$(CURDIR)" $(RUN_SUITE) $(notdir $*) ./$*

$(addprefix check/,$(FIXTURES)): check/%: all
	@$(RUN_SUITE) $(notdir $*) sh $*

# test-driver.sh is the longest suite by far, so it runs as shards of its independent cases
# (CASE_SHARD_<n>, balanced by measured time); test-driver-cases fails if a case is in no shard,
# in two, or no longer exists. tests/check-report.sh adds the summed counts of the shards.
$(addprefix check/,$(DRIVER_SHARD_SUITES)): check/test-driver.sh@%: all
	@GS_CASES="$(CASE_SHARD_$*)" $(RUN_SUITE) test-driver.sh@$* sh $(DRIVER_FIXTURE)

check/test-driver-cases:
	@$(RUN_SUITE) test-driver-cases sh -c 'sh "$(DRIVER_FIXTURE)" --list | sort >"$$TMPDIR/all"; \
		printf "%s\n" $(foreach n,$(DRIVER_SHARDS),$(CASE_SHARD_$(n))) | sort >"$$TMPDIR/sharded"; \
		diff "$$TMPDIR/all" "$$TMPDIR/sharded" && echo "test-driver-cases: every case is in exactly one shard"'

check/hook: all
	@$(RUN_SUITE) hook $(MAKE) --no-print-directory -C hook check

# The full check and one summary file: the commit on line 1, whether the tree was clean, one line
# per suite (its last line of output and its time), the exit code of the check on the last line.
# `make check-report REPORT=path` (default check-report.txt); `make -jN check-report` is in parallel.
# A failed suite does not stop the others; the target fails if any suite does.
REPORT ?= check-report.txt
check-report:
	@rm -rf "$(CHECK_OUT)"; start=$$(date +%s); \
	$(MAKE) -k check CHECK_OUT="$(CHECK_OUT)"; rc=$$?; \
	GS_REPORT_JOBS="$(or $(filter -j%,$(MAKEFLAGS)),-j1)" tests/check-report.sh "$(REPORT)" "$(CHECK_OUT)" $$rc $$(( $$(date +%s) - start )) $(notdir $(SUITES)) || rc=$$?; \
	echo "check-report: $(REPORT) (exit code $$rc)"; exit $$rc

# tests/hw/ is the source of truth for the hardware smoke scripts. `make hw-sync DEST=<dir>` copies the
# scripts that run on the test host (every tests/hw/*.sh except the test-*.sh that make check runs) to DEST;
# never edit the copies by hand.
hw-sync:
	@test -n "$(DEST)" || { echo "usage: make hw-sync DEST=<directory>" >&2; exit 2; }
	mkdir -p "$(DEST)"
	cp -p $(filter-out tests/hw/test-%,$(wildcard tests/hw/*.sh)) "$(DEST)/"

# The golden trace of the lifecycle suite: what every CLI run and every simulated-host run
# printed, and the simulated host's log of writes and commands, one file per run in TRACE.
# `make trace-diff BASE=dir` compares a fresh trace with an earlier one; a refactor that
# changes no behavior leaves it empty.
TRACE ?= trace-out
trace: all tests/test_lifecycle
	rm -rf "$(TRACE)" && mkdir -p "$(TRACE)"
	GS_TRACE_DIR="$(abspath $(TRACE))" GS_CLI="$(CURDIR)/geforce-sriov" GS_SRC="$(CURDIR)" ./tests/test_lifecycle >/dev/null
	@echo "trace: $$(ls "$(TRACE)" | wc -l) files in $(TRACE)"

trace-diff: trace
	@test -n "$(BASE)" || { echo "usage: make trace-diff BASE=<earlier trace directory>"; exit 2; }
	diff -ru "$(BASE)" "$(TRACE)" && echo "trace-diff: identical to $(BASE)"

# The differential test against 0.4.4: the same lifecycle trace of the release (tag v0.4.4, 72e1ddb, in a worktree at V044)
# and of this tree, diffed after the approved differences (tests/trace-v044-approved.txt) are taken out. Empty output is a pass.
# The release's trace is made once and kept in the worktree; `make trace-v044 V044_REFRESH=1` makes it again.
V044 ?= $(CURDIR)/../gs-v044-trace
TRACE_V044 ?= $(CURDIR)/trace-v044
trace-v044:
	V044_REFRESH="$(V044_REFRESH)" MAKE="$(MAKE)" sh tests/trace-v044.sh "$(V044)" "$(TRACE_V044)"

# The fast offline check before every commit (about a minute): tests/verify.sh says what it runs.
verify: all tests/test_lifecycle tests/test_uniform tests/test_lifecycle_fix tests/test_devices tests/test_vm tests/test_cardview tests/test_verify tests/test_window $(PATCH_TESTS)
	@sh tests/verify.sh

# The release tarball: the files of git plus the guest tools ISO, which the install puts beside the program and on the host. The
# ISO is built from guest-tools/ (needs xorriso) and must match its pin before it goes in; the tarball must hold no file of NVIDIA's
# (tests/docs/test-no-nvidia-files.sh). Its bytes do not depend on the builder's umask: modes are 0644 and 0755 in it.
# Output: dist/geforce-sriov-$(VERSION).tar.gz
DIST_NAME := geforce-sriov-$(VERSION)
GT_ISO := geforce-sriov-guest-tools-$(VERSION).iso
$(GT_ISO): scripts/build-guest-tools-iso.sh $(GUEST_TOOLS_PIN) $(shell find guest-tools -type f)
	sh scripts/build-guest-tools-iso.sh $@.tmp
	@if [ "$$(sha256sum $@.tmp | cut -d' ' -f1)" != "$$(tr -d ' \n' < $(GUEST_TOOLS_PIN))" ]; then \
		rm -f $@.tmp; echo "$(GT_ISO) does not match $(GUEST_TOOLS_PIN): update the pin in the same commit" >&2; exit 1; fi
	mv $@.tmp $@

dist: $(GT_ISO)
	rm -rf dist
	mkdir -p dist/$(DIST_NAME)
	git archive HEAD | tar -x -C dist/$(DIST_NAME)
	cp $(GT_ISO) dist/$(DIST_NAME)/
	tar -C dist --sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner --mode=u+rw,go=rX -cf - $(DIST_NAME) | gzip -n > dist/$(DIST_NAME).tar.gz
	@sha256sum dist/$(DIST_NAME).tar.gz
	sh tests/docs/test-no-nvidia-files.sh dist/$(DIST_NAME).tar.gz

# Live install: as root, without DESTDIR. Staging only: make install DESTDIR=/tmp/stage.
# Select GPUs with DEVICES="0000:01:00.0 0000:02:00.0"; set the VF count per GPU with VFS=N.
install: all
	DESTDIR="$(DESTDIR)" ./geforce-sriov install --prefix "$(PREFIX)" --source "$(CURDIR)" \
		$(foreach d,$(DEVICES),--device $(d)) \
		$(if $(VFS),--vfs $(VFS))

uninstall:
	./geforce-sriov uninstall

clean:
	rm -f geforce-sriov driver/geforce-sriov-patch $(TESTS) $(VERSIONS_INC) $(VERSIONS_INC).tmp $(GUEST_TREE_INC) $(GUEST_TREE_INC).tmp $(LIMITS_SH) $(LIMITS_SH).tmp $(GT_ISO) $(GT_ISO).tmp
	rm -rf dist trace-out "$(TRACE_V044)" "$(CHECK_OUT)"
	$(MAKE) -C hook clean
	@if [ -d "$(KDIR)" ]; then $(MAKE) -C kernel KDIR="$(KDIR)" clean; fi
