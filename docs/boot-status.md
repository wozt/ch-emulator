# Boot status — U-Boot console reached; secure-world SMP in progress

The stock SBoot chain boots end-to-end on `ch-emulator-m7322` up to the
U-Boot prompt `<< MStar >>#` **without** the TEE seed. Observed with
`tools/sboot.sh` / `tools/boot.py` against the `backup_02_12_2026` eMMC
image: sboot.bin → eMMC scan → TEE loader → BDMA keybank → RSA auth →
AES decrypt → RPMB anti-rollback → SMC → BL31/armfw (AArch64 EL3) →
OP-TEE skipped → U-Boot 2011.06 → console.

With `SEED_TEE=firmware/efuse-seed-tee.bin` the real secure chain runs
further: RPMB key check returns `*` (key already written) and the guest
then hits the current blocker below.

Boot takes roughly 60–90 s under TCG. The phase between
`eMMC_RPMB_Check_Program_Key` and `jump_to_console start!!` is silent;
this is normal compute time, not a hang.

## Expected non-fatal errors

- `Optee OS is not running` — secure services are not emulated (no seed).
- `UTOPIA ASSERT ... apiSWI2C.c` — I2C/swi2c bus not emulated.
- `Auth CustomerKeyBank FAIL` — needs the secure keybank path (no seed).

## CPU model

`ch-emulator-m7322` uses **cortex-a55** — the real M7322 application
processors are Cortex-A55 (implementer 0x41, partnum 0xd05, measured via
`/proc/cpuinfo` on the TV). QEMU 9.2.4 ships a `cortex-a55` model, so no
MIDR spoofing is needed for the CPU itself. (cortex-a53 was used briefly
as an AArch64 stand-in; a15 cannot work — it lacks every AArch64
EL1/EL2/EL3 sysreg and BL31 faulted in an undef loop on `msr spsr_el1`.)

AArch64 cores reset to AArch64 EL3h, but `firmware/sboot.bin` is pure
AArch32 code. `ch_cpu_ram_at64_start_aarch32()` (ch_emulator.c) plus a
`cpu.c` reset hook (`CH_CPU_START_AARCH32`) force the reset state to
AArch32 SVC so the loader's PC write lands correctly.

## Secure-world boot (seed path) — current state

All four cores reach AArch64 EL3 inside armfw (BL31):

- **CPU0** runs BL31 init, prints `mstar_send_magic_ATF` *without* the
  old `Can't Booting CPU N` errors, then `BL3-1: Initializing BL3-2`.
- **CPU1–3** park in sboot's `Boot_SecondaryCore` `wfi`, then a QEMUTimer
  kick in `ch_m7322.c` performs a direct AArch32→AArch64 EL3 transition
  into `Bootram_SecondaryCore` (VA `0x20100a80`), which polls the MCT
  mailbox `[0x20080000]` for `{target_pc, 0xfac0|cpuid}` and `ret`s into
  armfw. They then serve BL31's shared-memory command loop
  (~`0x5e802374`, `0x5e808a50`).
- MPIDR is `cpuN << 8` so sboot's `mpidr & 0x300` routes secondaries
  correctly (QEMU's default clustering gave all cores mpidr<4).

### Fixes in ch-core.patch / ch_m7322.c that made this work

- AArch64 ID register family served with Cortex-A55 values
  (PFR0/1, DFR0, ISAR0/1, MMFR0/1/2, AFR0/1) — BL31 feature probing no
  longer exceptions.
- AArch64 cache-maintenance sysregs (crn 7) nopped except DC ZVA.
- `MDCR_EL3` nopped — real encoding `S3_6_C1_C3_1` (op1=6, not 0);
  secondaries faulted in a loop on `msr mdcr_el3` without it.
- armfw `assert()` entry NOPed (offset 0x6364 → `ret`): the
  `enable_mmu_el3` precondition asserts because the MMU is already on at
  our handoff. Workaround, not a root-cause fix.
- `smc` routing: the artificial BL31 jump now only fires when
  `r1 ∈ [0x5e801000, 0x5e820000)` (the armfw image range). Previously any
  `smc` with `r1≠0` re-jumped to BL31 and runtime SMCs never reached the
  real handler — this unblocked the send_magic handshake
  (`[0x20103968]` 0→2).

## CURRENT BLOCKER — runtime SMC exception loop on CPU0

After the RPMB `*` the guest issues further `smc`s (secure handshake /
second handoff with `r1=0x5e801000`, `r0=bootp`). CPU0 ends at EL3h
`PC=0x200` in an infinite instruction-abort loop:

```
ch-exc3: idx=13 ec=0x13 syn=0x4e000000 pc=0x0 cur_el=1 a64=0 vbar3=0x0   <- the smc
ch-exc3: idx=3  ec=0x21 syn=0x86000010 pc=0x600 cur_el=3 a64=1 vbar3=0x0 <- vector fetch fails
ch-exc3: idx=3  ec=0x21 syn=0x86000010 pc=0x200 cur_el=3 a64=1 vbar3=0x0 <- abort loop forever
```

Root cause identified: exceptions **targeting EL3 always dispatch through
`arm_cpu_do_interrupt_aarch64`** (`arm_el_is_aa64(env,3)` is unconditionally
true), but the BL31-handoff jump and the `VBAR_EL3=0x5e80b800` restore were
added in `arm_cpu_do_interrupt_aarch32` — the wrong function. So
`vbar_el[3]` stays 0, the SMC vectors to `0x600`, the fetch aborts, and the
abort vectors to `0x200` forever.

BL31's real vector table is at `0x5e80b800` (it writes
`msr vbar_el3` at `0x5e801034` during init); its SMC dispatcher sits at
`VBAR+0x600 = 0x5e80be00` (`msr daifclr` → `esr_el3` EC check for
SMC64=0x13 / SMC32=0x17). Next step: port the handoff jump + VBAR restore
into the aarch64 interrupt path (or set `vbar_el[3]` once at handoff time
and keep it sticky), then re-run with `SEED_TEE`.

Secondary cores remain parked in `Bootram_SecondaryCore` at that point —
they are released only after CPU0's secure handshake completes.

## TEE seed injection (important)

`CH_EFUSE_SEED_TEE` makes QEMU inject the wrapped TEE seed when the guest
requests the secure-key unwrap. With the real seed the keybank auth
succeeds and the RPMB anti-rollback check runs for real (our FCIE RPMB
emulation in `ch_fcie.c` answers AUTH_DATA_R/W with HMAC-SHA256 frames;
the guest prints `*` = key already written). Without it, auth fails
earlier and U-Boot still reaches the console with secure services off.

## U-Boot environment (observed)

`bootcmd` reads the `dtb` partition to 0x23000000 and `KL` (kernel,
uImage) to 0x22000000, then `bootm`. `bootargs` sets
`root=/dev/mmcblk0p12 rootfstype=squashfs` (RFS partition),
`console=ttyS0,115200`, `tee_mode=optee`. `DRAM_SIZE1=0x40000000` confirms
the 1 GiB guest RAM matches the board configuration; the TV only exposes
~609 MiB to Linux.

Booting Linux (`boot`) is the next milestone after the secure path;
the KL partition is ciphertext and may require the secure decrypt path.
