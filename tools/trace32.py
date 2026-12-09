#!/usr/bin/env python3
"""Trace a local raw ARM32 image using the synthetic map, not a stock boot model."""
import argparse
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--mstar', action='store_true', help='candidate spaced UART')
    p.add_argument('--stateful', action='store_true', help='use stateful experimental RIU')
    p.add_argument('--entry', type=lambda s: int(s, 0), help='separate ARM entry address')
    p.add_argument('--riu', action='store_true', help='enable experimental RIU trace aperture')
    p.add_argument('image', type=Path)
    p.add_argument('--address', required=True, type=lambda s: int(s, 0))
    p.add_argument('--seconds', type=int, default=3, choices=range(1, 31))
    a = p.parse_args()
    image = a.image.resolve(strict=True)
    if not image.is_file() or ',' in str(image):
        p.error('expected a regular image file without commas in its path')
    if a.address % 4 or not 0x40000000 <= a.address < 0x44000000 or image.stat().st_size > 0x44000000-a.address:
        p.error('image must fit aligned in synthetic 64 MiB RAM')
    entry = a.address if a.entry is None else a.entry
    if entry % 4 or not a.address <= entry < a.address + image.stat().st_size:
        p.error('entry must be aligned and inside the image')
    logs = ROOT / 'logs'
    logs.mkdir(exist_ok=True)
    cmd = [str(ROOT / 'build/qemu/qemu-system-aarch64'), '-M', 'ch-emulator-mstar' if a.mstar else 'ch-emulator-riu-state' if a.stateful else ('ch-emulator-riu' if a.riu else 'ch-emulator32'),
           '-accel', 'tcg', '-m', '64M', '-display', 'none', '-monitor', 'none',
           '-serial', 'stdio', '-nic', 'none', '-no-reboot', '-d', 'unimp,guest_errors',
           '-D', str(logs / 'arm32-mmio.log'), '-device',
           f'loader,file={image},addr={a.address:#x},force-raw=on', '-device',
           f'loader,addr={entry:#x},cpu-num=0']
    try:
        subprocess.run(cmd, timeout=a.seconds, check=True)
    except subprocess.TimeoutExpired:
        print('Trace time limit reached; inspect logs/arm32-mmio.log')


if __name__ == '__main__':
    main()
