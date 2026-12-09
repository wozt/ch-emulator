# Boot status — U-Boot console reached

The stock SBoot chain now boots end-to-end on `ch-emulator-m7322` up to the
U-Boot prompt `<< MStar >>#`. Observed with `tools/sboot.sh` against the
`backup_02_12_2026` eMMC image: sboot.bin → eMMC scan → TEE loader → BDMA
keybank → RSA auth → AES decrypt → RPMB anti-rollback → SMC → BL31/armfw
(AArch64 EL3) → OP-TEE skipped → U-Boot 2011.06 → console.

Boot takes roughly 60–90 s under TCG. The phase between
`eMMC_RPMB_Check_Program_Key` and `jump_to_console start!!` is silent;
this is normal compute time, not a hang.

## Expected non-fatal errors

- `Optee OS is not running` — secure services are not emulated.
- `UTOPIA ASSERT ... apiSWI2C.c` — I2C/swi2c bus not emulated.
- `Auth CustomerKeyBank FAIL` — needs the secure keybank path.

## CPU model notes

The machine uses cortex-a15 (AArch32) so the AArch32 sboot stage boots.
The real M7322 application processors are Cortex-A55 (implementer 0x41,
partnum 0xd05, measured via `/proc/cpuinfo` on the TV). EL3 firmware
(armfw/BL31) identifies the CPU through MIDR_EL1/MPIDR_EL1, which are not
registered for an AArch32-only CPU model. `qemu-overlay/patches/ch-core.patch`
serves both registers directly (MIDR_EL1 = 0x410fd050) and emulates the
`smc #0` BL31 handoff as a switch to AArch64 EL3 with a scratch stack.
Without it BL31 asserts at `lib/cpus/aarch64/cpu_helpers.S:58`.

## TEE seed injection (important)

`CH_EFUSE_SEED_TEE` makes QEMU inject the wrapped TEE seed when the guest
requests the secure-key unwrap. With the real seed, OP-TEE actually starts
and spins forever on unimplemented secure hardware (guest stuck at the
`eMMC_RPMB_Check_Program_Key` spinner). `tools/sboot.sh` therefore leaves
the variable unset by default; set `SEED_TEE=<file>` to opt in once the
secure path is emulated.

## U-Boot environment (observed)

`bootcmd` reads the `dtb` partition to 0x23000000 and `KL` (kernel,
uImage) to 0x22000000, then `bootm`. `bootargs` sets
`root=/dev/mmcblk0p12 rootfstype=squashfs` (RFS partition),
`console=ttyS0,115200`, `tee_mode=optee`. `DRAM_SIZE1=0x40000000` confirms
the 1 GiB guest RAM matches the board configuration; the TV only exposes
~609 MiB to Linux.

Booting Linux (`boot`) is the next milestone; the KL partition is
ciphertext and may require the secure decrypt path.
