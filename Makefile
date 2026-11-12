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
