#!/usr/bin/env python3
"""Prepare an isolated QEMU checkout and build the local overlay."""
import argparse
import hashlib
import os
import re
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'vendor/qemu'
BUILD = ROOT / 'build/qemu'
TAG = 'v9.2.4'
URL = 'https://gitlab.com/qemu-project/qemu.git'
BOARD_SOURCES = ('ch_emulator.c', 'ch_fcie.c', 'ch_crypto.c',
                 'ch_xiu.c', 'ch_timer.c', 'ch_display.c', 'ch_ge.c', 'ch_jpeg.c', 'ch_mali.c', 'ch_m7322.c',
                 'ch_gpuhost.c')
LINE = ("arm_ss.add(when: 'CONFIG_PL011', if_true: files(%s))\n"
        % ', '.join(repr(s) for s in BOARD_SOURCES))
ANCHOR = "hw_arch += {'arm': arm_ss}"
LEGACY_LINE = ("arm_ss.add(when: 'CONFIG_PL011', if_true: files('ch_emulator.c'))\n")

# Integrated GPU bridge host server (see qemu-overlay/hw/arm/ch_gpuhost.c).
# The server core is copied verbatim from gpu-bridge/ into the vendor tree;
# when Mesa EGL/GLES development files are missing a stub keeps the machine
# buildable and guest EGL simply never works, exactly like a missing server.
GPU_SNIP = """ch_gpu_egl_dep = dependency('egl', required: false)
ch_gpu_gles_dep = dependency('glesv2', required: false)
if ch_gpu_egl_dep.found() and ch_gpu_gles_dep.found()
  arm_ss.add(when: 'CONFIG_PL011', if_true: files('ch_gpuhost_server.c'))
  arm_ss.add(ch_gpu_egl_dep, ch_gpu_gles_dep)
else
  arm_ss.add(when: 'CONFIG_PL011', if_true: files('ch_gpuhost_stub.c'))
endif
"""

OVERLAY_DIR = ROOT / 'qemu-overlay/hw/arm'
CORE_PATCH = ROOT / 'qemu-overlay/patches/ch-core.patch'


def run(*cmd, cwd=None, env=None):
    subprocess.run(cmd, cwd=cwd, check=True, env=env)


def install_overlay(source, overlay_dir):
    meson = source / 'hw/arm/meson.build'
    original = meson.read_text()
    # Overlay migrations can add source files to the generated board line.
    # Remove earlier generated ch-emulator entries before validating and
    # inserting the current one; unrelated upstream entries are left intact.
    generated = re.findall(
        r"arm_ss\.add\(when: 'CONFIG_PL011', if_true: files\('ch_emulator\.c'[^\n]*\)\)\n",
        original)
    for entry in generated:
        original = original.replace(entry, '', 1)
    if original.count(ANCHOR) != 1 or original.count(LINE) > 1:
        raise RuntimeError('Unexpected QEMU arm Meson layout; refusing modification')
    allowed = {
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
        "43aa62978d3ed465fee68dfafdb63a327839d111ac31325ba78d35fbb2464ce8",
        "7d56be9149f5beb2ce0c9a966f2a81771cead327e5ff99ac048c233fabb5280e",
        "6741a773149cf58595e42ce5bd75314c2735ea74ba4811aa1d63fa76bbe65dfe",
        "cf4446ea386758facefda437cf831cbcffab2c72cfc5af6c2014d5e13c5e12bc",
        "42fe374732acb1992f0fb71f1b5cfde0ae76f594a0ed7403f2ec524379b14307",
        "314d994a54b8ca8a90969a8f0133d7b408a81746ab74f8d85448070b7679bbea",
        "e0cfd3003ca02ed7ee6f939663fed499a2b78d0bd231e9eacefabe58cb220f27",
        "f7bd186999e366dc33bacc001e6903f2956ccc902d31fde6b29d8454049fc101",
        "3094f3fc1155981a4bdd24f97433398bb6adfce4978c3fb09a74815e3681e6b6",
        "d332a3326ce0155a826eb7a062206da600cfaa78e715faa72bb72b8cfb3647df",
        "18d271f85059627a431fab4c955778de00da5332a28dab8abf5ac10f1962e014",
        "8a13b61479eae9df41afc677718eef011dd757905e11a0745b990f4c6516a37d",
        "480850f51fb5dec1abd2ac76dfda0e880b7eab87b322436e4063fc1f4721ff4d",
        "61ea68ae67af4bae0be345c1e9b18dd3018511b8b97fc25b48b0b639fbe5647b",
        "a2400bf2e070c6f014582aaf13950d383a1f7252903d01414224e9da15afe750",
        "003a31d54226c3069652f21e2df6e0e49898a9ff103309a91084419903d90dc6",
        "34a2620a8bc10002e9038e172842852b405c4a01a665b5d5c5f1d40604855e66",
        "4c072680cc98ce49a46672cdc300b6cb57d758f5a21a5a53e701954fabaf8c24",
        "2864141687f9a7085ac321a231c54fafd26cd04dfb1da3a473867aa42372eaad",
        "0562623b1eb87fb8510bb673a9c1bf86d1cd7e259b4a8ce61c3eb9053bbc525d",
        "dfc91f54233e7c756c14afe57aa0f4dc43b1f2738ccb722ff6745547583d2c81",
        "b224e7db1a6527c1f290de28c6eb150eae1557c9b4fd62d0bd6d6cb1eee83627",
        "e0b660f4993cfe63e3499766f0e4ba82eb041030cae68b4409e78eb74d7d7711",
        "c39f4d3ca37805dd08693921068e9ca1c7853dab5eed072570d246992b0d481e",
        "1c07ec273f76ad0d5af341047fb61d51c38bd5927f064c01d509d0abdcf04d6e",
        "57883139b52dc31b478f776eb916437fa72d441d4fa6a88e18937e6df7837e8b",
    }
    names = set(BOARD_SOURCES) | {'ch_emulator.h'}
    paths = sorted(overlay_dir.iterdir())
    actual = {path.name for path in paths}

    missing = names - actual
    unexpected = actual - names

    if missing:
        raise RuntimeError(
            'Missing overlay files: ' + ', '.join(sorted(missing))
        )
    if unexpected:
        raise RuntimeError(
            'Unexpected overlay files: ' + ', '.join(sorted(unexpected))
        )

    if 'ch_emulator.c' in original.replace(LINE, '').replace(LEGACY_LINE, ''):
        raise RuntimeError('Conflicting board Meson entry')

    # Stamp of contents this script previously installed; lets iterative
    # rebuilds overwrite our own generated files while still refusing to
    # clobber unknown vendor sources.
    import json
    stamp_path = meson.parent / '.ch-overlay-installed.json'
    try:
        installed = json.loads(stamp_path.read_text())
    except (OSError, ValueError):
        installed = {}

    pending = []

    for path in paths:
        if not path.is_file() or path.is_symlink():
            raise RuntimeError(f'Invalid overlay file: {path}')

        dest = source / 'hw/arm' / path.name
        board = path.read_bytes()

        if dest.exists():
            current = dest.read_bytes()
            if current == board:
                installed[dest.name] = hashlib.sha256(board).hexdigest()
                continue
            digest = hashlib.sha256(current).hexdigest()
            if (digest not in allowed and
                    installed.get(dest.name) != digest):
                raise RuntimeError(
                    f'Conflicting board source: {dest}'
                )

        pending.append((dest, board))

    # Complete validation before writing any file.
    for dest, board in pending:
        dest.write_bytes(board)
        installed[dest.name] = hashlib.sha256(board).hexdigest()
    stamp_path.write_text(json.dumps(installed, indent=1, sort_keys=True) + '\n')

    if LINE not in original:
        meson.write_text(
            original.replace(LEGACY_LINE, '').replace(
                ANCHOR, LINE + ANCHOR
            )
        )

    install_gpu_host(source)


def install_gpu_host(source):
    """Copy the GPU bridge server core into the vendor tree and wire meson.

    The server sources stay single-owned by gpu-bridge/; the copies are
    refreshed on every build so fixes propagate to both the standalone
    binary and the QEMU-integrated server.
    """
    gpu = ROOT / 'gpu-bridge'
    gen = gpu / 'build' / 'generated_ops.h'
    if not gen.exists():
        run('python3', 'gen_gles.py', cwd=gpu)
    arm = source / 'hw/arm'
    copies = (
        (gpu / 'host_server.c', 'ch_gpuhost_server.c'),
        (gpu / 'protocol.h', 'protocol.h'),
        (gen, 'generated_ops.h'),
        (gpu / 'build' / 'generated_host.inc', 'generated_host.inc'),
    )
    for src, name in copies:
        data = src.read_bytes()
        dest = arm / name
        if not dest.exists() or dest.read_bytes() != data:
            dest.write_bytes(data)
    stub = arm / 'ch_gpuhost_stub.c'
    stub_data = (b'/* Fallback when Mesa EGL/GLES development files are missing: '
                 b'the machine still builds, guest EGL never connects. */\n'
                 b'#include <stdint.h>\n'
                 b'int ch_gpu_host_start(uint16_t port)\n'
                 b'{\n    (void)port;\n    return -1;\n}\n')
    if not stub.exists() or stub.read_bytes() != stub_data:
        stub.write_bytes(stub_data)

    meson = arm / 'meson.build'
    text = meson.read_text()
    # Remove the original anchor-adjacent injection if a build placed it
    # there: it collides with the ch-core.patch context. Appending at the
    # end is safe because source sets are mutable objects applied only
    # later, when the target meson files are processed.
    text = text.replace(GPU_SNIP + ANCHOR, ANCHOR)
    if GPU_SNIP not in text:
        if not text.endswith('\n'):
            text += '\n'
        text += '\n' + GPU_SNIP
    meson.write_text(text)


def prepare_local_slirp(source, build):
    """Build the exact libslirp wrap when only the runtime library exists.

    QEMU 9.2 looks up slirp exclusively through pkg-config. Debian systems can
    have libslirp0 installed without the development package, which otherwise
    produces a successful but networkless qemu-system-aarch64 binary.
    """
    probe = subprocess.run(['pkg-config', '--exists', 'slirp'])
    if probe.returncode == 0:
        return None

    wrap = source / 'subprojects/slirp.wrap'
    text = wrap.read_text()
    url = re.search(r'^url\s*=\s*(\S+)', text, re.MULTILINE).group(1)
    revision = re.search(r'^revision\s*=\s*(\S+)', text, re.MULTILINE).group(1)
    checkout = source / 'subprojects/slirp'
    if not checkout.exists():
        run('git', 'clone', '--depth', '1', url, str(checkout))
    head = subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=checkout,
                                   text=True).strip()
    if head != revision:
        run('git', 'fetch', '--depth', '1', 'origin', revision, cwd=checkout)
        run('git', 'checkout', revision, cwd=checkout)

    slirp_build = build / 'libslirp-build'
    prefix = build / 'libslirp-install'
    pc_candidates = sorted(prefix.glob('lib*/**/pkgconfig/slirp.pc'))
    if not pc_candidates:
        if not (slirp_build / 'build.ninja').exists():
            run('meson', 'setup', str(slirp_build), str(checkout),
                '--prefix', str(prefix))
        run('ninja', '-C', str(slirp_build))
        run('meson', 'install', '-C', str(slirp_build))
        pc_candidates = sorted(prefix.glob('lib*/**/pkgconfig/slirp.pc'))
    if not pc_candidates:
        raise RuntimeError('local libslirp build did not produce slirp.pc')
    return pc_candidates[0].parent


def install_core_patch(source, patch_path):
    """Apply surgical edits to upstream QEMU sources (target/arm, system).

    The board overlay only replaces hw/arm files; CPU/sysreg fixes live
    outside it. The patch is stored in the repo so a fresh vendor clone
    can be brought to the same state. Idempotent: skips when already
    applied (reverse check succeeds)."""
    if not patch_path.exists():
        raise RuntimeError(f'Missing core patch: {patch_path}')
    fwd = subprocess.run(['git', 'apply', '--check', str(patch_path)],
                         cwd=source, capture_output=True)
    if fwd.returncode == 0:
        run('git', 'apply', str(patch_path), cwd=source)
        return
    rev = subprocess.run(['git', 'apply', '--check', '--reverse',
                          str(patch_path)], cwd=source, capture_output=True)
    if rev.returncode == 0:
        return
    raise RuntimeError(
        'Core patch does not apply cleanly to vendor/qemu:\n'
        + fwd.stderr.decode(errors='replace'))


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
    install_overlay(SOURCE, OVERLAY_DIR)
    install_core_patch(SOURCE, CORE_PATCH)
    if args.prepare_only:
        return
    BUILD.mkdir(parents=True, exist_ok=True)
    slirp_pkgconfig = prepare_local_slirp(SOURCE, BUILD)
    if not (BUILD / 'build.ninja').exists():
        env = os.environ.copy()
        if slirp_pkgconfig:
            env['PKG_CONFIG_PATH'] = str(slirp_pkgconfig)
        run(str(SOURCE / 'configure'), '--target-list=aarch64-softmmu',
            '--disable-werror', '--disable-docs', cwd=BUILD, env=env)
    run('ninja', cwd=BUILD)
    run(str(BUILD / 'qemu-system-aarch64'), '-machine', 'help')


if __name__ == '__main__':
    main()
