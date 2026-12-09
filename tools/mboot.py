#!/usr/bin/env python3
"""Inspect and trace a locally supplied raw ARM bootloader, without modifying it."""
import argparse
import hashlib
import struct
import resource
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BASE, END = 0x40000000, 0x44000000


def validate(size, address, entry):
    if not size or address % 4 or entry % 4 or not BASE <= address < END or address + size > END:
        raise ValueError('image must fit in the experimental aligned 64 MiB RAM window')
    if not address <= entry <= address + size - 4:
        raise ValueError('ARM entry must point to a complete instruction inside the image')


def inspect(data):
    return {'size': len(data), 'sha256': hashlib.sha256(data).hexdigest(),
            'prefix': data[:32].hex(' '), 'elf': data.startswith(b'\x7fELF'),
            'uimage': data.startswith(bytes.fromhex('27051956'))}


def extract_m7322(data):
    if len(data) < 0x8200 + 0x60:
        raise ValueError('truncated MBoot partition')
    offset, address, end, file_end, entry = struct.unpack_from('<5I', data)
    if (offset, address, entry) != (0x8200, 0x23500000, 0x23500000):
        raise ValueError('unexpected M7322 header')
    size = end - address
    if size < 0x60 or file_end != offset + size or file_end > len(data):
        raise ValueError('invalid candidate payload length')
    payload = data[offset:offset + size]
    if struct.unpack_from('<I', payload)[0] != 0xea000016:
        raise ValueError('unexpected ARM reset vector')
    return payload, address, entry


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('image', type=Path)
    p.add_argument('--m7322', action='store_true')
    p.add_argument('--emmc', type=Path, help='raw eMMC user-area image, read-only')
    p.add_argument('--boot-window', type=Path, help='optional initial SRAM snapshot (source file read-only)')
    p.add_argument('--sram-size', type=lambda s: int(s, 0), default=65536, help='experimental SRAM capacity in bytes')
    p.add_argument('--run', action='store_true')
    p.add_argument('--address', type=lambda s: int(s, 0))
    p.add_argument('--entry', type=lambda s: int(s, 0))
    p.add_argument('--seconds', type=int, choices=range(1, 31), default=3)
    p.add_argument('--log-mib', type=int, choices=range(1, 257), default=16,
                   metavar='MIB', help='per-file child output limit (default 16 MiB)')
    p.add_argument('--instructions', action='store_true')
    a = p.parse_args()
    if not a.image.is_file() or a.image.stat().st_size > END - BASE:
        p.error('expected a local bootloader file of at most 64 MiB, not a full eMMC dump')
    data = a.image.read_bytes()
    info = inspect(data)
    for key, value in info.items():
        print(f'{key}: {value}')
    if a.m7322:
        try:
            data, address, entry = extract_m7322(data)
        except ValueError as exc:
            p.error(str(exc))
        if a.address is not None or a.entry is not None:
            p.error('--m7322 derives addresses from the validated header')
        a.address, a.entry = address, entry
        print(f'Candidate payload: {len(data):#x} bytes at {address:#x}, entry {entry:#x}')
    if not a.run:
        return
    if info['elf'] or info['uimage']:
        p.error('extract the raw executable payload first; container loading is not supported')
    if a.address is None or a.entry is None:
        p.error('--run requires explicit --address and --entry')
    try:
        if not a.m7322:
            validate(len(data), a.address, a.entry)
    except ValueError as exc:
        p.error(str(exc))
    logs = ROOT / 'logs'
    logs.mkdir(exist_ok=True)
    (logs / "mboot-limit.txt").write_text(str(a.log_mib))
    with tempfile.TemporaryDirectory(prefix='ch-mboot-') as tmp:
        raw = Path(tmp) / 'payload.bin'
        raw.write_bytes(data)
        cmd = [str(ROOT / 'build/qemu/qemu-system-aarch64'), '-M', 'ch-emulator-m7322' if a.m7322 else 'ch-emulator-mstar',
               '-accel', 'tcg', '-m', '128M' if a.m7322 else '64M', '-display', 'none', '-monitor', 'none',
               '-serial', 'stdio', '-nic', 'none', '-no-reboot', '-d',
               'unimp,guest_errors,in_asm,int' if a.instructions else 'unimp,guest_errors',
               '-D', str(logs / 'mboot-trace.log'), '-device',
               f'loader,file={raw},addr={a.address:#x},force-raw=on', '-device',
               f'loader,addr={a.entry:#x},cpu-num=0']
        import os
        env = os.environ.copy()
        env.pop('CH_EMMC_IMAGE', None)
        env.pop('CH_BOOT_WINDOW_IMAGE', None)
        env.pop('CH_SRAM_SIZE', None)
        if a.m7322:
            if not 0x3000 <= a.sram_size <= 4 * 1024 * 1024 or a.sram_size % 4096:
                p.error('--sram-size must be page-aligned, between 12 KiB and 4 MiB')
            env['CH_SRAM_SIZE'] = str(a.sram_size)
        if a.boot_window:
            if not a.m7322 or not a.boot_window.is_file() or not 4 <= a.boot_window.stat().st_size <= a.sram_size or a.boot_window.stat().st_size % 4:
                p.error('--boot-window requires M7322 and a regular 4-byte-aligned snapshot fitting SRAM')
            env['CH_BOOT_WINDOW_IMAGE'] = str(a.boot_window.resolve())
        if a.emmc:
            if not a.m7322 or not a.emmc.is_file() or a.emmc.stat().st_size < 512 or a.emmc.stat().st_size % 512:
                p.error('--emmc requires M7322 and a sector-aligned regular image')
            env['CH_EMMC_IMAGE'] = str(a.emmc.resolve())
        def limit_output():
            limit = a.log_mib * 1024 * 1024
            resource.setrlimit(resource.RLIMIT_FSIZE, (limit, limit))

        with (logs / 'mboot-uart.log').open('wb') as uart, (logs / 'mboot-stderr.log').open('wb') as err:
            try:
                result = subprocess.run(cmd, stdin=subprocess.DEVNULL, stdout=uart, stderr=err, timeout=a.seconds, preexec_fn=limit_output, env=env)
                print(f'QEMU exit status: {result.returncode}')
                if result.returncode == -25:
                    print('Output limit reached; inspect the first failure in the trace.')
                if result.returncode:
                    raise SystemExit(result.returncode)
            except subprocess.TimeoutExpired:
                print('Trace time limit reached (not proof of boot success).')
    print('Local logs: logs/mboot-{uart,trace,stderr}.log')


if __name__ == '__main__':
    main()
