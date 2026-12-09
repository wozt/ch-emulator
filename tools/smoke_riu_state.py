#!/usr/bin/env python3
"""Synthetic ARM32 RIU read/write trace integration test."""
import struct
import subprocess
import tempfile
from pathlib import Path
from tools.smoke32 import payload as uart_payload

ROOT = Path(__file__).resolve().parents[1]


def payload():
    # movw r0,#0; movt r0,#0x1f00; mov r1,#0x42;
    # strh r1,[r0,#4]; ldrh r2,[r0,#4]
    return struct.pack('<5I', 0xe3000000, 0xe3410f00, 0xe3a01042,
                       0xe1c010b4, 0xe1d020b4) + uart_payload()


def main():
    with tempfile.TemporaryDirectory() as tmp:
        image = Path(tmp) / 'test.bin'
        log = Path(tmp) / 'trace.log'
        image.write_bytes(payload())
        cmd = [str(ROOT / 'build/qemu/qemu-system-aarch64'), '-M', 'ch-emulator-riu-state',
               '-accel', 'tcg', '-m', '64M', '-display', 'none', '-monitor', 'none',
               '-serial', 'stdio', '-nic', 'none', '-no-reboot', '-d', 'unimp',
               '-D', str(log), '-device',
               f'loader,file={image},addr=0x40000000,cpu-num=0,force-raw=on']
        try:
            r = subprocess.run(cmd, capture_output=True, timeout=5)
            r.check_returncode()
            out = r.stdout
        except subprocess.TimeoutExpired as e:
            out = e.stdout or b''
        trace = log.read_text()
        for marker in ('ch-riu: write offset=0x4 size=2 value=0x42',
                       'ch-riu-state: read offset=0x4 size=2 value=0x42'):
            if marker not in trace:
                raise SystemExit(f'Missing trace: {marker}')
        if b'CH-EMU 0002 ARM32 OK' not in out:
            raise SystemExit(f'Missing UART marker: {out!r}')
        print('CH-EMU 0004 RIU STATE OK')


if __name__ == '__main__':
    main()
