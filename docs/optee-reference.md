# OP-TEE reference environment on QEMU `virt`

Status: **working** — TF-A + OP-TEE boot on `cortex-a55`, 4 cores, GICv2,
and answer real SMC calls from a synthetic BL33. SMP via PSCI validated.

This document describes the open-source reference used to audit the
CHiQ M7322 secure-world boot. It is reproducible from public sources and
uses our patched QEMU build (`build/qemu/qemu-system-aarch64`).

## 1. Why this reference exists

Goal: determine whether OP-TEE's failure on `ch-emulator-m7322` is an
ARMv8-A architectural problem, a QEMU model defect, or an MStar
particularity — without touching firmware auth/integrity.

A known-good TF-A + OP-TEE stack on a stock QEMU ARMv8-A machine gives us
a baseline: same exception levels, same SMC ABI, same GIC/timer
behaviour. Anything the M7322 machine cannot do that `virt` can is a
candidate emulator defect.

## 2. Sources

| Component | Source | Version |
|---|---|---|
| QEMU | local `vendor/qemu` (qemu 9.2.4 + `ch-core.patch`) | 9.2.4 |
| TF-A | github.com/TrustedFirmware-A/trusted-firmware-a | v2.16.0 |
| OP-TEE | github.com/OP-TEE/optee_os | master |
| OP-TEE build | in-tree `optee_os` Makefile | — |
| BL33 test | `~/dev/optee-ref/bl33.S` (synthetic, no OS) | — |

Reference tree lives outside the repo at `~/dev/optee-ref/` (clones are
large; only `bl33.S`, build recipes and this doc are versioned here).

## 3. Build recipe

### OP-TEE core (AArch64, 4 cores, GICv2-compatible)

```
cd optee_os
make PLATFORM=vexpress-qemu_armv8a \
     CROSS_COMPILE=arm-linux-gnueabihf- \
     CROSS_COMPILE64=aarch64-linux-gnu- \
     CFG_TEE_CORE_NB_CORE=4
```

Outputs under `out/arm-plat-vexpress/core/`:
`tee-header_v2.bin` (28 B BL32 header) and `tee-pager_v2.bin` (~816 KB
BL32-extra1 image).

Note: the local binutils emits an RWX-segment warning that
`link.mk --fatal-warnings` turns into an error. For the *reference
build only* we dropped `--fatal-warnings` from
`optee_os/core/ldscripts/link.mk`. This does not touch vendor firmware.

### TF-A (qemu platform, opteed SPD, GICv2)

```
cd trusted-firmware-a
make PLAT=qemu SPD=opteed \
     QEMU_USE_GIC_DRIVER=QEMU_GICV2 \
     BL32_RAM_LOCATION=tdram \
     DEBUG=1
```

Outputs in `build/qemu/debug/`: `bl1.bin`, `bl2.bin`, `bl31.bin`,
`fip.bin`, `qemu_fw.bios` (BL1 + FIP @ 256 KiB, used as `-bios`).

### FIP packing (includes OP-TEE + synthetic BL33)

```
fiptool create \
  --tb-fw  bl2.bin \
  --soc-fw bl31.bin \
  --tos-fw     optee_os/out/arm-plat-vexpress/core/tee-header_v2.bin \
  --tos-fw-extra1 optee_os/out/arm-plat-vexpress/core/tee-pager_v2.bin \
  --nt-fw  bl33.bin \
  --align 0x4000 fip.bin
# qemu_fw.bios = 4*64KiB zero pad + fip.bin at offset 256KiB
dd if=fip.bin of=qemu_fw.bios bs=64k seek=4 conv=notrunc
```

### Run

```
qemu-system-aarch64 \
  -M virt,secure=on,gic-version=2 \
  -cpu cortex-a55 -smp 4 -m 1024 \
  -bios qemu_fw.bios \
  -display none -serial file:serial.log
```

BL33 enters at EL1/AArch64 (SPSR=0x3c5), PC=0x60000000, MMU off.

## 4. THE key finding: QEMU does not implement the DSU

TF-A v2.16 runs Cortex-A55 errata checks in BL1/BL31. Errata
`798953`/`936184` read the **DSU cluster registers**:

| Register | Encoding | Access |
|---|---|---|
| CLUSTERCFR_EL1 | S3_0_C15_C3_0 | RO |
| CLUSTERIDR_EL1 | S3_0_C15_C3_1 | RO (DSU revision) |
| CLUSTERREVIDR_EL1 | S3_0_C15_C3_2 | RO |
| CLUSTERACTLR_EL1 | S3_0_C15_C3_3 | RW |
| CLUSTERPWRCTLR_EL1 | S3_0_C15_C3_5 | RW |
| CLUSTERPWRDN_EL1 | S3_0_C15_C3_6 | RW |
| L2PDPWRCTLR_EL1 | S3_0_C15_C7_1 | RW |

Stock QEMU 9.2.4 **and** 10.0.13 do not implement any of them
(`target/arm/tcg/cpu64.c` even comments *"we do not implement the DSU"*),
so `mrs x1, CLUSTERIDR_EL1` inside
`check_erratum_cortex_a55_798953` raises UNDEF → BL1 parks in its
exception loop. This is a genuine upstream QEMU gap, not a TF-A bug:
real Cortex-A55 silicon implements the DSU.

### Fix applied in our tree

`vendor/qemu/target/arm/tcg/cpu64.c`: new `cortex_a55_cp_reginfo[]`
table registered from `aarch64_a55_initfn()`:

- CLUSTERIDR_EL1 = `0x20` (DSU r2p0 — assumption matching the r2p0 CPU
  stepping; real M7322 DSU revision **unverified**, see §7)
- CLUSTERCFR_EL1 = 0 (no ACP → skips erratum 936184 path)
- CLUSTERREVIDR_EL1 = 0
- control regs = `ARM_CP_NOP` (RAZ/WI)

Result: all ten Cortex-A55 errata report *"not applicable"* and boot
proceeds. Encodings from TF-A `include/lib/cpus/aarch64/dsu_def.h`.

> Side effect worth noting: this makes our emulator *more* capable than
> stock QEMU for A55 secure-world software. Stock `virt` + `cortex-a55`
> cannot boot TF-A v2.16 at all.

## 5. Test results (observed)

Synthetic BL33 (`bl33.S`, ~500 bytes, no OS) at EL1/AArch64:

| Test | Result |
|---|---|
| PSCI_VERSION | `0x00010001` (PSCI 1.0) |
| OPTEE_SMC_GET_OS_UUID | `486178e0:e7f811e3:bc5e0002:a5d5c51b` |
| OPTEE_SMC_CALLS_REVISION | `0x00000002` |
| OPTEE_SMC_GET_SHM_CONFIG | size `0x200000` (2 MiB), 1 region, flags `0x80000000` |
| MPIDR_EL1 (cpu0) | `0x0` |
| PSCI_CPU_ON cpu1..3 | all return `0` (success) |
| Secondary cores | run `sec_entry`, record MPIDR `0x80000001/2/3`, park in WFI |

Memory image: results at `0x70000000`, monitor `xp` dump confirms.
Serial log shows `BL33: all SMC tests done` / `BL33: parked`.

### SMP notes

- virt + GICv2 MPIDRs are the **linear cpu index** (0..3), because
  `virt_cpu_mp_affinity()` uses `clustersz = GIC_TARGETLIST_BITS = 8`
  (`hw/arm/virt.c`). `arm_build_mp_affinity(idx,8)` → aff0=idx.
- MPIDR_EL1 as read by the secondary cores shows bit31 set
  (`0x8000000X`); PSCI matches on the affinity bits regardless.
- `PSCI_CPU_ON` enters the target at the **same EL** as the caller
  (EL1h here, SPSR from `qemu_get_spsr_for_bl33_entry`).

### OP-TEE inter-world traffic

During SMC servicing, QEMU `-d int` shows FIQ exceptions at EL1 routed
to EL3 → OP-TEE (`0xe1xxxxx`), plus SMCs whose ELR sits in a transient
normal-world trampoline (`0x5341xxxx`, later zeroed). This is OP-TEE's
RPC/interrupt path; it is *not* a defect. Consequence for test code:
x0–x4 (SMC return regs) and even x1 can be clobbered by nested
exception returns — keep persistent state in x19–x28 and store SMC
results before any further call.

## 6. Limitations / open items

- **Not a full OS**: no Linux/U-Boot/OP-TEE driver; only raw SMC fast
  calls. `xtest` would need a real kernel + `optee_client`.
- **BL33 enters at EL1**, not EL2 (SPSR=0x3c5). OP-TEE SMC fast calls
  work; anything requiring NS EL2 is untested.
- **CLUSTERIDR value is an assumption** (r2p0). The real M7322 DSU
  revision is unknown — could be read on the TV only via a kernel
  module or JTAG; not exposed via /proc or /sys today.
- **Per-CPU register copies**: QEMU cpregs are per-CPU; real DSU regs
  are cluster-shared. Divergence only matters if different cores write
  different values (does not happen in practice).
- **AArch32 path untested** here: `virt` boots AArch64 by default; the
  M7322 boots AArch32 (forced reset) — that path is covered by the
  `ch-emulator-m7322` machine tests instead.
- TF-A warns `erratum 1530923 workaround missing` — cosmetic, unrelated.

## 7. Divergences vs ch-emulator-m7322 (audit input)

| Aspect | virt reference | ch-emulator-m7322 |
|---|---|---|
| CPU | cortex-a55 (native) | cortex-a55 + `arm_cpu_force_aarch32_reset` |
| Reset state | AArch64 | AArch32 (firmware requirement) |
| DSU regs | now implemented (r2p0) | n/a (machine doesn't reach BL31 yet) |
| GIC | GICv2 @ 0x08000000 | GICv2 @ 0x16001000 (TV-measured) |
| SMP release | PSCI cpu_on | vendor mailbox/MCT mechanism |
| EL3 monitor | TF-A BL31 + OP-TEE | vendor armfw BL31 |

The M7322 cannot yet boot *any* TF-A/OP-TEE image because its boot chain
is the vendor armfw — this reference validates the *architecture* the
vendor firmware approximates, not the vendor images themselves.

## 8. Reproduction checklist

1. `cd ~/dev/optee-ref && git clone` the three repos (or reuse).
2. Build OP-TEE (§3) — expect `tee-pager_v2.bin` ~816 KB.
3. Build TF-A (§3) — expect `qemu_fw.bios`.
4. Assemble `bl33.S`, pack FIP, `dd` into `qemu_fw.bios`.
5. Run QEMU command (§3); expect `BL33: all SMC tests done` on serial.
6. `xp /24xw 0x70000000` in monitor → verify table in §5.
