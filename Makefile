# Host build: the TIS protocol core, tested against a simulated chip and a
# real software TPM (swtpm). The QNX build is added later in this file.
CC      ?= cc
CFLAGS  ?= -std=c99 -O2 -g -Wall -Wextra -Wpedantic -Werror
INC     = -Isrc/tis -Itests
TIS     = src/tis/tis.c
TIS_H   = src/tis/tis.h src/tis/tis_regs.h
SIM     = tests/sim/tis_sim.c
SIM_H   = tests/sim/tis_sim.h tests/tpm2_cmd.h
SWTPM_PORT ?= 23310

all: build/test_tis build/test_swtpm

build/test_tis: tests/test_tis.c $(TIS) $(SIM) $(TIS_H) $(SIM_H)
	@mkdir -p build
	$(CC) $(CFLAGS) $(INC) -o $@ tests/test_tis.c $(TIS) $(SIM)

build/test_swtpm: tests/test_swtpm.c tests/sim/swtpm_link.c tests/sim/swtpm_link.h tests/sha256.h $(TIS) $(SIM) $(TIS_H) $(SIM_H)
	@mkdir -p build
	$(CC) $(CFLAGS) -D_POSIX_C_SOURCE=200809L $(INC) -o $@ tests/test_swtpm.c tests/sim/swtpm_link.c $(TIS) $(SIM)

# Fault and protocol tests always run; the swtpm test runs when swtpm is installed.
check: build/test_tis build/test_swtpm
	./build/test_tis
	@if command -v swtpm >/dev/null; then \
	  tools/swtpm-host.sh start $(SWTPM_PORT) && \
	  { ./build/test_swtpm $(SWTPM_PORT); rc=$$?; tools/swtpm-host.sh stop; exit $$rc; }; \
	else echo "swtpm not installed: skipping test_swtpm"; fi

clean:
	rm -rf build

.PHONY: all check clean

# ---- QNX 8.0 build (x86_64). Needs: source ~/qnx800/qnxsdp-env.sh ----
QCC     = qcc -Vgcc_ntox86_64
QCFLAGS = -std=gnu99 -O2 -g -Wall -Wextra -Werror
QOUT    = build/qnx
DRV     = src/driver/tpm_tis_drv.c src/driver/hw_mmio.c $(TIS)
DRV_H   = src/driver/hw_mmio.h src/driver/tpm_dcmd.h $(TIS_H)

qnx: $(QOUT)/tpm-tis $(QOUT)/tpm0-selftest $(QOUT)/libtcti-tpmdev.so.1 $(QOUT)/tpm-stress $(QOUT)/tpm-heartbeat $(QOUT)/ota-gate $(QOUT)/tpm-regtrace $(QOUT)/tpm-rtcheck

$(QOUT)/tpm-tis: $(DRV) $(DRV_H)
	@mkdir -p $(QOUT)
	$(QCC) $(QCFLAGS) -Isrc/tis -Isrc/driver -o $@ $(DRV)

$(QOUT)/tpm0-selftest: src/tools/tpm0_selftest.c tests/tpm2_cmd.h tests/sha256.h src/driver/tpm_dcmd.h
	@mkdir -p $(QOUT)
	$(QCC) $(QCFLAGS) -Itests -Isrc/driver -o $@ src/tools/tpm0_selftest.c

$(QOUT)/tpm-stress: src/tools/tpm_stress.c src/driver/tpm_dcmd.h
	@mkdir -p $(QOUT)
	$(QCC) $(QCFLAGS) -Isrc/driver -o $@ src/tools/tpm_stress.c -ltss2-esys -ltss2-tctildr -ltss2-rc

$(QOUT)/tpm-heartbeat: src/tools/tpm_heartbeat.c
	@mkdir -p $(QOUT)
	$(QCC) $(QCFLAGS) -o $@ src/tools/tpm_heartbeat.c -ltss2-esys -ltss2-tctildr -ltss2-rc

$(QOUT)/ota-gate: src/demo/ota_gate.c tests/sha256.h
	@mkdir -p $(QOUT)
	$(QCC) $(QCFLAGS) -Itests -o $@ src/demo/ota_gate.c -ltss2-esys -ltss2-mu -ltss2-tctildr -ltss2-rc

$(QOUT)/tpm-regtrace: src/tools/tpm_regtrace.c src/driver/hw_mmio.c $(TIS) $(DRV_H) tests/tpm2_cmd.h
	@mkdir -p $(QOUT)
	$(QCC) $(QCFLAGS) -Isrc/tis -Isrc/driver -Itests -o $@ src/tools/tpm_regtrace.c src/driver/hw_mmio.c $(TIS)

$(QOUT)/libtcti-tpmdev.so.1: src/tcti/tcti_tpmdev.c src/driver/tpm_dcmd.h
	@mkdir -p $(QOUT)
	$(QCC) $(QCFLAGS) -shared -fPIC -Isrc/driver -Wl,-soname,libtcti-tpmdev.so.1 -o $@ src/tcti/tcti_tpmdev.c

$(QOUT)/tpm-rtcheck: src/tools/tpm_rtcheck.c tests/tpm2_cmd.h
	@mkdir -p $(QOUT)
	$(QCC) $(QCFLAGS) -Itests -o $@ src/tools/tpm_rtcheck.c

.PHONY: qnx
