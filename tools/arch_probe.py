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


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--dump', action='store_true',
                    help='dump raw 0x200-byte result areas')
    ap.add_argument('--smp', type=int, metavar='N', default=0,
                    help='also run the SMP probe on N cores per machine')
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
