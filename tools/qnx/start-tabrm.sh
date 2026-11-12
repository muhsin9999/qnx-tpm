#!/bin/sh
# Started by SLM: wait for our driver's /dev/tpm0, then run QNX's tabrm in
# the foreground. tabrm is deliberately NOT an SLM dependant of tpm-tis:
# if the driver crashes, SLM restarts only the driver, tabrm keeps its
# clients and sessions, and libtcti-tpmdev reopens /dev/tpm0.
D=/data/qnx-tpm
export LD_LIBRARY_PATH=$D/lib:$LD_LIBRARY_PATH
waitfor /dev/tpm0 10
exec $D/bin/tabrm -f -C $D/tabrm.cfg
