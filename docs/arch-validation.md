# Architectural validation — ch-emulator-m7322 vs QEMU `virt`

Synthetic, firmware-independent validation of the Cortex-A55 CPU model and
the machine exception/memory behaviour. The reference machine is stock QEMU
`virt,secure=on,gic-version=2 -cpu cortex-a55` (the same CPU model our
emulator exposes). No manufacturer firmware, keys or assertions are
involved; the probe is a bare-metal AArch64 payload we wrote ourselves.

## Probe

`tests/arch_probe.S` — freestanding AArch64 binary, entered at EL1 with the
MMU off. It drops from whatever exception level the machine resets into
(EL3 on `virt` with `secure=on`, AArch32-forced on ch unless
`CH_AARCH64_RESET=1`) down to EL1/AArch64 by setting `SCR_EL3.RW` /
`HCR_EL2.RW` and returning with `SPSR=0x3c5` (EL1h, AArch64). It then:

- dumps ID registers (`MIDR`, `MPIDR`, `ID_AA64PFR0/1`, `DFR0`, `ISAR0`,
  `MMFR0/1`);
- reads EL1 system registers (`SCTLR`, `ACTLR`, `TCR`, `MAIR`, `TTBR0/1`);
- reads the generic timer (`CNTFRQ`, `CNTPCT`, `CNTVCT`);
- probes a table of addresses for data-abort behaviour (unmapped vs
  mapped), recording `ESR`/`FAR`/`ELR`/`SPSR` for every synchronous
  exception in a rotating log;
- issues `svc #0` (SVC64) and tests `ldxr`/`stxr` exclusives;
- reads GICv2 registers (`GICD_CTLR`, `GICD_TYPER`, `GICC_CTLR`).

Results are stored at a machine-specific `RES_BASE` and read back through
the QEMU monitor `xp` command — no UART, no OS.

## Runner

`tools/arch_probe.py` builds the probe once per machine memory map, runs it
on both machines and prints a field-by-field comparison. Differences that
are explained by machine configuration (not architecture) are annotated
`DIFF*`; anything else is `DIFF!` and fails the run.

```
$ tools/arch_probe.py
```

## Observed results (this run)

All architectural fields are identical between `virt` and `ch-m7322`:

- `MIDR = 0x412fd050`, `MPIDR = 0x80000000`, `CNTFRQ = 0x3b9aca0` (62.5 MHz);
- `ID_AA64PFR1/DFR0/ISAR0/MMFR0/MMFR1` identical;
- exception handling identical: 5 synchronous exceptions each, same `ESR`
  values (`0x96000010` translation fault, `0x96000021` alignment fault,
  `0x56000000` SVC64), `FAR` correctly reporting the faulting address,
  `ELR`/`SPSR` consistent;
- exclusives: `ldxr`/`stxr` return correct values, store status 0;
- `GICC_CTLR = 0x3ff`, `SCTLR_EL1`, flags — identical.

### Explained differences (`DIFF*`)

| Field | virt | ch-m7322 | Reason |
|---|---|---|---|
| `ID_AA64PFR0` | `0x10112022` | `0x10112222` | `virt.c` clears the EL2 field under TCG (`has_el2=false`); ch keeps EL2, matching bare A55 silicon. virt-side config artifact, not a ch bug. |
| `GICD_TYPER` | `0x408` | `0x7` | GIC size: ch uses `num-irq=256`, virt defaults larger. Both valid GICv2. |
| `CNTPCT/CNTVCT` | differ | differ | architectural counter reads the host clock; only monotonicity matters. |
| `EXC_ELR`, `DIAG3` | `0x40200…` | `0x40000…` | probe linked at a different load address per machine; ELR is a code address. |
| `DIAG1` (HCR_EL2) | `0` | `0x80000000` | ch records the `HCR_EL2.RW` bit it set for the EL3→EL1 `eret`; virt reads 0. Both reach EL1/AArch64. |

### Data-abort coverage (per-address)

The probe's address table confirms both machines fault correctly on truly
unmapped addresses and return bus values on mapped ones:

- `0xf0000000`, `0xe0000000` — unmapped on both → data abort, `FAR` exact.
- `0x10000000` — unmapped on ch → abort; mapped on virt → no fault.
- `0xdead0000`, `0xdeadbeef` — **inside the ch MIU1 bank**
  (`0xA0000000`–`0xE0000000`, 1 GiB) → valid zeroed RAM, no abort;
  unmapped on virt → abort (`0xdeadbeef` also raises an alignment fault
  because the 64-bit load is unaligned).

> **Note on `0xdead0000`:** an earlier iteration of this probe appeared to
> show ch "not faulting" on `0xdead0000`. That was a test artifact on two
> counts: (1) the exception handler clobbered the loop's caller-saved
> registers, corrupting the multi-address iteration; (2) `0xdead0000`
> genuinely lies inside ch's MIU1 RAM window, so a read correctly returns
> 0. Fixed by moving the loop state to callee-saved registers and choosing
> test addresses outside every mapped region. No emulator change was
> needed — the behaviour was architecturally correct all along.

## SMP probe

`tests/smp_probe.S` — each core drops to EL1/AArch64, reads `MPIDR_EL1`,
computes a private result slot from its affinity index and stores
`magic + MPIDR + slot + CNTVCT`, then halts. `tools/arch_probe.py --smp N`
loads it on N cores (one `loader` device per `cpu-num`) and reports which
cores reported.

Observed on `-smp 4` (all four cores ran and reported a distinct MPIDR):

| core | virt MPIDR | ch-m7322 MPIDR |
|---|---|---|
| 0 | `0x80000000` | `0x80000000` |
| 1 | `0x80000001` | `0x80000100` |
| 2 | `0x80000002` | `0x80000200` |
| 3 | `0x80000003` | `0x80000300` |

Both machines give four distinct cores with correct per-CPU context
isolation. The **MPIDR encoding differs by design**: QEMU `virt` (GICv2)
puts the core index in the low bits, while the M7322 — like the SBoot
boot path, which routes secondaries via `MPIDR` bits `[9:8]` — carries it
in affinity bits `[15:8]`. ch-m7322's `i << 8` affinity matches the
firmware's expectation; this is a hardware-faithful difference, not a
defect.

## Coverage and limitations

Covered and validated against `virt`: CPU ID space, EL1 system registers,
generic timer, exception entry/return (data abort, SVC64, alignment),
exclusive load/store, GICv2 distributor+CPU registers, and 4-core SMP
boot with distinct per-core MPIDR/context.

Not yet covered by these probes:

- **AArch32 execution** — the TV runs AArch32 Linux; a separate AArch32
  probe (different vector table, `SPSR`/`PSTATE` mode bits, `IFSR`/`DFSR`
  instead of `ESR`) is still to be written.
- **GICv2 interrupt delivery** end-to-end (the probe only reads registers;
  it does not raise/acknowledge a real SPI).
- **Timer interrupts** (the probe reads counters, not `CNTP_CTL`/IRQ).

## Files

- `tests/arch_probe.S` — single-core AArch64 probe (build commands in its header).
- `tests/smp_probe.S` — per-core SMP/MPIDR probe.
- `tools/arch_probe.py` — reproducible build/run/compare runner
  (`--smp N` adds the SMP check).
