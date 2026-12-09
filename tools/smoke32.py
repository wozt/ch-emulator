#!/usr/bin/env python3
"""AArch32 polling UART test on the synthetic board."""
import argparse
import struct
import subprocess
import tempfile
from pathlib import Path
ROOT = Path(__file__).resolve().parents[1]
MARKER = b'CH-EMU 0002 ARM32 OK\n'


def payload():
    # ARM state: mov r0,#0x10000000; movw r1,#0x301; str r1,[r0,#0x30]
    words = [0xe3a00201, 0xe3001301, 0xe5801030]
    for char in MARKER:
        words.extend([0xe3a01000 | char, 0xe5801000])
    words.append(0xeafffffe)
    return struct.pack('<' + 'I' * len(words), *words)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--qemu', type=Path, default=ROOT / 'build/qemu/qemu-system-aarch64')
    a = p.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        image = Path(tmp) / 'smoke.bin'
        image.write_bytes(payload())
        cmd = [str(a.qemu.resolve()), '-M', 'ch-emulator32', '-accel', 'tcg',
               '-m', '64M', '-display', 'none', '-monitor', 'none', '-serial', 'stdio',
               '-nic', 'none', '-no-reboot', '-device',
               f'loader,file={image},addr=0x40000000,cpu-num=0,force-raw=on']
        try:
            r = subprocess.run(cmd, capture_output=True, timeout=5)
            if r.returncode:
                raise SystemExit(r.stderr.decode(errors='replace'))
            out = r.stdout
        except subprocess.TimeoutExpired as e:
            out = e.stdout or b''
        if MARKER not in out:
            raise SystemExit(f'ARM32 UART marker absent: {out!r}')
        print(MARKER.decode().strip())


if __name__ == '__main__':
    main()
