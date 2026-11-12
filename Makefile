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

all: build/test_tis

build/test_tis: tests/test_tis.c $(TIS) $(SIM) $(TIS_H) $(SIM_H)
	@mkdir -p build
	$(CC) $(CFLAGS) $(INC) -o $@ tests/test_tis.c $(TIS) $(SIM)

# Fault and protocol tests always run; the swtpm test runs when swtpm is installed.
check: build/test_tis
	./build/test_tis

clean:
	rm -rf build

.PHONY: all check clean
