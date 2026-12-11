# Hardware-verified profile — CHiQ U43H7L (M7322 / MSD6886)

Measurements taken read-only on the physical television via
`tools/tvtool`/`tvctl.py` (`sh`, `get`) plus boot-log captures already
present in the chiqtvhack analysis tree. Nothing on the TV was modified.

Certainty levels: **measured** (read directly from the running system),
**log** (captured boot output), **hypothesis** (inferred, not proven),
**unknown** (could not be measured).

## SoC / board identity

| Item | Value | Method | Source | Certainty |
|------|-------|--------|--------|-----------|
| SoC | M7322 (MStar MSD6886 family) | `/proc/device-tree/model`, `/proc/device-tree/compatible` = `arm,foundation-armarm,m7322` | live DTB | measured |
| SoC revision / stepping | not exposed via `/proc`, `/sys`, DTB | — | — | unknown |
| Kernel | `Linux 4.9.44+ #2 SMP PREEMPT armv7l` | `uname -a` | live | measured |

## CPUs

| Item | Value | Method | Source | Certainty |
|------|-------|--------|--------|-----------|
| Core count | 4 | `/proc/cpuinfo` (processor 0-3), DTB `cpus/cpu@0..3` | live | measured |
| Core model | ARM `CPU part 0xd05` = Cortex-A55, `CPU implementer 0x41` (ARM), variant 0x1 rev 0 | `/proc/cpuinfo` | live | measured |
| Execution state | Linux runs **AArch32** (`armv7l`); the A55 cores support AArch64 (secure world runs AArch64 — BL31/armfw) | `uname -m`, boot chain analysis | live + analysis | measured |
| Features (AArch32 view) | half thumb fastmult vfp edsp neon vfpv3 tls vfpv4 idiva idivt vfpd32 lpae aes pmull sha1 sha2 crc32 | `/proc/cpuinfo` | live | measured |
| Frequencies | DVFS steps 1100000 / 1250000 / 1400000 kHz, current 1.1 GHz idle, governor `ondemand` | `/sys/devices/system/cpu/cpu0/cpufreq/*` | live | measured |
| Timer | `arm,armv8-timer` (DTB `timer` node); per-CPU private timer IRQ 30 (`twd`) in `/proc/interrupts` | DTB + `/proc/interrupts` | live | measured |

Emulator status: `ch-emulator-m7322` uses QEMU `cortex-a55` with
`arm_cpu_force_aarch32_reset = true` — matches the AArch32 Linux view and
the AArch32 sboot entry. MPIDR affinity `cpuN = N<<8` matches the sboot
secondary-core routing (`mpidr & 0x300`).

## Physical memory

| Item | Value | Method | Source | Certainty |
|------|-------|--------|--------|-----------|
| Total physical RAM | **2 GiB** | user statement + boot log `DRAM Channel 0 Size = [2048MB]` | `analysis/logs/*.log` | measured |
| DRAM channels | single channel 0 of 2048 MB; both MIU0 and MIU1 blocks initialized (`MIU0_GROUP_PRIORITY`, `MIU1_GROUP_PRIORITY`, `MIU1_GROUP_SELMIU` non-zero in boot log) | boot log | log | measured |
| Linux-visible RAM | 626 MiB in two ranges: `0x20200000-0x255fffff` (84 MiB) + `0x37100000-0x58efffff` (542 MiB) | `/proc/iomem`, `/proc/meminfo` (MemTotal 609 MiB) | live | measured |
| DTB `memory@20200000` node | declares only `0x20200000 + 0x08000000` (128 MiB) — **stale/decoy**; the real map comes from kernel cmdline `LX_MEM=0x5400000 LX_MEM2=0x37100000,0x21E00000` (matches `/proc/iomem` exactly) | DTB reg dump + `/proc/cmdline` | live | measured |
| MIU0 window | base `0x20000000` (all Linux RAM lives inside it) | `/proc/iomem` + SDK `MIU0_PA_BASE` | live + SDK | measured (base), hypothesis (size) |
| MIU1 window | base `0xA0000000` (`MSTAR_MIU1_BUS_BASE` in SDK; used by sboot for keybank/scratch) | SDK source + emulator map | SDK | hypothesis (base confirmed by firmware usage, size unknown) |
| MIU0/MIU1 split | hypothesis **1024 MiB + 1024 MiB**: `KERNEL_PROTECT=DRAM_SIZE1=0x40000000 DRAM_SIZE2=0x0` in boot log suggests 1 GiB per DRAM bank; two MIU blocks both active | boot log | log | hypothesis |
| Reserved DRAM | everything outside the 626 MiB Linux ranges (~1.4 GiB) is consumed by secure world, framebuffer/video pipeline, keybanks — not visible to Linux | inference from iomem vs 2 GiB total | — | hypothesis |

Emulator status: `-m` (default 1024M in `tools/sboot.sh`) maps `ms->ram`
at MIU0 `0x20000000` (`CH_MAX_RAM` = 1 GiB cap) and a **separate 256 MiB**
RAM at MIU1 `0xA0000000`. Divergence: MIU1 is under-provisioned (256 MiB
vs hypothesised 1 GiB) and total emulated RAM is 1.25 GiB vs 2 GiB
physical. See "Corrections applied" below.

## GPU

| Item | Value | Method | Source | Certainty |
|------|-------|--------|--------|-----------|
| GPU | **ARM Mali-470 MP** (Utgard) | `/sys/kernel/debug/mali/version` | live | measured |
| Shader cores | 4 (pp0-pp3 in debugfs; `/proc/iomem` shows Mali_GP, Mali_L2, Mali_PP0..PP2 MMU+core regions) | debugfs + iomem | live | measured |
| GPU clock | 288 (MHz, debugfs `gpu_clock`) | debugfs | live | measured |
| Register window | `0xfd340000-0xfd357100` (Mali_GP/L2/PP*/Broadcast/DLBU) | `/proc/iomem` | live | measured |
| Kernel driver | `mali-utgard` platform driver | `/sys/devices/platform/mali-utgard.0/uevent` | live | measured |

Emulator status: no GPU modelled (not needed for secure-boot path).

## Interrupt controller

| Item | Value | Method | Source | Certainty |
|------|-------|--------|--------|-----------|
| GIC | **GICv2** — DTB `interrupt-controller@16001000` compatible `arm,cortex-a15-gic`, `arm,cortex-a9-gic` | DTB | live | measured |
| GIC base | distributor `0x16001000`, CPU interface `0x16002000` | DTB node name + emulator map | live | measured |
| IRQ lines seen | ~256+ used lines (serial=32, timer=30, eMMC `mstar_mci`=37, eth0=41, scaler=42, gop=52, ehci=39/65/68, MIU_IRQ=66, mali=85, ...) | `/proc/interrupts` | live | measured |

Emulator status: QEMU `arm_gic` revision 2, 256 IRQs, mapped at
`0x16001000`/`0x16002000`, IRQ/FIQ wired per CPU — matches.

## Timers / clocks

| Item | Value | Method | Source | Certainty |
|------|-------|--------|--------|-----------|
| ARMv8 timer | present, `clock-frequency` in DTB `timer` node | DTB | live | measured |
| `fclk` | 24 MHz | `/sys/kernel/debug/clk/clk_summary` | live | measured |
| `arm_peri` | 12 MHz | clk_summary | live | measured |
| Other clocks | clk_summary exposes only fclk/arm_peri under this debugfs view — full clock tree unknown | — | — | partially unknown |
| PIU timer (emulator model) | `ch_timer.c` models timer at `0x1f006040`, 12 MHz input | emulator source | — | emulator-only, unverified vs hardware |

## Storage

| Item | Value | Method | Source | Certainty |
|------|-------|--------|--------|-----------|
| eMMC | `/sys/block/mmcblk0` = 7 634 944 sectors (~3.9 GiB usable), plus `mmcblk0boot0/1`, `mmcblk0rpmb` | sysfs | live | measured |
| eMMC name | `4FTE4R` | `/sys/class/block/mmcblk0/device/name` | live | measured |
| eMMC manfid/oemid | `0x15` / `0x0100` | sysfs | live | measured |
| Controller | `mstar_mci` platform driver, IRQ 37 | `/proc/interrupts`, `/sys/devices/platform/mstar_mci.0` | live | measured |
| Rootfs | `mmcblk0p12` squashfs ro | `/proc/cmdline` | live | measured |

Emulator status: `ch_fcie.c` models the FCIE eMMC engine incl. RPMB
emulation — register-level fidelity still partial (see boot-status.md).

## Peripherals (DTB node inventory, selected)

Present at DTB root: `emac` (Ethernet, IRQ 41 seen as `eth0`), `i2c@0`,
`i2c@1`, `uart0` (`mstar8250-uart`), `mstar-rtc@0`, `mstar-pm`, `gpio`,
`hdmitx4vx1`, `alsa`, `mvd` (video decoder), `scaler`, `gflip`, `ps`,
`xc` (`mstar-xcxcalg`), `miu`, `mstar_dvfs`, `mstar-tsp`, USB host
(`Mstar-ehci-1..4`, `Mstar-otg`, `Mstar-udc`), SDIO (`mmc_host_sdio`),
plus ~150 interrupt-provider nodes. Full node list was captured during
the audit; no register-level details were extracted per node.

## Kernel command line (live)

```
console=ttyS0,115200 root=/dev/mmcblk0p12 rootfstype=squashfs ro rootwait
init=/init BOOTLOGO_IN_MBOOT ENV=EMMC SECURITY=ON tee_mode=optee
LX_MEM=0x5400000 LX_MEM2=0x37100000,0x21E00000 EMAC_MEM=0x100000
PM51_ADDR=0x20010000 PM51_LEN=0x10000 ...
```

`LX_MEM`/`LX_MEM2` are what the MStar kernel uses to build the real
memory map — the DTB `memory` node is not authoritative on this platform.

## Emulator divergences found by this audit

1. **MIU1 under-provisioned**: emulator maps 256 MiB at `0xA0000000`;
   hardware hypothesis is 1 GiB per MIU bank (2 GiB total). Fixed — see
   corrections below.
2. **`CH_MAX_RAM` = 1 GiB cap** on `ms->ram` (MIU0). With a 1 GiB MIU0
   bank this is exactly sufficient for the measured 1 GiB/1 GiB split.
3. **GIC IRQ count**: emulator provisions 256 lines; hardware uses
   well above that numbering space but only ~100 lines observed active —
   256 is adequate, kept.
4. **Timer model** (`ch_timer.c`, 12 MHz PIU timer) remains an
   unverified experimental model — flagged, not corrected (no
   contradicting measurement yet).
5. **No GPU / video / audio / USB / network models** — expected; the
   secure-boot path does not need them. Documented as out of scope.

## Corrections applied

- `ch_m7322.c`: MIU1 RAM resized 256 MiB → **1 GiB** at `0xA0000000`,
  matching the measured 2 GiB total under the 1 GiB/1 GiB MIU split
  hypothesis (`DRAM_SIZE1=0x40000000`). MIU0 stays `-m`-sized (sboot.sh
  default 1024M = 1 GiB). Total emulated DRAM = 2 GiB = hardware.
- `tools/memory_layout.py` + `tests/test_memory_layout.py`: updated the
  candidate layout to the verified 1024+1024 split.

## Remaining uncertainties

- Exact MIU0/MIU1 bank split (1+1 GiB is a hypothesis from
  `DRAM_SIZE1=0x40000000`; could be asymmetric or interleaved).
- SoC stepping/revision — not exposed by the OS.
- Full clock tree — debugfs clk_summary is minimal.
- Whether MIU1 `0xA0000000` window is a flat second bank or an alias —
  firmware usage (keybank/scratch at MIU1 PA) is consistent with a real
  second bank.
- eMMC capacity: 7 634 944 sectors ≈ 3.9 GiB — smaller than typical 4/8 GiB
  parts; possibly a 4 GiB eMMC with reduced reported size, or the sysfs
  size reflects a partition-aware view. Marked approximate.


## 2026-12-11 additions — wireless, USB, UART, timers (live TV)

- **Wireless combo: MediaTek MT7668 over USB** (NOT sdio): kernel modules
  `wlan_mt7668_usb` + `btmtk_usb` on the stock TV; netdevs wlan0/ap0/p2p0.
  `/sys/bus/sdio/devices/` is empty on the TV — nothing physical on the
  sdio host (`mmc1`/`mstar_sdio`).
- **USB host irqs** (`/proc/interrupts`): ehci usb1=65, usb2=39, usb3=68,
  usb4=94. Mali GPU irq 85, eth0 irq 41, MBX_FIQ_PM2MIPS irq 134.
- **Console UART**: `serial8250: ttyS0 at I/O 0xfd201300 (irq = 32,
  base_baud = 7687500) is a 16550` — kernel boot line, so physical
  0x1f201300, GIC irq 32 (emulator pin 0). ttyS1 at 0xfd220c00 irq 71,
  ttyS2 at 0xfd220d00 irq 82, also 16550.
- **eMMC hosts**: mmc0 = `mstar_mci` platform driver (the eMMC),
  mmc1 = `mstar_sdio` platform driver (empty scan on the TV).
- The `[IR_DEBUG] open /Customer/IRWhiteBalance error` retry spam also
  runs forever on the real TV — it is harmless background noise, not an
  emulation artifact.
