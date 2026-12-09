#!/usr/bin/env python3
"""Synthetic AArch64 payload: CPU -> MMIO PL011 -> host serial."""
import argparse
from pathlib import Path
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
MARKER = b'CH-EMU 0001 OK\n'


def payload():
    # movz x0,#0x1000,lsl #16 (UART base); movz w1,#0x301;
    # str w1,[x0,#0x30] (UARTCR: UARTEN, TXE, RXE).
    words = [0xD2A20000, 0x52806021, 0xB9003001]
    for char in MARKER:
        words.extend([0x52800001 | (char << 5), 0xB9000001])
    words.append(0x14000000)  # b .
    return struct.pack('<' + 'I' * len(words), *words)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--qemu', type=Path, default=ROOT / 'build/qemu/qemu-system-aarch64')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='ch-emu-') as tmp:
        image = Path(tmp) / 'smoke.bin'
        image.write_bytes(payload())
        cmd = [str(args.qemu.resolve()), '-M', 'ch-emulator', '-accel', 'tcg',
               '-m', '64M', '-smp', '1', '-display', 'none', '-monitor', 'none',
               '-serial', 'stdio', '-nic', 'none', '-no-reboot',
               '-device', f'loader,file={image},addr=0x40000000,cpu-num=0,force-raw=on']
        try:
            result = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                    timeout=5, check=False)
            out, err = result.stdout, result.stderr
            if result.returncode:
                raise SystemExit(f'QEMU failed ({result.returncode}): {err.decode(errors="replace")}')
        except subprocess.TimeoutExpired as exc:
            # The payload loops forever; timeout is expected after the marker.
            out, err = exc.stdout or b'', exc.stderr or b''
        if MARKER not in out:
            raise SystemExit(f'UART marker absent; stdout={out!r}; stderr={err!r}')
        print(MARKER.decode().strip())


if __name__ == '__main__':
    main()
