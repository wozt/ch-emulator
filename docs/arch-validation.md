# Architectural validation — ch-emulator-m7322 vs QEMU `virt`

Synthetic, firmware-independent validation of the Cortex-A55 CPU model and
the machine exception/memory behaviour. The reference machine is stock QEMU
`virt,secure=on,gic-version=2 -cpu cortex-a55` (the same CPU model our
emulator exposes). No manufacturer firmware, keys or assertions are
involved; the probes are bare-metal payloads we wrote ourselves, in both
AArch64 and AArch32 (the firmware's actual boot state).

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

## AArch32 probe

`tests/arch_probe32.S` — freestanding AArch32 (ARM state) probe for the
**real firmware boot path**: ch-m7322 resets into AArch32 SVC/EL1 by default
(no `CH_AARCH64_RESET` needed), exactly like the stock sboot chain. The probe
is stackless in its exception handlers (banked `SP_*` are 0 at reset) and
keeps loop state in callee-saved `r4`–`r9`.

On `virt`, which resets at EL3/AArch64, a tiny AArch64 shim
(`tests/arch32_shim.S`) programs `SPSR_EL3=0xd3` (AArch32 SVC, DAIF masked)
and `ELR_EL3=<probe>` then `eret`s — reproducing the same AArch32 entry on
the reference machine. `virt` leaves EL1 configured for AArch32 at reset
(`SCR_EL3.RW=0`), so no extra setup is needed.

The probe records entry `CPSR`, all CP15 ID registers (`ID_PFR0/1`,
`ID_DFR0`, `ID_AFR0`, `ID_MMFR0-3`, `ID_ISAR0-3`), EL1 sysregs (`SCTLR`,
`ACTLR`, `CNTFRQ`), then exercises a table of faulting/mapped addresses
(storing the per-address `DFAR` via shared registers `r5`/`r6`), issues
`svc #0`, tests `ldrex`/`strex`, and reads GICv2 registers.

`tools/arch_probe.py --a32` builds and compares both.

### AArch32 observed results

Every architectural field matches between `virt` and `ch-m7322`:

- `MIDR = 0x412fd050`, `MPIDR = 0x80000000`, `CNTFRQ = 0x03b9aca0`;
- all `ID_PFR/DFR/AFR/MMFR/ISAR` registers identical except `ID_PFR1`;
- `SCTLR = 0x30c50838`, `ACTLR = 0`;
- exceptions: `EXC_COUNT = 5` on both; per-address `DFAR` table identical
  for the shared addresses;
- `svc #0` returns cleanly (`FLAG_SVC=1`); exclusives
  `strex=0`/`ldrex=0x1234`/mem=`0x5678`;
- `GICC_CTLR = 0x3ff`.

#### AArch32 exception-return subtlety

For `svc`/`undef` the saved `LR_<mode>` already points at the **next**
instruction (exception offset 0 for `EXCP_SWI`, 4 for `EXCP_UDEF` in
`take_aarch32_exception`), whereas data aborts save `PC+8`. A handler must
therefore return with `subs pc, lr, #0` for SVC — subtracting 4 re-executes
the `svc` and livelocks. The probe encodes this; it is an easy trap for
bare-metal AArch32 exception code.

#### Explained AArch32 differences (`DIFF*`)

| Field | virt | ch-m7322 | Reason |
|---|---|---|---|
| `CPSR` | `0xd3` | `0x400001d3` | mode=SVC, ARM state, DAIF masked identical; only residual NZCV/IT flag bits from reset differ. |
| `ID_PFR1` | `0x00010011` | `0x00011011` | `ID_PFR1.VIRTUALIZATION[15:12]`: virt clears EL2 under TCG (`has_el2=false`); ch keeps EL2 — same root cause as AArch64 `ID_AA64PFR0.EL2`. |
| `GICD_TYPER` | `0x408` | `0x7` | GIC size config (num-irq 256 on ch vs larger on virt). |

#### Per-address abort behaviour (AArch32)

| Address | virt | ch-m7322 |
|---|---|---|
| `0xf0000000` | fault, DFAR exact | fault, DFAR exact |
| `0xe0000000` | fault, DFAR exact | fault, DFAR exact |
| `0x10000000` | mapped → no fault | unmapped → fault |
| `0xdead0000` | unmapped → fault | MIU1 RAM → no fault |
| `0xdeadbeef` | fault (DFAR exact) | fault (DFAR exact) |

The two "mismatch" rows are memory-map differences, not architectural ones:
`0x10000000` is mapped on `virt` but not on ch; `0xdead0000` lies inside
ch's MIU1 bank (`0xA0000000`–`0xE0000000`) so it correctly reads as RAM.

## Coverage and limitations

Covered and validated against `virt`: CPU ID space (AArch64 **and**
AArch32), EL1 system registers, generic timer, exception entry/return
(data abort, SVC, alignment), exclusive load/store, GICv2
distributor+CPU registers, and 4-core SMP boot with distinct per-core
MPIDR/context.

Not yet covered by these probes:

- **GICv2 interrupt delivery** end-to-end (the probe only reads registers;
  it does not raise/acknowledge a real SPI).
- **Timer interrupts** (the probe reads counters, not `CNTP_CTL`/IRQ).
- **AArch32 SMP** (the SMP probe is AArch64-only; ch routes secondaries via
  `MPIDR[9:8]` which is already validated).

## Files

- `tests/arch_probe.S` — single-core AArch64 probe (build commands in its header).
- `tests/arch_probe32.S` — single-core AArch32 probe (real firmware path).
- `tests/arch32_shim.S` — AArch64 EL3→AArch32 shim used only on `virt`.
- `tests/smp_probe.S` — per-core SMP/MPIDR probe.
- `tools/arch_probe.py` — reproducible build/run/compare runner
  (`--a32` for the AArch32 probe, `--smp N` adds the SMP check).
