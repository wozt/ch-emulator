#!/usr/bin/env python3
"""Synthetic AArch64 architectural probe: compare virt vs ch-emulator-m7322.

Builds tests/arch_probe.S twice (once per machine memory map), runs it
bare-metal on each QEMU machine, reads the result area back through the
monitor `xp` command and prints a field-by-field comparison.

The probe stores its results at RES_BASE (machine dependent) and records
every synchronous exception (ESR/FAR/ELR/SPSR) in a rotating log. The
comparison separates real architectural divergences from expected memory
map / machine configuration differences.

Usage:
    tools/arch_probe.py            # build + run both, compare
    tools/arch_probe.py --dump     # also dump raw result areas
"""
import argparse
import os
from pathlib import Path
import re
import socket
import struct
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
PROBE_S = ROOT / 'tests' / 'arch_probe.S'
QEMU = ROOT / 'build' / 'qemu' / 'qemu-system-aarch64'

CROSS = 'aarch64-linux-gnu-'

# name -> (offset, size, kind). kind 'x'=hex64 'w'=hex32 's'=string.
FIELDS = [
    ('MAGIC',      0x000, 8, 'x'),
    ('MIDR',       0x008, 8, 'x'),
    ('MPIDR',      0x010, 8, 'x'),
    ('ID_AA64PFR0',0x018, 8, 'x'),
    ('ID_AA64PFR1',0x020, 8, 'x'),
    ('ID_AA64DFR0',0x028, 8, 'x'),
    ('ID_AA64ISAR0',0x030,8, 'x'),
    ('ID_AA64MMFR0',0x038,8, 'x'),
    ('ID_AA64MMFR1',0x040,8, 'x'),
    ('SCTLR_EL1',  0x048, 8, 'x'),
    ('ACTLR_EL1',  0x050, 8, 'x'),
    ('TCR_EL1',    0x058, 8, 'x'),
    ('MAIR_EL1',   0x060, 8, 'x'),
    ('TTBR0_EL1',  0x068, 8, 'x'),
    ('TTBR1_EL1',  0x070, 8, 'x'),
    ('CNTFRQ_EL0', 0x078, 8, 'x'),
    ('CNTPCT_EL0', 0x080, 8, 'x'),
    ('CNTVCT_EL0', 0x088, 8, 'x'),
    ('EXC_ESR',    0x090, 8, 'x'),
    ('EXC_FAR',    0x098, 8, 'x'),
    ('EXC_ELR',    0x0A0, 8, 'x'),
    ('EXC_SPSR',   0x0A8, 8, 'x'),
    ('EXCL',       0x0B0, 8, 'x'),
    ('GICD_CTLR',  0x0C0, 8, 'x'),
    ('GICD_TYPER', 0x0C8, 8, 'x'),
    ('GICC_CTLR',  0x0D0, 8, 'x'),
    ('FLAGS',      0x0D8, 8, 'x'),
    ('DIAG0',      0x0F0, 8, 'x'),
    ('DIAG1',      0x0F8, 8, 'x'),
    ('DIAG2',      0x100, 8, 'x'),
    ('DIAG3',      0x108, 8, 'x'),
    ('CUR_EL',     0x118, 8, 'x'),
    ('EXC_COUNT',  0x130, 8, 'x'),
]

# Fields whose values legitimately differ between the two machines for
# configuration reasons rather than architectural divergence.
EXPECTED_DIFF = {
    'ID_AA64PFR0': 'virt clears the EL2 field: virt.c forces has_el2=false '
                   'under TCG; ch keeps EL2, matching bare A55 silicon.',
    'GICD_TYPER':  'GIC size config: ch uses num-irq=256, virt defaults to '
                   'a larger GIC.',
    'CNTPCT_EL0':  'architectural counter reads the host clock; values '
                   'differ run-to-run, only monotonicity matters.',
    'CNTVCT_EL0':  'same as CNTPCT_EL0.',
    'EXC_ELR':     'probe is linked at a different load address per machine '
                   '(0x40200000 vs 0x40000000); ELR is a code address.',
    'DIAG1':       'HCR_EL2.RW readback: ch records the bit it set for the '
                   'EL3->EL1 eret, virt reads 0 (write not visible). Both '
                   'reach EL1/AArch64 identically.',
    'DIAG3':       'ELR_EL3 diagnostic: same load-address difference as '
                   'EXC_ELR.',
}

SMP_PROBE_S = ROOT / 'tests' / 'smp_probe.S'

# ---------------------------------------------------------------- AArch32 --
PROBE32_S = ROOT / 'tests' / 'arch_probe32.S'
SHIM32_S = ROOT / 'tests' / 'arch32_shim.S'
CROSS32 = 'arm-linux-gnueabihf-'

# AArch32 result slots: 32-bit words at RES_BASE. The probe is stackless in
# its exception handlers and records a per-address DFAR table plus the last
# exception's DFSR/DFAR/IFSR/LR/SPSR for post-run inspection.
FIELDS32 = [
    ('MAGIC',      0x00),
    ('CPSR',       0x04),
    ('MIDR',       0x08),
    ('MPIDR',      0x0C),
    ('ID_PFR0',    0x10),
    ('ID_PFR1',    0x14),
    ('ID_DFR0',    0x18),
    ('ID_AFR0',    0x1C),
    ('ID_MMFR0',   0x20),
    ('ID_MMFR1',   0x24),
    ('ID_MMFR2',   0x28),
    ('ID_MMFR3',   0x2C),
    ('ID_ISAR0',   0x30),
    ('ID_ISAR1',   0x34),
    ('ID_ISAR2',   0x38),
    ('ID_ISAR3',   0x3C),
    ('SCTLR',      0x40),
    ('ACTLR',      0x44),
    ('CNTFRQ',     0x48),
    ('FLAG_ABORT', 0x4C),
    ('FLAG_SVC',   0x50),
    ('EXCL_STXR',  0x54),
    ('EXCL_MEM',   0x58),
    ('EXCL_LDXR',  0x5C),
    ('GICD_CTLR',  0x60),
    ('GICD_TYPER', 0x64),
    ('GICC_CTLR',  0x68),
    ('EXC_COUNT',  0x6C),
]

# LAST_DFSR/DFAR/IFSR/LR/SPSR live at 0x70..0x80 and the per-address DFAR
# table at 0x84..0x98; they are printed as detail, not compared field-by-field
# (they encode machine-specific fault addresses and load addresses).
A32_DETAIL = [
    ('LAST_DFSR',  0x70), ('LAST_DFAR', 0x74), ('LAST_IFSR', 0x78),
    ('LAST_LR',    0x7C), ('LAST_SPSR', 0x80),
]
A32_ABORT_TABLE = [0xf0000000, 0xe0000000, 0x10000000, 0xdead0000, 0xdeadbeef]

EXPECTED_DIFF32 = {
    'CPSR': 'entry CPSR keeps mode=SVC, ARM state (T=0) and DAIF masked on '
            'both; only residual NZCV/IT flag bits from reset differ.',
    'ID_PFR1': 'ID_PFR1.VIRTUALIZATION[15:12]: virt clears EL2 under TCG '
               '(has_el2=false, cpu.c); ch keeps EL2 like bare A55 silicon. '
               'Same root cause as AArch64 ID_AA64PFR0.EL2.',
    'GICD_TYPER': 'GIC size config: ch uses num-irq=256, virt defaults to a '
                  'larger GIC.',
}

MACHINES32 = {
    'virt': {
        'args': ['-M', 'virt,secure=on,gic-version=2', '-cpu', 'cortex-a55',
                 '-smp', '1', '-m', '1024'],
        'defines': {'GICD_BASE': '0x08000000', 'GICC_BASE': '0x08010000',
                    'RES_BASE': '0x70000000', 'STACK_TOP': '0x5ff00000'},
        # virt resets at EL3/AArch64; a tiny shim ERETs into AArch32 SVC/EL1.
        'shim': {'text': '0x40200000', 'probe_addr': '0x40201000',
                 'load': '0x40200000'},
        'text': '0x40201000', 'load': '0x40200000', 'res': 0x70000000,
        'env': {},
    },
    'ch-m7322': {
        'args': ['-M', 'ch-emulator-m7322', '-accel', 'tcg',
                 '-smp', '1', '-m', '1024'],
        'defines': {'GICD_BASE': '0x16001000', 'GICC_BASE': '0x16002000',
                    'RES_BASE': '0x50000000', 'STACK_TOP': '0x5ff00000'},
        # Default reset is already AArch32 SVC/EL1 = the real firmware path;
        # do NOT set CH_AARCH64_RESET here.
        'text': '0x40000000', 'load': '0x40000000', 'res': 0x50000000,
        'env': {},
    },
}

MACHINES = {
    'virt': {
        'args': ['-M', 'virt,secure=on,gic-version=2', '-cpu', 'cortex-a55',
                 '-smp', '1', '-m', '1024'],
        'defines': {'GICD_BASE': '0x08000000', 'GICC_BASE': '0x08010000',
                    'RES_BASE': '0x70000000'},
        'smp_defines': {'RES_BASE': '0x70000000',
                        'STACK_TOP': '0x70010000', 'SMP_INDEX_SHIFT': '0'},
        'text': '0x40200000', 'res': 0x70000000,
        'env': {},
    },
    'ch-m7322': {
        'args': ['-M', 'ch-emulator-m7322', '-accel', 'tcg',
                 '-smp', '1', '-m', '1024'],
        'defines': {'GICD_BASE': '0x16001000', 'GICC_BASE': '0x16002000',
                    'RES_BASE': '0x50000000', 'STACK_TOP': '0x5ff00000'},
        'smp_defines': {'RES_BASE': '0x50000000',
                        'STACK_TOP': '0x5ff00000', 'SMP_INDEX_SHIFT': '8'},
        'text': '0x40000000', 'res': 0x50000000,
        # CH_AARCH64_RESET keeps the AArch64 reset state so the probe can
        # run; the stock firmware path needs the AArch32 reset instead.
        'env': {'CH_AARCH64_RESET': '1'},
    },
}


def build_probe(name, cfg, tmp, smp=False):
    src = SMP_PROBE_S if smp else PROBE_S
    defines = cfg['smp_defines'] if smp else cfg['defines']
    defines = ' '.join(f'-D{k}={v}' for k, v in defines.items())
    obj = tmp / f'{name}{"-smp" if smp else ""}.o'
    elf = tmp / f'{name}{"-smp" if smp else ""}.elf'
    bin_ = tmp / f'{name}{"-smp" if smp else ""}.bin'
    cc = [f'{CROSS}gcc', '-nostdlib', '-ffreestanding', '-mgeneral-regs-only']
    subprocess.run(cc + defines.split() + ['-c', str(src), '-o', str(obj)],
                   check=True)
    subprocess.run([f'{CROSS}ld', f'-Ttext={cfg["text"]}', '-o', str(elf),
                    str(obj)], check=True)
    subprocess.run([f'{CROSS}objcopy', '-O', 'binary', str(elf), str(bin_)],
                   check=True)
    return bin_


def monitor_read(sock_path, addr, size):
    """Read `size` bytes at guest-physical `addr` via monitor `xp`."""
    s = socket.socket(socket.AF_UNIX)
    s.connect(str(sock_path))
    s.settimeout(5)
    # drain banner
    try:
        s.recv(65536)
    except socket.timeout:
        pass
    cmd = f'xp /{size // 8}gx 0x{addr:x}\n'
    s.send(cmd.encode())
    time.sleep(0.5)
    s.setblocking(False)
    out = b''
    try:
        while True:
            chunk = s.recv(65536)
            if not chunk:
                break
            out += chunk
    except (BlockingIOError, socket.timeout):
        pass
    s.close()
    text = out.decode(errors='replace')
    mem = {}
    for line in text.splitlines():
        m = re.match(r'([0-9a-f]{16}):\s+(.+)', line.strip())
        if not m:
            continue
        base = int(m.group(1), 16)
        vals = re.findall(r'0x([0-9a-fA-F]+)', m.group(2))
        for i, v in enumerate(vals):
            mem[base + i * 8] = int(v, 16)
    return mem


def monitor_read32(sock_path, addr, nwords):
    """Read `nwords` 32-bit words at guest-physical `addr` via `xp /Nwx`."""
    s = socket.socket(socket.AF_UNIX)
    s.connect(str(sock_path))
    s.settimeout(5)
    try:
        s.recv(65536)
    except socket.timeout:
        pass
    cmd = f'xp /{nwords}wx 0x{addr:x}\n'
    s.send(cmd.encode())
    time.sleep(0.5)
    s.setblocking(False)
    out = b''
    try:
        while True:
            chunk = s.recv(65536)
            if not chunk:
                break
            out += chunk
    except (BlockingIOError, socket.timeout):
        pass
    s.close()
    text = out.decode(errors='replace')
    mem = {}
    for line in text.splitlines():
        m = re.match(r'([0-9a-f]{16}):\s+(.+)', line.strip())
        if not m:
            continue
        base = int(m.group(1), 16)
        vals = re.findall(r'0x([0-9a-fA-F]+)', m.group(2))
        for i, v in enumerate(vals):
            mem[base + i * 4] = int(v, 16) & 0xffffffff
    return mem


def run_smp(name, cfg, ncpu, tmp):
    """Run smp_probe.S on `ncpu` cores; return {slot_index: (magic,mpidr)}."""
    binary = build_probe(name, cfg, tmp, smp=True)
    sock = tmp / f'mon-smp-{name}.sock'
    env = dict(os.environ)
    env.update(cfg['env'])
    args = list(cfg['args'])
    # replace the -smp 1 placeholder with the requested count
    args[args.index('-smp') + 1] = str(ncpu)
    loaders = []
    for cpu in range(ncpu):
        loaders += ['-device',
                    f'loader,file={binary},addr={cfg["text"]},'
                    f'cpu-num={cpu},force-raw=on']
    cmd = [str(QEMU), *args, '-display', 'none', '-serial', 'none',
           '-monitor', f'unix:{sock},server,nowait', '-nic', 'none',
           '-no-reboot', *loaders]
    proc = subprocess.Popen(cmd, env=env, stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL)
    res = cfg['res']
    found = {}
    deadline = time.time() + 40
    try:
        while time.time() < deadline and len(found) < ncpu:
            if proc.poll() is not None:
                break
            try:
                for i in range(ncpu):
                    slot = res + i * 0x100
                    mem = monitor_read(sock, slot, 0x20)
                    magic = mem.get(slot, 0) & 0xffffffff
                    mpidr = mem.get(slot + 8, 0)
                    if magic == 0x4d505053 and mpidr:
                        found[i] = (magic, mpidr)
            except (FileNotFoundError, ConnectionRefusedError,
                    socket.timeout, OSError):
                pass
            if len(found) < ncpu:
                time.sleep(0.7)
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
    return found


def run_machine(name, cfg, tmp):
    binary = build_probe(name, cfg, tmp)
    sock = tmp / f'mon-{name}.sock'
    env = dict(os.environ)
    env.update(cfg['env'])
    cmd = [str(QEMU), *cfg['args'], '-display', 'none', '-serial', 'none',
           '-monitor', f'unix:{sock},server,nowait', '-nic', 'none',
           '-no-reboot',
           '-device', f'loader,file={binary},addr={cfg["text"]},'
                      f'cpu-num=0,force-raw=on']
    proc = subprocess.Popen(cmd, env=env,
                            stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL)
    res = cfg['res']
    mem = {}
    deadline = time.time() + 40
    try:
        while time.time() < deadline:
            if proc.poll() is not None:
                break
            try:
                mem = monitor_read(sock, res, 0x200)
            except (FileNotFoundError, ConnectionRefusedError,
                    socket.timeout, OSError):
                time.sleep(0.5)
                continue
            if mem.get(res, 0) == 0x4f4f5052:
                break
            time.sleep(0.5)
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
    return mem, res


def build_probe32(name, cfg, tmp):
    """Build the AArch32 probe; for virt also build+merge the AArch64 shim.

    Returns the path of the single raw image to hand to `-device loader`.
    """
    defines = ' '.join(f'-D{k}={v}' for k, v in cfg['defines'].items())
    obj = tmp / f'{name}-a32.o'
    elf = tmp / f'{name}-a32.elf'
    bin_ = tmp / f'{name}-a32.bin'
    cc = [f'{CROSS32}gcc', '-nostdlib', '-ffreestanding', '-march=armv8-a',
          '-marm', '-mfpu=vfpv4']
    subprocess.run(cc + defines.split() + ['-c', str(PROBE32_S), '-o',
                   str(obj)], check=True)
    subprocess.run([f'{CROSS32}ld', f'-Ttext={cfg["text"]}', '-o', str(elf),
                    str(obj)], check=True)
    subprocess.run([f'{CROSS32}objcopy', '-O', 'binary', str(elf), str(bin_)],
                   check=True)

    shim = cfg.get('shim')
    if not shim:
        return bin_

    # virt: prepend an AArch64 EL3 shim that ERETs into the AArch32 probe.
    shim_obj = tmp / f'{name}-shim.o'
    shim_elf = tmp / f'{name}-shim.elf'
    shim_bin = tmp / f'{name}-shim.bin'
    subprocess.run(['aarch64-linux-gnu-gcc', '-nostdlib', '-ffreestanding',
                    '-mgeneral-regs-only', f'-DPROBE_ADDR={shim["probe_addr"]}',
                    '-c', str(SHIM32_S), '-o', str(shim_obj)], check=True)
    subprocess.run(['aarch64-linux-gnu-ld', f'-Ttext={shim["text"]}',
                    '-o', str(shim_elf), str(shim_obj)], check=True)
    subprocess.run(['aarch64-linux-gnu-objcopy', '-O', 'binary',
                    str(shim_elf), str(shim_bin)], check=True)

    # Merge: shim at load+0, probe at load+0x1000 (= probe_addr - load).
    probe_off = int(cfg['text'], 16) - int(cfg['load'], 16)
    shim_data = shim_bin.read_bytes()
    probe_data = bin_.read_bytes()
    image = bytearray(probe_off + len(probe_data))
    image[:len(shim_data)] = shim_data
    image[probe_off:probe_off + len(probe_data)] = probe_data
    merged = tmp / f'{name}-a32-merged.bin'
    merged.write_bytes(image)
    return merged


def run_machine32(name, cfg, tmp):
    binary = build_probe32(name, cfg, tmp)
    sock = tmp / f'mon-{name}-a32.sock'
    env = dict(os.environ)
    env.update(cfg['env'])
    cmd = [str(QEMU), *cfg['args'], '-display', 'none', '-serial', 'none',
           '-monitor', f'unix:{sock},server,nowait', '-nic', 'none',
           '-no-reboot',
           '-device', f'loader,file={binary},addr={cfg["load"]},'
                      f'cpu-num=0,force-raw=on']
    proc = subprocess.Popen(cmd, env=env,
                            stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL)
    res = cfg['res']
    mem = {}
    deadline = time.time() + 40
    try:
        while time.time() < deadline:
            if proc.poll() is not None:
                break
            try:
                # 0x28 words = res..res+0xA0: covers FIELDS32 plus the
                # LAST_* slots (0x70) and the per-address DFAR table (0x84).
                mem = monitor_read32(sock, res, 0x28)
            except (FileNotFoundError, ConnectionRefusedError,
                    socket.timeout, OSError):
                time.sleep(0.5)
                continue
            if mem.get(res, 0) == 0x4f4f5032:
                break
            time.sleep(0.5)
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
    return mem, res


def field_value(mem, res, off, size):
    if size == 8:
        return mem.get(res + off, 0)
    return mem.get(res + off, 0) & 0xffffffff


def exc_log(mem, res):
    """Return list of (esr, far, elr, spsr) from the rotating log."""
    count = mem.get(res + 0x130, 0)
    out = []
    for i in range(min(count, 4)):
        base = res + 0x140 + i * 0x20
        out.append(tuple(mem.get(base + 8 * j, 0) for j in range(4)))
    return count, out


def run_a32(args):
    """Build+run the AArch32 probe on both machines and compare."""
    results = {}
    with tempfile.TemporaryDirectory(prefix='arch-probe32-') as t:
        tmp = Path(t)
        for name, cfg in MACHINES32.items():
            mem, res = run_machine32(name, cfg, tmp)
            results[name] = (mem, res)

    names = list(MACHINES32)
    print(f'AArch32 probe (SVC/EL1, real firmware reset path):')
    print(f'{"field":<14} ' + ' '.join(f'{n:>18}' for n in names)
          + '   match')
    print('-' * (16 + 20 * len(names)))
    diffs = []
    for fname, off in FIELDS32:
        vals = []
        for n in names:
            mem, res = results[n]
            vals.append(mem.get(res + off, 0) & 0xffffffff)
        same = len(set(vals)) == 1
        if not same:
            diffs.append(fname)
        cells = ' '.join(f'0x{v:08x}' for v in vals)
        tag = 'OK' if same else ('DIFF*' if fname in EXPECTED_DIFF32 else 'DIFF!')
        print(f'{fname:<14} {cells}   {tag}')

    print()
    for n in names:
        mem, res = results[n]
        print(f'[{n}] exception detail:')
        for fname, off in A32_DETAIL:
            print(f'    {fname:<10} = 0x{mem.get(res + off, 0):08x}')
        print('    abort DFAR per probed address:')
        for i, addr in enumerate(A32_ABORT_TABLE):
            dfar = mem.get(res + 0x84 + i * 4, 0)
            note = ''
            if dfar == 0:
                note = '(no fault)'
            elif dfar == addr:
                note = '(faulted)'
            print(f'      0x{addr:08x} -> DFAR=0x{dfar:08x} {note}')

    unexpected = [d for d in diffs if d not in EXPECTED_DIFF32]
    if unexpected:
        print(f'\nUNEXPECTED divergence(s): {", ".join(unexpected)}')
        print('These fields differ for reasons not covered by EXPECTED_DIFF32;')
        print('investigate before trusting the machine model.')
        sys.exit(1)
    elif diffs:
        print(f'\n{len(diffs)} field(s) differ, all explained by machine')
        print('configuration (DIFF*). No unexpected architectural divergence.')
        for d in diffs:
            print(f'  {d}: {EXPECTED_DIFF32[d]}')
    else:
        print('\nAll compared fields identical.')


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--dump', action='store_true',
                    help='dump raw 0x200-byte result areas')
    ap.add_argument('--smp', type=int, metavar='N', default=0,
                    help='also run the SMP probe on N cores per machine')
    ap.add_argument('--a32', action='store_true',
                    help='run the AArch32 probe (real firmware boot path) '
                         'instead of the AArch64 one')
    args = ap.parse_args()

    if not QEMU.exists():
        raise SystemExit(f'QEMU binary not found: {QEMU} (run tools/build.py)')

    if args.smp:
        ncpu = args.smp
        print(f'SMP probe on {ncpu} cores:')
        print(f'{"machine":<10} {"slot":>4} {"MPIDR":>18}  note')
        for name, cfg in MACHINES.items():
            found = run_smp(name, cfg, ncpu, Path(tempfile.mkdtemp(
                prefix=f'arch-smp-{name}-')))
            for i in range(ncpu):
                if i in found:
                    magic, mpidr = found[i]
                    print(f'{name:<10} {i:>4} 0x{mpidr:016x}  ran')
                else:
                    print(f'{name:<10} {i:>4} {"-":>18}  MISSING')
            missing = ncpu - len(found)
            if missing:
                print(f'  -> {missing} core(s) did not report on {name}')
        return

    if args.a32:
        return run_a32(args)

    results = {}
    with tempfile.TemporaryDirectory(prefix='arch-probe-') as t:
        tmp = Path(t)
        for name, cfg in MACHINES.items():
            mem, res = run_machine(name, cfg, tmp)
            results[name] = (mem, res)

    names = list(MACHINES)
    print(f'{"field":<14} ' + ' '.join(f'{n:>18}' for n in names)
          + '   match')
    print('-' * (16 + 20 * len(names)))
    diffs = []
    for fname, off, size, kind in FIELDS:
        vals = []
        for n in names:
            mem, res = results[n]
            vals.append(field_value(mem, res, off, size))
        same = len(set(vals)) == 1
        if not same:
            diffs.append(fname)
        cells = ' '.join(f'0x{v:0{size*2}x}' for v in vals)
        tag = 'OK' if same else ('DIFF*' if fname in EXPECTED_DIFF else 'DIFF!')
        print(f'{fname:<14} {cells}   {tag}')

    print()
    for n in names:
        mem, res = results[n]
        count, log = exc_log(mem, res)
        print(f'[{n}] exceptions={count}')
        for i, (esr, far, elr, spsr) in enumerate(log):
            print(f'    #{i+1} ESR=0x{esr:08x} FAR=0x{far:08x} '
                  f'ELR=0x{elr:08x} SPSR=0x{spsr:08x}')

    if args.dump:
        for n in names:
            mem, res = results[n]
            print(f'\n--- {n} raw @0x{res:x} ---')
            for off in range(0, 0x200, 16):
                a = res + off
                v0 = mem.get(a, 0)
                v1 = mem.get(a + 8, 0)
                print(f'{a:016x}: {v1:016x} {v0:016x}')

    unexpected = [d for d in diffs if d not in EXPECTED_DIFF]
    if unexpected:
        print(f'\nUNEXPECTED divergence(s): {", ".join(unexpected)}')
        print('These fields differ for reasons not covered by EXPECTED_DIFF;')
        print('investigate before trusting the machine model.')
        sys.exit(1)
    elif diffs:
        print(f'\n{len(diffs)} field(s) differ, all explained by machine')
        print('configuration (DIFF*). No unexpected architectural divergence.')
        for d in diffs:
            print(f'  {d}: {EXPECTED_DIFF[d]}')
    else:
        print('\nAll compared fields identical.')


if __name__ == '__main__':
    main()
