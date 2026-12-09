#!/usr/bin/env python3
"""Prepare an isolated QEMU checkout and build the local overlay."""
import argparse
import hashlib
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'vendor/qemu'
BUILD = ROOT / 'build/qemu'
TAG = 'v9.2.4'
URL = 'https://gitlab.com/qemu-project/qemu.git'
LINE = "arm_ss.add(when: 'CONFIG_PL011', if_true: files('ch_emulator.c'))\n"
ANCHOR = "hw_arch += {'arm': arm_ss}"


def run(*cmd, cwd=None):
    subprocess.run(cmd, cwd=cwd, check=True)


def install_overlay(source, overlay):
    meson = source / 'hw/arm/meson.build'
    dest = source / 'hw/arm/ch_emulator.c'
    original = meson.read_text()
    if original.count(ANCHOR) != 1 or original.count(LINE) > 1:
        raise RuntimeError('Unexpected QEMU arm Meson layout; refusing modification')
    board = overlay.read_bytes()
    if (dest.exists() and dest.read_bytes() != board
            and hashlib.sha256(dest.read_bytes()).hexdigest() not in {
                "97278b25807923c2b672424492e58ce6d4bb716136714f64ad213bafc2458758",
                "88958158cacf635c7fd98326a13e28e132826027e8af69c3558f60e3aee2d9a3",
            }):
        # This checkout is generated, but avoid silently replacing manual edits.
        raise RuntimeError(f'Conflicting board source: {dest}; inspect/remove before reinstall')
    if 'ch_emulator.c' in original.replace(LINE, ''):
        raise RuntimeError('Conflicting board Meson entry')
    if LINE not in original:
        meson.write_text(original.replace(ANCHOR, LINE + ANCHOR))
    dest.write_bytes(board)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--prepare-only', action='store_true')
    args = parser.parse_args()
    if not SOURCE.exists():
        SOURCE.parent.mkdir(parents=True, exist_ok=True)
        run('git', 'clone', '--depth', '1', '--branch', TAG, URL, str(SOURCE))
    head = subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=SOURCE)
    tag = subprocess.check_output(['git', 'rev-parse', TAG + '^{commit}'], cwd=SOURCE)
    if head != tag:
        raise RuntimeError(f'Expected exact checkout {TAG}; refusing overlay')
    install_overlay(SOURCE, ROOT / 'qemu-overlay/hw/arm/ch_emulator.c')
    if args.prepare_only:
        return
    BUILD.mkdir(parents=True, exist_ok=True)
    if not (BUILD / 'build.ninja').exists():
        run(str(SOURCE / 'configure'), '--target-list=aarch64-softmmu',
            '--disable-werror', '--disable-docs', cwd=BUILD)
    run('ninja', cwd=BUILD)
    run(str(BUILD / 'qemu-system-aarch64'), '-machine', 'help')


if __name__ == '__main__':
    main()
