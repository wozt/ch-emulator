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
                "5cba196ebc8e665b961a03122dd10071b539e7738b3f4c7015ebe75116e27afa",
                "ab94eb1daf972e721091d84fbde8d7a9164c4b0a6dde3519c0e7056192ae53fd",
                "f27b21f471cd7ae183f68dd14a03f1e06522dc501023d2e0b50d4d94972a629e",
                "77060b2094e1b02f44ea8b015ead06956c3e5d270e75ddc667d86496cc899d2e",
                "fdadd91a190cde325fa73962c20c72dca39e1017b9fd1f516a6c282b96b95b1b",
                "4dcedce58c944538ce14c4d7edc6ac31c6f9fcce442d76403b7b11c832f316f7",
                "97278b25807923c2b672424492e58ce6d4bb716136714f64ad213bafc2458758",
                "d5e9ff985d4468aca7995458c7ad3c2cd456877d89f7aed7ea4354ef9602d09d",
                "5080f5d58d9d12ac1ca02450908722431c3f58bb403d6ddf04dba4e9aa44625a",
                "88958158cacf635c7fd98326a13e28e132826027e8af69c3558f60e3aee2d9a3",
                "e6e841d0efca0952358999cbb81eced68035d478f7e45bf259397768be0e4f45",
                "3079c70a48f1342f6749222f5abe9ab1bdca83c4386ec0d2404e3d37860bf353",
                "4c5d0a32fa44377126cd27febd809e5bb62b9b06e30f70a2655055b4772f4260",
                "a043fe033f55272e2c5ee264765a570009243b25e9efa64cb5e391c8bc032cff",
                "0bd9e5b2b8439c6848ac707ddb0b47377a0ccf3508c4d3863f1ac1092edcff58",
                "5fe4897fe7d895f07d195fe7de30231c08f1db91c240157df2164f334c22e0be",
                "46bfef6536bb55a801a9b2915f982fbad6d73658cce9d7aeefe9dbb355c6b2ba",
                "3399796193d81c3372fedf8038475c1ab17dbd3bd32d20daee89707a4e98ad51",
                "83c74e7bc889f4a76722641c9f33bd3383ef940308ba31277f8f1e3e518ebd57",
                "13030493cf76082ec4b75cb255d386132090eed9be950358c798dad141614110",
                "d532ce3d84dd08b22013fc5b7be9e4819c6c02964b458ad654f47fa858831768",
                "cae238041bd24b03e5b6d075e101ed46bb2748667d370988e35a3929b6b1323a",
                "9bb74762cd7746210c7fa1aa4daafdb51c0cda775d3102276920fe4e488c1cff",
                "6ed49fe518f41e16511df201f6e440022189723adb942a01a05d9729c03b2577",
                "55868300f59b68882f23e3203182f957b66cb4ebd05c53305d27d74ac6efbd67",
                "304e0cb3e9aaa5e195573dbef8be31c7886c22c95058b4f6eed077830acdb2ab",
                "f3b11d4938e703a5ea687f380f23339897ece7c6d29dad2115a3f3649a9193cd",
                "d3a1a2c1d32fde9f1f561f64feaee0812c3beb7bb7e1ffa5660d9b20cbeff32c",
                "d7279b7e251e29cd83ccf3c1016a737235ad3eb07aa00c7e3753ac7c19fa73e4",
                "cef3a806110cb6bcbd9d1c6b4a32400a0bfa94d5a1e418d4062ba9d45d5cc2d8",
                "0050650e0b3a16c8a27e2cfd1efeab6fa747647071ad9fecb72c9ac5b3868ef3",
                "155c097924dddc9141988632f3768916eb98d3d10941a6236b9d1e93c1a48492",
                "e22793052ec5ce5d189d70876b02d38f41a09b0732adad5ebecfc566ed43252c",
                "aa97dca2643bb98a78597c9636a8659bf2c7108063e18be59caee9c339f2c29b",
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
