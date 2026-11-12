#!/usr/bin/env python3
"""Turn tpm-regtrace output (recorded on QNX) into viewer/arch-regtrace.js.

Each register access gets a plain-English line, the decoded register bits
and the chip's protocol state after it, so the architecture page can play
the recording back. Nothing is invented here: every access, value and time
comes from the log.

    tools/regtrace_export.py results/2026-11-12-regtrace.log > viewer/arch-regtrace.js
"""
import json
import sys

CC = {0x144: 'TPM2_Startup', 0x17B: 'TPM2_GetRandom'}
RC = {0: 'success', 0x100: 'TPM_RC_INITIALIZE (already started by the firmware)'}


def sts_bits(v):
    flags = [n for b, n in [(0x80, 'stsValid'), (0x40, 'commandReady'), (0x20, 'tpmGo'), (0x10, 'dataAvail'),
                            (0x08, 'expect'), (0x04, 'selfTestDone'), (0x02, 'responseRetry')] if v & b]
    burst = (v >> 8) & 0xFFFF
    fam = (v >> 26) & 3
    return flags, burst, fam


def decode(rows):
    out, state = [], 'idle'
    for phase, t, op, reg, n, val in rows:
        what, detail = '', ''
        if reg == 'DID_VID':
            v = int(val, 16)
            what = 'Who are you? Vendor and device id'
            detail = f'vendor {v & 0xFFFF:04x} (IBM, the swtpm), device {v >> 16:04x}'
        elif reg == 'RID':
            what, detail = 'Revision id', f'rev {int(val, 16)}'
        elif reg == 'INTERFACE_ID':
            v = int(val, 16)
            what = 'Which interface? FIFO, not CRB'
            detail = f'InterfaceType {v & 0xF} = FIFO (PTP)'
        elif reg == 'ACCESS' and op == 'R':
            v = int(val, 16)
            what = 'Do we own locality 0?'
            detail = 'activeLocality set: locality 0 is ours' if v & 0x20 else 'not ours yet'
        elif reg == 'ACCESS' and op == 'W':
            what, detail = 'Give locality 0 back', 'write activeLocality'
            state = 'idle'
        elif reg == 'STS' and op == 'W':
            v = int(val, 16)
            if v == 0x20:
                what, detail, state = 'Go: run the command', 'write tpmGo', 'execution'
            elif v == 0x40:
                what, detail, state = 'Done: back to ready', 'write commandReady', 'ready'
            else:
                what, detail = 'Write STS', hex(v)
        elif reg == 'STS':
            v = int(val, 16)
            flags, burst, fam = sts_bits(v)
            detail = ' · '.join(flags) + f' · burstCount {burst}' + (' · TPM 2.0' if fam == 1 else '')
            if state == 'execution' and 'dataAvail' not in flags:
                what = 'Still working? Poll'
            elif 'dataAvail' in flags and state in ('execution', 'completion'):
                if state == 'execution':
                    what = f'Answer ready: {burst} bytes can be read'
                elif out and out[-1]['reg'] == 'DATA_FIFO':
                    what = f'More to read: {burst} bytes'
                else:
                    what = 'Check status again before reading'
                state = 'completion'
            elif state == 'completion' and 'dataAvail' not in flags:
                what = 'Nothing left: the whole answer is read'
            elif state == 'reception' and 'expect' in flags:
                what = 'Chip still expects more bytes'
            elif state == 'reception':
                what = 'Chip has the whole command (expect cleared)'
            elif 'commandReady' in flags:
                what = 'Ready for a command?'
                state = 'ready'
            else:
                what = 'Status'
        elif reg == 'DATA_FIFO':
            b = bytes.fromhex(val)
            if op == 'W':
                if state != 'reception' and len(b) >= 10:
                    cc = int.from_bytes(b[6:10], 'big')
                    what = f'Send the command, all but the last byte'
                    detail = f'{CC.get(cc, hex(cc))}, {int.from_bytes(b[2:6], "big")} bytes long'
                else:
                    what, detail = 'Send the last byte', 'then check that expect clears'
                state = 'reception'
            else:
                if len(b) >= 10 and b[0] == 0x80:
                    rc = int.from_bytes(b[6:10], 'big')
                    size = int.from_bytes(b[2:6], 'big')
                    what = f'Read the 10-byte header: answer is {size} bytes'
                    detail = f'response code {rc:#x}: {RC.get(rc, "error")}'
                else:
                    what = f'Read the rest: {len(b)} bytes'
                    detail = f'{len(b) - 2} random bytes from the TPM' if phase == 'getrandom' else ''
        out.append({'p': phase, 't': t, 'op': op, 'reg': reg, 'n': n, 'v': val,
                    'what': what, 'detail': detail, 'state': state})
    return out


def main():
    rows, info = [], []
    for line in open(sys.argv[1], errors='replace'):
        line = line.strip().replace('\r', '')
        if line.startswith('REG '):
            _, phase, t, op, reg, n, val = line.split()
            rows.append((phase, int(t), op, reg, int(n), val.replace('0x', '') if reg == 'DATA_FIFO' else val))
        elif line.startswith('INFO '):
            info.append(line[5:])
    data = {'source': 'tpm-regtrace on QNX 8.0 (QEMU tpm-tis + swtpm), ' + sys.argv[1].split('/')[-1],
            'info': info, 'accesses': decode(rows)}
    print('/* Generated by tools/regtrace_export.py from a recording made on QNX. Do not edit. */')
    print('window.REGTRACE = ' + json.dumps(data, separators=(',', ':')) + ';')


if __name__ == '__main__':
    main()
