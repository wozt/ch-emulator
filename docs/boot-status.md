# Boot status — consolidated current state and history

## 2026-12-26 — GPU bridge host server integrated into QEMU

The host rendering server is no longer a separate process. It is compiled
into the QEMU binary (`qemu-overlay/hw/arm/ch_gpuhost.c` glue plus the
`gpu-bridge/host_server.c` core copied as `ch_gpuhost_server.c` by
`tools/build.py`) and starts listening on port 18347 from machine init.
Its lifecycle is now exactly the machine's, removing the failure class
where the external server died or never started while the television kept
running — which silently broke the SOURCE menu and every guest EGL client.
`CH_GPU_BRIDGE=0` disables it, `CH_GPU_BRIDGE_PORT` overrides the port,
`GPU_BRIDGE=external` in `tools/start.sh` keeps the legacy standalone
binary path for older QEMU binaries, and a stub keeps the tree buildable
without Mesa development files. Validated in a fresh boot: port 18347 is
owned by the qemu-system-aarch64 process itself, the SOURCE menu renders,
and the dfb2i test pattern presents through the in-process server.

## Current consolidated status (documentation update, 2026-12-22)

The stock chain is well beyond the old U-Boot frontier described in the early
history below. Current validated state includes Linux userspace, network/SSH,
DirectFB display composition, native-format IR input, partial USB Bluetooth
and Wi-Fi facades, and a host-rendered GPU bridge for Chromium content.

Key distinctions:

- **Hardware validated on the physical TV** means measurements or driver facts
  recorded from the real CHiQ U43H7L.
- **QEMU emulation validated** means the stock guest software exercised the
  emulated path end to end.
- **Host-rendered graphics** means Mesa on the development machine rendered
  pixels through the GPU bridge; this is not native Mali-470 rendering.
- **Facade** means register/protocol progress is modelled without complete
  hardware behaviour.

Current graphics state:

- GOP/GE/DirectFB composition is real QEMU display emulation and is sufficient
  for the stock settings UI in major validated paths.
- The userspace GPU bridge renders Chromium GLES2 content with the host GPU
  and presents it into DirectFB surfaces. On 2026-12-23 it was validated end
  to end with the real Sraf/Chromium GPU process: shaders linked, draws and
  swaps completed, and the browser loading spinner was visible both in GL
  readback and in the QEMU GOP screendump. The same-day follow-ups added
  guest-shadowed `glMapBuffer*`/`glMapBufferRangeEXT` emulation, a backend
  connect retry window (Chromium can initialize EGL before DHCP has
  configured `eth0`), genuinely forwarded vertex array objects and conformant
  discard/invalidate no-ops, and an asynchronous presentation worker that
  offloads the DirectFB copy from the swap thread. With those in place
  Chromium probes no missing entry point at all, renders through switched
  VAOs with zero GL errors and now composites complete real web content —
  validated with a styled browser error page visible both in GL readback and
  in the QEMU screendump. It is documented in `docs/gpu-bridge.md`.
- The Mali-470 model is only a register/scheduler facade. It does not execute
  command lists or render frames. It is documented in
  `docs/mali470-emulation.md`.

Current boot/runtime caveats:

- the boot is still slow under TCG even though the former ten-minute eMMC
  timeout was fixed;
- wireless support is partial and must not be treated as full radio emulation;
- several userspace services and media paths remain incomplete;
- host-side unit/integration tests do not by themselves validate a physical
  television.

The remainder of this file is the chronological investigation journal. Older
sections are intentionally preserved, including statements that were correct
only at that point in time. When they conflict with this consolidated summary,
the summary and the linked topic documents take precedence.

---

## Historical journal


The stock SBoot chain boots end-to-end on `ch-emulator-m7322` up to the
U-Boot prompt `<< MStar >>#`. With `SEED_TEE=firmware/efuse-seed-tee.bin`
the **complete secure chain now runs**: sboot.bin → eMMC scan → TEE
loader → BDMA keybank → RSA auth → AES decrypt → RPMB anti-rollback →
SMC → BL31/armfw (AArch64 EL3) → **OP-TEE (BL32) full init** → U-Boot
2011.06 in RAM → secure-boot image authentication.

OP-TEE init required two register models (TSP_CTRL done flag + the
SECISR/secure-command status at `0x1F202C04`), both reverse-engineered
from the OP-TEE driver. See "RESOLVED — OP-TEE init" below.

The current frontier is `Secure_doAuthentication`: U-Boot verifies the
next-stage (kernel) signature and fails, dropping to the console. See
"CURRENT FRONTIER" below.

Boot takes roughly 2–5 min under TCG (OP-TEE secure-storage crypto is the
slow part). The phase between `eMMC_RPMB_Check_Program_Key` and
`jump_to_console start!!` is normal compute time, not a hang.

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

## RESOLVED — runtime SMC exception loop on CPU0 (BL31 now boots)

After the RPMB `*` the guest issues further `smc`s (secure handshake /
second handoff with `r1=0x5e801000`, `r0=bootp`). CPU0 ended at EL3h
`PC=0x200` in an infinite instruction-abort loop:

```
ch-exc3: idx=13 ec=0x13 syn=0x4e000000 pc=0x0 cur_el=1 a64=0 vbar3=0x0   <- the smc
ch-exc3: idx=3  ec=0x21 syn=0x86000010 pc=0x600 cur_el=3 a64=1 vbar3=0x0 <- vector fetch fails
ch-exc3: idx=3  ec=0x21 syn=0x86000010 pc=0x200 cur_el=3 a64=1 vbar3=0x0 <- abort loop forever
```

Root cause identified and **fixed**: exceptions **targeting EL3 always
dispatch through `arm_cpu_do_interrupt_aarch64`** (`arm_el_is_aa64(env,3)`
is unconditionally true), but the BL31-handoff jump and the
`VBAR_EL3=0x5e80b800` restore had been added in
`arm_cpu_do_interrupt_aarch32` — the wrong function (dead code for EL3).
So `vbar_el[3]` stayed 0, the SMC vectored to `0x600`, the fetch aborted,
and the abort vectored to `0x200` forever.

Fix applied: the handoff jump + VBAR restore were ported into
`arm_cpu_do_interrupt_aarch64` (the `EXCP_SMC`/`new_el==3` branch), and the
dead additions removed from the aarch32 path. `vendor/qemu/target/arm/
helper.c` is generated from `qemu-overlay/patches/ch-core.patch`, which was
regenerated to carry the change.

Result — BL31 (BL3-1) now boots for the first time:

```
ch-smc64: emulated BL31 jump pc=0x0 r0=0x20103658 r1=0x5e801000 r2=0x201039cc ...
NOTICE:  BL3-1: v1.1(debug):2630c7851
INFO:    warmboot return address : 5e801c00
INFO:    BL3-1: Initializing runtime services
NOTICE:  From args : boot_mbx = 2010396c
INFO:    [Booting] mstar_send_magic_ATF 460
INFO:    BL3-1: Initializing BL3-2
[Ramlog] ramlog_init init success
```

Notes:
- `mstar_send_magic_ATF` reports `Can't Booting CPU 0 Skip` under
  `SMP=1` (no secondaries to release) but succeeds with `SMP=4`, which is
  required for BL31 to bring up the cluster and hand off to BL32.
- Secondary cores remain parked in `Bootram_SecondaryCore` until BL31's
  magic handshake releases them; with `SMP=4` they are released and
  `BL3-1: Initializing BL3-2` (OP-TEE) is reached.
- BL31's real vector table is at `0x5e80b800` (it writes `msr vbar_el3`
  at `0x5e801034` during init); its SMC dispatcher sits at
  `VBAR+0x600 = 0x5e80be00` (`msr daifclr` → `esr_el3` EC check for
  SMC64=0x13 / SMC32=0x17).

## RESOLVED — OP-TEE (BL32) init completes; U-Boot boots

With `SMP=4` + `SEED_TEE`, BL31 reaches `BL3-1: Initializing BL3-2` and
OP-TEE (BL32, AArch32 at `0x5e9xxxxx`) runs to completion. Two register
models were needed, both reverse-engineered from the OP-TEE Thumb driver
(dumped via `pmemsave` + `objdump -M force-thumb`):

1. **TSP0 DMA done flag** — `0x1F202BE8` = `TSP_CTRL` (NON_PM `0x15F4`).
   OP-TEE polls bit3 (0x8) = "transfer complete" (loop at `0x5e9dbba8`).
   `ch_m7322_riu_read` sets bit3 on `TSP_CTRL` reads.

2. **Secure-command status** — after the DMA poll, OP-TEE issues secure
   commands through a mailbox: it writes a command code to
   `SECISR_ACKCODE2` (`0x1F202B04`, NON_PM `0x1582`) — `0x100` then `0x4000`
   — then waits for `[0x2B04]==0` AND `[0x2C04]==code`. `0x1F202C04`
   (NON_PM `0x1602`) is the engine's completion-status register. The
   stateful RIU echoed the ack write back, so both conditions failed and
   the driver retried forever (the "same loop" seen on UART/trace).
   `ch_m7322.c` now records the `0x2B04` write into `ch_sec_cmd_code`,
   returns 0 on `0x2B04` reads (ack consumed) and `ch_sec_cmd_code` on
   `0x2C04` reads (instant completion).

Result: OP-TEE finishes init (incl. RPMB/secure-storage crypto), BL31
hands off, and **U-Boot 2011.06 boots in RAM** (`U-Boot at: 24C00000`,
DRAM 86 MiB, eMMC 3.63 GB, MAC detected). Boot then reaches
`Secure_doAuthentication` → **secure-boot signature check FAILS**
(`Auth CustomerKeyBank FAIL`) → `jump_to_console` → `<< MStar >>#`.

## RESOLVED — REE CustomerKeyBank authentication is absent, PATCH AUTH applies

The `Secure_doAuthentication` failure seen in U-Boot is the customer
keybank validation (`Auth CustomerKeyBank FAIL`), not a kernel-image crypto
emulation bug. Offline verification shows that the emulated RSA modular
exponentiation and SHA-256 both reproduce the guest values exactly. The
mismatch is key material: this TV does not contain a valid REE/customer
keybank, so the same authentication also fails on real hardware and drops to
the console. The TEE keybank used for OP-TEE/armfw is present and does
authenticate correctly.

The hardware workaround documented in chiqtvhack is **PATCH AUTH**: once
U-Boot is resident in DRAM, overwrite the `Secure_doAuthentication` prologue
with `mov r0, #0; bx lr` (`e3a00000 e12fff1e`). This is a runtime-only
operator patch; it does not modify the eMMC image and is lost on reboot.

The emulator reproduces the effect of that workaround. When
`CH_PATCH_AUTH=1` (the default in `tools/start.sh`; set `PATCH_AUTH=0` to
disable), QEMU scans the relocated U-Boot window below `0x24c00000` for the
known prologue bytes (`e59fc3f0 e92d4ef0`) and patches them once in DRAM at
`0x24c4a71c`. The patch is applied as soon as the relocated image appears so
that an unattended emulation can continue; this is earlier than the manual
hardware procedure, which patches at the console after the first failure.
It is intentionally a model of the hardware hack, not a claim that secure
boot validated the missing keybank.

With PATCH AUTH the keybank error disappears and U-Boot enters its normal
boot path. The next emulation bug exposed there was the PM SAR ADC idle
state: zeroed ADC registers decoded as `KEYPAD_FORCEUGRADE_KEY` and wedged
the USB-upgrade wait at `Ticking:`. The reset state now models all eight
unpressed ADC channels near full scale (`0x3fc`, bits [9:2] read as `0xff`).

Current frontier after those fixes: U-Boot reports the correct idle key
(`u8KeyPad_KeyVal [0xFF]`), enters the normal boot path and completes the
first panel/MOD initialization. It now reaches `[AT][MB][bootlogo begin][0]`
and starts reading boot-logo data from eMMC.

The former data abort after `g_ptr_XCExtendRiuBaseAddr = 1F600000` was a
memory-map gap rather than a panel-driver exception to suppress. The faulting
store targeted `0x1f661b48`; the emulated XIU aperture initially ended at
`0x1f640000`. M7322 U-Boot RIU tables show that this aperture carries the
high non-PM banks, including the direct scaler/XC and GOP register banks, so
the XIU window is now 4 MiB. The exact visible abort PC was the U-Boot abort
trampoline, not the faulting instruction; the faulting access was the store
near the return address (`0x24ce9d74`). With the aperture corrected the abort
is gone and panel initialization logs `LINK TYPE = EXT` plus the Vx1 division
messages before boot-logo loading.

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

## BL31 SMP secondary-release deadlock — root cause (2025-12-10)

Secondary cores deadlock after `ramlog_init` waiting for a release that never
completes. Fully reverse-engineered protocol:

- Mailbox `MCT` at `0x2010396c` (pointer in `[0x20080000]`), layout
  `{target_pc @+0 = 0x5e801c10, id @+4 = 0xfac0|cpuid}`.
- The **primary CPU correctly writes `0xfac0|cpuid` to `MCT+4`** (verified:
  `MCT+4` holds `0xfac1` and persists) and does `sev`, then waits for an
  acknowledge before releasing the next core. This is a strict sequential
  one-at-a-time release.
- `Bootram_SecondaryCore` (`0x20100a80`) is meant to poll `MCT+4` and jump to
  `MCT+0` when its own id appears. But the kicked cores end up instead in a
  hardcoded BL31 wait loop at `0x5e802364` polling **`0x5e81f244`** (wfe; `dc
  civac`; `ldr [x20,#4]`; cmp `0xfac0|cpuid`; b.ne). That is a *different*
  address from `MCT+4` (`0x20103970`), so nothing they poll is ever written.

The mismatch is the bug: the primary writes the release at `0x20103970` while
the cores spin on `0x5e81f244`. The correct emulation fix is a **bidirectional
bridge**:
  - forward: copy `MCT+4` (`0x20103970`) -> `0x5e81f244` (deliver the id)
  - backward: when a core consumes it by clearing `[0x5e81f240]` (its ack),
    mirror that clear to `MCT+0` (`0x2010396c`) so the primary sees the ack
    and proceeds to release the next core.
A forward-only write is insufficient (no ack path) and writing the id directly
races the primary's own writes (`Can't Booting CPU 0` error). Behaviour is
timing-dependent/flaky (sometimes the chain reaches `<< MStar >>#`).

Implemented in `ch_m7322.c`: `ch_m7322_bridge_release()` copies `{target,id}`
into the BL31 wait slot, waits for the consumer to clear the id, then clears
the MCT target/id as the primary's acknowledgement. With SMP=4 all three
secondaries reach the BL31 dispatcher (`x21=0xfac1/2/3`) and
`mstar_send_magic_ATF` reports 460.

## RESOLVED — OP-TEE post-ramlog AESDMA2 deadlock (2025-12-10)

After the SMP release fix, CPU0 still stopped after `ramlog_init` in a Thumb
timeout loop at `0x5e90c440`/`0x5e9e1f56`. The underlying driver was polling
bit16 of the combined u16-lane status pair at `0x1F227B40+0xb8/+0xbc` — bit0
of the high lane — for a second AESDMA-compatible engine, distinct from the
SBoot engine at `0x1F247940`.

The OP-TEE driver layout is the same front-end as the first engine:

- control/mode: `+0x00/+0x04` (start is bit0 of the low lane)
- source/length: `+0x08/+0x0c`, `+0x10/+0x14`
- destination/end: `+0x18/+0x1c`, `+0x20/+0x24`
- key/IV lanes: `+0x40..+0x5c`, `+0x60..+0x7c`
- completion status: bit0 at `+0xbc`

The observed init operation encrypts the constant `MSTAR_GEN_EXT` as one
16-byte CBC block. `ch_crypto.c` now models this second engine and completes
it synchronously. Hidden eFuse keys cannot be reproduced, so keysel-backed
operations use the programmed key bytes (zero when no key is programmed); this
is not bit-exact hardware cryptography, but encryption/decryption remains
self-consistent inside the emulator and, most importantly, the done bit is
hardware-owned. Result: two AESDMA2 CBC operations complete and the stock boot
again reaches `jump_to_console start!!` / `<< MStar >>#` with SMP=4.

## Display subsystem — first synthetic pixels (2025-12-10)

The panel-init data abort is no longer present after widening the XIU aperture
(`4789e22`). The stock boot reaches panel initialization and `[bootlogo begin]`
and then performs large boot-resource eMMC reads. No stock GOP programming had
been observed yet at the first display validation point; the CPU appears to be
in decode/processing rather than in the old abort path.

A first native QEMU display pipeline is now implemented in
`qemu-overlay/hw/arm/ch_display.c`: the machine creates a `QemuConsole`, scans
the direct GOP/GWIN banks in the RIU backing store, reads enabled framebuffers
from guest memory and composites them into a `DisplaySurface`.
`DISPLAY_BACKEND=sdl` or `gtk` in `tools/start.sh` opens the corresponding
native window while preserving the existing UART setup. Since the interactive
launcher update, the default auto mode selects SDL when a desktop display is
available and falls back to `-display none` otherwise; `--headless` selects
headless mode explicitly.

The first hardware-independent validation passes: `tests/display_test.S`
programs GOP0/GWIN0 and `tools/smoke_display.py` verifies an exact 640x480
ARGB8888 colour-bar screendump headlessly (`CH-EMU DISPLAY COLORBAR OK`).
This validates guest-memory scanout, framebuffer address decoding, pitch,
pixel unpacking and QEMU console integration. It does not yet validate the
stock firmware bootlogo, XC scaling, panel timing, VSync or all colour modes;
see `docs/display-emulation.md` for the remaining model boundaries.

## Bootlogo pipeline progress (2025-12-10)

The bootlogo stall after `create instance` was identified as a NJPD JPEG
completion wait at the NJPD1 status byte lanes (`0x1F2464B0`). The firmware
had loaded a real 60082-byte JFIF stream into the MRC ring and programmed a
MWC output buffer at MIU0 offset `0x0ac42000`. `ch_jpeg.c` now performs a
synchronous baseline JPEG decode with host libjpeg and sets the decode-done
status. The first observed decode completes as 1920x1088, 4,177,920 bytes of
packed YUV422 ending at MIU0 offset `0x0b03e000`.

The next stall was not JPEG: Utopia's GE driver waited for a nonzero command
queue free count. `ch_ge.c` now reports idle queue capacity and executes the
first synchronous bitblt. The stock firmware blits the decoded 1920x1080 image
into a YUV422 GOP framebuffer at bus address `0x34400000`, programs
GOP2G/GWIN0, exits the bootlogo path, and reaches the next independent boot
milestone (`do_BootKL` / kernel image loading). This is a major display-chain
breakthrough, though final on-screen validation of colour and composition is
validated: a headless QEMU screendump shows the white CHiQ logo on black with the same dominant-pixel counts as the reference JPEG. No firmware-derived screenshot is committed.

## Stock kernel reaches userspace (2025-12-10)

The post-bootlogo `do_BootKL` failure is resolved for the stock encrypted
kernel path. The FCIE model now understands the v5 ADMA descriptor format,
translates MIU-relative scatter-gather addresses, serves CMD8/EXT_CSD and
CMD17/CMD18 data into guest memory, and keeps volatile copy-on-write sectors
for CMD24/CMD25 writes. The backing eMMC image remains read-only across QEMU
runs; writes are visible only until QEMU exits. This matches the current test
requirement while avoiding accidental modification of the reference image.

Several exact M7322 hardware handshakes were required after the kernel
started:

- the architected timers are now wired to the correct per-CPU GIC inputs;
- the AArch32 `DBGDIDR` identification used by the vendor kernel is exposed;
- the CA55 frequency-measurement unit reports a completed reference count;
- the global timer block used by `chip_clocksource_init` is present;
- the SDIO/FCIE reset sequencer at RIU `0x241efc` completes its busy bits;
- the SDIO `MIE_EVENT` register at `0x241e00` is write-one-to-clear;
- the DVFS analog-misc LPF sequencer reports `reg_lpf_low2high_done` at
  `(0x110c00 + 0xba) << 1 = 0x221974` after `reg_lpf_enable` is written.

With those pieces the stock kernel mounts enough of the vendor rootfs to run
`/etc/init.d/rcS`, create the mmcblk partition devices, load the service
manifests, start `svcmgr`, and enter the system/DirectFB initialization
sequence. This is no longer merely kernel initialization: stock userspace is
executing.

The remaining slow scan is the empty SDIO/MMC1 slot repeatedly reporting
`error -22 whilst initialising SDIO/MMC card`; it delays boot by hundreds of
guest seconds but does not prevent userspace from starting. The current
display-system frontier is `KDrv_XC_2DMLoad_CheckStatus ... mload timeout`
while the stock services initialize XC/DirectFB. TEEC/HDCP trusted-application
session failures are also visible; they may be expected for missing secure
content keys and need separate validation against the real television.

## 2026-12-11 — IP authentication fixed, boot reaches late userspace

Validated end to end (commit 162dedb):

- `[Utopia][IPAUTH]: [Auth OK]`, `AUTH STATUS:1`
- the msrv abort / application restart loop is gone
- boot now proceeds into tvos main: DirectFB bootlogo layer setup,
  `MApi_GOP_InitByGOP`, services starting

New frontier (post-auth failures, in boot order):

1. `tvos main, Service_Instantiate() failed on 'MountNotifierService_Instantiate'`
2. GOP ioctl error `[GOPIoctl] ERROR on cmd` during bootlogo setup
3. repeating `[IIC] Write/Read slave ID 0x80 failed` — probably the DVFS
   voltage regulator control bus (`SysDvfsCpuPowerInit` errors precede it);
   no such device exists in the emulator
4. steady-state alternates `waiting socket...` with the I2C errors

Root causes still open from before: GE MMA/IOVA translation never learns
mappings (vendor OP-TEE wire format undecoded; the kernel-overlap guard
still does the protective work), UART input path not functional.

## Update 2026-12-11 (2) — clock warp FIXED: cntfrq=12 MHz

The ~5x guest-clock warp is root-caused and fixed. QEMU defaults the ARM
architected timer to 62.5 MHz (GTIMER_BACKCOMPAT_HZ) while the M7322
vendor kernel timekeeps against the hardware 12 MHz frequency; the ratio
62.5/12 = 5.208 exactly matches the measured warp (5.9 guest seconds in
1.1 wall seconds on a busy boot window -- a pure frequency mismatch, not
idle fast-forward, since busy phases showed the same ratio). Scaling the
A9 gtimer conversion as an experiment had zero effect, proving the
legacy a9gtimer block is not the kernel timekeeping source.

Fix: `cntfrq=12000000` is set on the cpus in `ch_cpu_ram_at`; measured
post-fix ratio is 1.02. Consequences: userspace timeouts now expire at
correct times (chicken's TimerManager connect retry loop was the visible
victim), and the IR-phase stall dynamics change since msleep-based
delays are no longer compressed.

## Update 2026-12-11 (3) — vsync alive, UART irq wired, display root-caused to userspace

Post-clock-fix validation boot findings:

- **GOP vsync delivery confirmed working**: PC sampling catches the guest
  inside `MHal_GFLIP_IsVSyncInt`/`MDrv_GFLIP_ProcessIRQ`/`MDrv_GFLIP_ClearIRQ`
  during normal operation, with zero rcu stalls (50/50 duty-cycled level irq).
- **The display pipeline itself is correct**: GE clears a 1920x1080 ARGB8888
  framebuffer at 0x207eb000 to black and GOP2 scans it at pitch 7680 with
  alpha 255. The on-screen multicolour noise is NOT a scanout bug: the UI
  allocates and clears the framebuffer, then the userspace graphics chain
  fails (chicken/cobalt socket), the memory is freed and reused by unrelated
  data, and scanout faithfully shows that garbage. Black-then-noise is the
  signature of correct emulation of a dead UI.
- **chicken no longer asserts on TimerManager**: with correct time the
  connect retry loop waits real seconds and `[SVCMGR] add_service
  mstar.TimerManager` completes in time. Next failure in chain:
  `[WUIS][CobaltSocketClient] ConnectTo Socket connect failed, errno: 2`.
- **UART input root cause**: the 16550 mmio uart was created with a NULL
  irq, so rx bytes never interrupted the 8250 driver. Real TV
  /proc/interrupts: `32: ... GIC-0 32 Edge serial` -- wired to pin 0.
  Real TV irq map also confirms: GOP=52, IR=130, ehci usb1/2/3/4=65/39/68/94.
- **IR stall (~625 s) is a pure timer sleep**: all cpus sit in
  cpu_v7_do_idle during the stall; the sleeping waiter is invisible to PC
  sampling. Not a polling/retry loop. Stalls ends reproducibly at guest
  time ~628 s when the kernel execs init. Open: which wait it is; a debug
  eMMC image with `initcall_debug ignore_loglevel` in bootargs (replacing
  `quiet`) was prepared via /tmp/emmc-debug.img (envfix format: crc32(zlib)
  over 0xFFFC bytes at eMMC 0x674000+0x684000, rescue pair 0x6e0000/0x6f0000).

## Update 2026-12-11 — userspace reached; IR-phase stall analyzed; audio panic frontier

The boot is **not stuck** after `[IR_DEBUG] mstar_ir_balance_file_clean`:
it pauses for a reproducible ~120 host-seconds (~623 guest-seconds, the
guest clock runs about 5x fast during idle phases) and then continues
through init, e2fsck, service startup (`Join success` for SystemService,
MountService, VoldService, NetworkService, tee-supplicant) and into the
TV middleware. On the real TV this phase is instant.

Stall analysis (open): the stall is timeout-bound and reproducible
(628.2 guest seconds at `start init` every time). PC sampling showed a
kernel thread inside the mstar I2C retry loop, and the MMIO heatmap
showed sustained ~22k/s polling of GPIO54/55_IN plus SDIO0/FCIE traffic.
However neither the MIIC FSM model nor the GPIO54/55 pull-up model nor
forcing the input bits high removes the stall, and memory scans found no
thread permanently inside the I2C code. The GPIO input polling may be a
red herring (a background keypad/IR thread); the actual waiter is
unidentified. Likely candidates: IR decoder firmware handshake, or a
clock/timer drift artifact (guest time advances ~5x faster than host
time, so every msleep-based timeout is compressed — investigate the
arch-timer frequency reported to the kernel).

New frontier after the stall: the boot reaches audio initialization and
the kernel deliberately panics:

    Kernel panic - not syncing: mstar panic
    HAL_AUDIO_CheckVersionInfo+0xd0/0x178 [utpa2k]
    MDrv_SOUND_Init -> _MApi_AUDIO_Initialize -> AUDIOIoctl
    Comm: InitSSoundthrea

The audio DSP is a separate core whose firmware never runs in the
emulator, so the version info it normally publishes in shared memory is
missing and the driver panics the kernel on purpose.

RESOLVED (2026-12-11): reversed from utpa2k.ko, the check compares a
halfword at utopia-shm+0x25D54 against 0xDF95 and panics otherwise.
Live-TV /dev/mem scans located the published structure at physical
0x31a4bc80 and 0x4344bc80 (identical copies: `95 df 00 00 01 00 00 ab`
then ff-fill and DSP counters), but the shm physical address is
allocation-dependent and does NOT line up in the emulator, so seeding
those addresses alone does not fix the panic. The machine now does both:

1. `ch_audio_shm_poll` seeds the measured post-DSP-boot bytes at the
   two measured physical addresses every 50 ms (harmless if unused;
   disable with CH_NO_AUDIO_SHM=1), and
2. scans guest RAM for the `movw r2, #0xdf95` immediate inside
   HAL_AUDIO_CheckVersionInfo and rewrites the following `cmp r3, r2`
   into `cmp r2, r2`, making the deliberate panic unreachable
   (same technique as CH_PATCH_AUTH; disable with CH_NO_AUDIO_PATCH=1).

With the patch applied the kernel panic is gone and boot continues far
into userspace: BIGBANG launches chicken, WUIS/CobaltSocketClient
services run. Current frontier: userspace services waiting on sockets
(`waiting socket...` spam, CobaltSocketClient connect errno 2) - the
audio DSP itself is still unemulated, so sound ioctls will not function.

## Post-audio-panic userspace state (2026-12-11, commit 29284c7)

With the audio version-check bypassed the boot runs panic-free deep into
userspace (BIGBANG launches chicken, Cobalt/WUIS services, MNGR app
manager auto-starts applications). Three emulator-specific defect loops
dominate the UART log afterwards; none of them occur on the real TV
(verified against analysis/logs/rb.log):

1. `waiting socket...` (~95% of the log) — printed by the MountNotifier
   thread inside libmsrv_common.so (near "ERROR! fail to run mount
   notifier thread", /sys/block scanning and EV_MOUNT_NOTIFIER posts).
   On the real TV it appears only 4 times transiently. Presumably a
   netlink/uevent or service socket that never becomes ready.
2. `[irserv] starting dev=/dev/input/event0` every ~12.5 s — irserv
   restart loop. Zero occurrences on the real TV. No input device is
   ever registered by the kernel in the emulator (no `input:` lines at
   all), so /dev/input/event0 has no driver behind it. Note: the IR
   stall theory connecting this to `mstar_ir_balance_file_clean` is
   disproven — on the real TV no "end" print follows either, the
   function is just a synchronous file deletion.
3. `NNNN write fail = X` interleaved with Cobalt mstar_setting.cc log
   lines — inside the browser engine processes; also absent on TV.

Other observed userspace noise: libTTSClient.so missing (probably also
on stock), insmod ntfs-3g.ko missing, TEES teefs_path.ini missing.

Useful facts: the rootfs starts dropbear sshd and a bindshell on TCP
:2323, but the machine is launched with `-nic none` so neither is
reachable; UART RX injection into the guest shell does not currently
work (uart-input.sock bytes never reach the shell — UART rx path in
the machine is unimplemented). Live inspection of the guest therefore
still has no channel; fixing UART RX or adding a network device are
the two candidate enablers.

## Graphics path analysis (2026-12-11 evening)

Instrumented ch-display GWIN decode (logged on every signature change).
Findings from a full SDL boot:

- Scanout parameter decode is CORRECT: gop2 bootlogo plane fmt=5
  (ARGB8888) addr=0x207eb000 pitch=7680 1920x1080; gop1 video plane
  fmt=9 (YUV422) addr=0x34400000 pitch=3840 - all sane values.
- Framebuffer memory is NOT noise at scanout time: fb at 0x34400000
  holds proper YUV422 black (0x80/0x00 pattern), bootlogo fb holds real
  written data. The earlier noise screenshot was a transitional artifact.
- OP-TEE IS responding to SMCs in the emulator (ch-smcarg dumps show
  live request/response traffic at shm 0x5f908000/0x5f909000, funcs
  6/0xa/0xd with pointers+sizes) - the MMA service is not dead.
- REAL BLOCKER: after the bootlogo phase all GWINs end up DISABLED and
  never re-enable. tvos (PID 1450) fails to initialize its DirectFB
  display layer:
      DirectFBError [pDfb->GetDisplayLayer() failed]: Initialization error!
      DirectFBError [pLayer->SetGOPExtAdjust() failed]: General failure!
      [DFB] Set GOP CSC tuning fail, enResult=0
  i.e. GOP configuration ioctls fail verification in the emulator.
  Next: reverse which GOP register writes/reads the CSC tuning and
  ext-adjust ioctls depend on, model the missing register semantics in
  the RIU/GOP banks.

## GOP ioctl failure chain reversed (2026-12-11 night)

Kernel-side reversal of the failing ioctl path in utpa2k.ko:

    MApi_GOP_SetGOPCscTuning (ioctl wrapper, forwards cmd 0x26)
    -> Ioctl_GOP_SetProperty -> MDrv_GOP_CSC_Tuning (0x24a6f4)
    -> MDrv_GFLIP_CSC_Tuning (0x23e75c) -> _MDrv_GFLIP_CSC_Calc + writes

MDrv_GFLIP_CSC_Tuning only computes the CSC matrix and programs it
through the GFLIP hardware command queue. GFLIP queue entries are
consumed by hardware ON VSYNC - the emulator never generates GOP/XC
vsync interrupts, so queued flips never complete, read-back
verification fails, the ioctl returns error, and DirectFB layer init
dies (`GetDisplayLayer() failed`). The same missing vsync is the most
plausible root cause of the whole display-layer failure family (CSC
tuning, SetGOPExtAdjust, layer init).

NEXT IMPLEMENTATION TARGET: emulate the XC/GOP vsync interrupt -
identify the irq number the kernel GOP/GFLIP drivers request, the
vsync status/ack registers in the XC banks, then raise the irq at 60 Hz
in ch-display or a new timer and implement the status bit semantics.
Also note MDrv_GOP_TLBEnable exists in the same ioctl path: the GOP has
a real TLB for IOVA translation of GWIN fetches, which will need the
same attention once vsync unblocks layer init.

## GOP vsync emulation (2026-12-11)

The DirectFB display-layer init chain (GetDisplayLayer / CSC tuning /
SetGOPExtAdjust ioctls) goes through the kernel GFLIP driver, whose flip
queue is consumed at panel vsync. Emulation added in ch_m7322.c:

- 50 ms vsync tick sets the VS0 status bit (bit8) in the GOP INT status
  registers (bank-mapped offsets 0x240420/0x240a20/0x241420) and pulses
  GIC SPI 20 (E_IRQ_GOP, linux irq 52 with 1-to-1 SPI mapping).
- The irq MUST be pulsed, not level-driven: the first level-driven
  version wedged cpu0 in the irq handler (bit never acknowledged
  quickly enough -> line stuck high -> infinite re-entry, 117+
  rcu_preempt stalls, boot never reached userspace). With the pulse
  model: zero RCU stalls, zero panic, boot reaches BIGBANG/Cobalt
  userspace again.
- Driver-side clear path: masking the interrupt (bit0 set in the INT
  register) clears the latched VS0 status bit in the emulated register
  block; the status bit is refreshed every tick regardless.

Also fixed in the same round: the GE command-queue status emulation
(CH_GE0_BASE+0x1c) now reports 16 free entries in both the CMDQ1
(bits 7:3) and CMDQ2 (bits 15:11) fields - MHal_GFLIP_IsTagIDBack
requires >= 16 in both before treating a flip tag as consumed, and the
previous idle model failed that test, blocking the entire GFLIP path.

Note: the "BootLogo is using DFB Layer [2]" + GetDisplayLayer warning
sequence ALSO appears on the real TV (boot_test.log) - it is stock
behaviour, not an emulator defect.

Remaining for visual validation: boot in the default SDL mode (or with
`DISPLAY_BACKEND=sdl`) and check whether the GWINs stay enabled past the
bootlogo phase and the scanout shows the real UI.

## IR remote control emulation (2026-12-11)

The mstar fulldecode IR decoder interface is emulated in the PM register
block (RIU window bytes 0x7b00-0x7bff, u32-spread):

- injected key byte appears in REG_IR_CKDIV_NUM_KEY_DATA bits [15:8]
  (byte 0x7b51), matching what the kernel driver reads
- IR_FIFO_EMPTY (bit 9 of the u32 at 0x7b58) is generated from the
  software fifo state; the driver pops the fifo through
  REG_IR_FIFO_RD_PULSE (0x7b60) writes
- injection raises FIQEXPL_IR_IN (hwirq 34, linux irq 66) as a pulse

Host-side injection: write one hex byte to /tmp/ch-ir-inject; the 50 ms
kick timer picks it up, writes the key byte and pulses the FIQ.

GTK remote control: tools/ch_remote.py - wide-strip button grid
(power/numbers/volume/channel/navigation/colors) designed to sit below
the emulator window. Scancodes use the mstar IRKEY table; if the CHiQ
remote uses different scancodes they can be remapped in KEYS.

## IR delivery validated end-to-end (2026-12-11)

Injected keys are consumed by the guest driver: read of KEY_DATA returns
the scancode in bits [15:8] (0x46 POWER, 0x07 MENU observed), the driver
double-checks the fifo status and pops through REG_IR_FIFO_RD_PULSE.

CRITICAL qemu lesson: qemu_irq_pulse is invisible in TCG mode - it
asserts and deasserts within a single event-loop step, so the vcpu never
observes the level and the interrupt is always lost. Interrupts must be
level-held until the guest acknowledges (for IR: held while the fifo is
non-empty, dropped when the driver pops). The same root cause explains
why the pulsed GOP vsync never reaches the GFLIP handler either.


## 2026-12-11 late — UART input + mmc scan investigation

### UART input: works end-to-end but RX irq delivery is erratic
- Wiring validated: GIC irq 32 = pin 0 (32 - GIC_INTERNAL), kernel boot log shows
  `serial8250: ttyS0 at I/O 0xfd201300 (irq = 32) is a 16550`.
- Instrumentation (temporary, vendor/qemu/hw/char/serial.c, gated by
  CH_SERIAL_TRACE env): `ch-serialrx` / `ch-serialirq` in the -D trace log.
- Input chain relay(uart_timestamp.py) -> qemu unix chardev -> serial.c works:
  injected bytes reach serial_receive1, IER=0x05 (RDI+RLSI armed by kernel).
- PROOF input reaches the guest shell: after boot, the ttyS0 shell executed
  buffered injections (`-/bin/sh: @echo: not found`, `./BrickTerminator:
  Permission denied` lines at shell start).
- PROBLEM: RX bytes pile up in the hardware fifo (fifo=13 seen) and are
  drained only in bursts. Hypothesis: RX irq (iir 0x04/0x0c) does not get
  serviced promptly by the kernel; input is processed when the kernel enters
  the shared irq line handler for TX(0x02) reasons. CTI raises DO occur
  (41 iir=0x0c raises in trace) but draining lags. Suspects: CTI fifo timeout
  timer behavior in qemu serial.c, GIC edge config (TV shows irq32 Edge),
  or tx/rx irq priority interplay. NOT yet fixed.
- Test procedure: inject via UART_INPUT_SOCK, drain tty junk with ~30
  newlines, then send commands. Probe script at /tmp/probe.sh.

### mmc scan stall: 624s of total fcie silence, then instant scan
- Scan-trace instrumentation (transition-filtered, CH_SCAN_TRACE env,
  window RIU offsets 0x2225f0..0x222700) proves: after probe-time accesses
  (guest ~1-2s) the driver does NOT touch fcie hardware AT ALL for 624s;
  then the scan runs and completes instantly, no retries.
- Conclusion: not an fcie command-completion/irq problem. The delay is in
  probe or scan triggering BEFORE hardware access — suspect clock/power
  waits in CLKGEN/PM registers outside the fcie window, or a fixed ~600s
  timeout. Driver source found: analysis/sdk/amazon-mstar-t22/kernel/
  mstar/t22/4.9/drivers/mstar2/drv/mmc/mstar_mci_v5.c (mstar_mci, eMMC
  share-IP with sdio, eMMC_LockFCIE mechanism, async probe likely).
- Note the probe has `while(1)` if FCIE_RESERVED_FOR_SW != driver version —
  NOT the current failure (scan does complete), but check this register on
  future boots.
- Kernel initcalls all complete by guest 2.8s (probe likely async).

## 2026-12-11 — EMAC/Albany ethernet model, first implementation

Reverse engineering of the stock kernel tree confirmed that the U43H7L uses
the MStar EMAC v3 driver (`mdrv_emac_v3.c`) with `CONFIG_ETHERNET_ALBANY=y`,
`CONFIG_EMAC_TX_4_QUEUE=y`, memcpy RX descriptors and delayed RX interrupts.
Relevant hardware facts:

- classic EMAC registers live in XIU32 bank 0x1d21 (RIU bytes 0x3a4200+),
  logical offsets doubled;
- Julian extension registers live in XIU16 bank 0x1020 (RIU bytes
  0x204000+), with 16-bit halves four bytes apart;
- the internal Albany PHY is directly memory-mapped at bank 0x32
  (RIU bytes 0x6400+), one u32 per MII register;
- ethernet is linux irq 41, hence QEMU GIC input pin 9;
- TX in the stock configuration writes a MIU0-relative buffer address to TAR
  and the length to TCR; RX uses 256 pairs of `{addr,size}` descriptors,
  `addr bit0=DONE`, `bit1=WRAP`, and packet lengths include four FCS bytes.

`ch_m7322.c` now implements a first functional model: probe/register storage,
Albany PHY link-up/autonegotiation-complete responses, synchronous TAR/TCR TX
to a QEMU netdev, RX descriptor population, read-clear ISR, inverted IMR
semantics, delayed RX interrupt status, and level-held irq delivery.
`tools/start.sh` now creates `-netdev user,id=ch-net0,hostfwd=tcp::2222-:22`
(`SSH_HOSTFWD_PORT` overrides the host port).

QEMU in this tree did not have slirp compiled in. libslirp 4.7.0 was built
locally under `build/libslirp-install` (not committed), QEMU was reconfigured
with `--enable-slirp` and an rpath to that local library, and rebuilt
successfully.

Validation notes (2026-12-12 early):

- The repeated rcu_preempt dumps after RTC init are not an EMAC interrupt
  storm. PC sampling mostly shows idle CPUs, IPI handling, DVFS measurement,
  and the known GFLIP/vsync polling loop. They remain noisy but benign.
- XIU32 register decoding was rechecked: logical Cadence offset N is backed
  at RIU byte `0x3a4200 + N*2`. Thus a monitor dump showing `0x803` at byte
  0x3a4208 is CFG=0x803 (100/full plus the driver base value), and `0x1ff8`
  at byte 0x3a4228 is the expected all-idle TSR state. The kernel driver
  therefore reaches probe/register initialization successfully.
- Before userspace opens the interface there is naturally no TX/RX activity;
  the only trace lines are CFG3 writes and ISR/delay-status reads. Network
  validation remains blocked behind the long pre-userspace stall and the
  audio userspace failure, not behind an observed EMAC probe failure.
- Do not treat SSH hostfwd acceptance alone as guest SSH success: slirp
  accepts the host connection before the guest endpoint exists.

Audio-patch reliability bug found during this validation: the runtime scan
patched only the first `movw r2, #0xdf95`/`cmp r3, r2` match in RAM. That
first match can be the rootfs `utpa2k.ko` bytes sitting in page cache, while
the relocated executable module text is a later copy; the kernel then still
panics in `HAL_AUDIO_CheckVersionInfo`. The scanner now patches every match
found in a complete RAM pass and keeps scanning until at least one utpa2k
copy has appeared (the module is loaded late in userspace). Rebuilt but not
yet validated to SSH because the test boot was still inside the known
pre-userspace stall when stopped.

## 2026-12-12 — SDIO IRQ and eMMC scan narrowing

Debug boot with `initcall_debug ignore_loglevel` shows that the empty SDIO
slot scan was a real emulator bug, not harmless noise: command completion
set `SDIO MIE_EVENT bit1`, but the IRQ was delivered with `qemu_irq_pulse`.
As documented for this TCG machine, pulse IRQs are invisible because raise
and lower occur in the same event-loop cycle. The Linux handler therefore
never ran and the vendor driver timed out repeatedly with
`wait sdio mie evnet ... event=0000`. The SDIO interrupt is now level-held
from `(MIE_EVENT & MIE_INT_EN) != 0`; the timeouts disappear and empty-slot
probe errors become fast `Err 16h` no-card responses.

The remaining root-device stall is narrower than previously documented:
FCIE commands do appear early and reach `CMD0/CMD1/CMD2/CMD3/CMD9/CMD7`,
EXT_CSD DMA (`CMD8`), then `CMD6` writes for EXT_CSD[175], [34] and [185].
After the final `EXT_CSD[185] 0x01 -> 0x01` the FCIE trace stops. This is
not “no scan at all”; the scan or vendor clock/pad transition reaches the
high-speed mode switch and then stalls before the next data command.
`mstar_mci_set_ios()` and the pad/clock/timing path are the current prime
suspects. A secondary missing-hardware bit was fixed meanwhile: the
synthetic eMMC now reports DAT0 high (`FCIE_SD_STATUS bit8`) because the
card never holds DAT0 busy. That bit is required by the vendor driver's
`eMMC_FCIE_WaitD0High()` loops, but the first test still stops at the same
post-CMD6 point, so at least one further clock/pad-model piece is missing.

The audio scanner was further corrected after the previous commit: it now
uses `memchr` and keeps scanning continuously, because the executable
relocated `utpa2k.ko` copy can appear only after earlier page-cache copies
have already been patched. Byte-per-word whole-RAM scanning every 50 ms was
also measurably slowing boot. Validation of the panic bypass is still
blocked behind the MMC root-device issue.

## 2026-12-12 — Ethernet TX/RX and SSH validated end-to-end

The earlier interpretation of the eMMC scan as a permanent post-CMD6 stall
was wrong. With a longer trace the FCIE activity continues far beyond the
apparent final `CMD6`: repeated `CMD23/CMD25/CMD18` sequences are ordinary
block-device I/O rather than a tuning hang. The scan eventually exposes
`mmcblk0`, the kernel mounts `/dev/mmcblk0p12`, userspace starts, and the
patched customer hook reaches `dropbear starting`. The long boot time is
therefore primarily an emulation-performance/boot-content problem, not a
fatal MMC completion deadlock. The expected HS200 timing-table sectors
134/135 are zero in `/tmp/emmc-debug.img`; whether rebuilding or absence of
those tables contributes materially to the delay remains open.

Two EMAC integration bugs were fixed before the successful validation:

- the NIC client must be a real `NICState` allocated with `qemu_new_nic()`.
  The first implementation used `NET_CLIENT_DRIVER_NIC` but allocated only
  a plain `NetClientState`; the first slirp-delivered packet made core QEMU
  read beyond that allocation in `qemu_get_nic()` and segfaulted;
- short RX frames are padded before descriptor population because the
  driver drops frames whose hardware-visible length (including the four
  FCS bytes) is below 64 bytes.

The experimental `CH_EMMC_ALWAYS_ACTIVE` semaphore probe was a dead end and
was removed; it did not explain the apparent MMC stall and is not needed
for this boot.

Validation on `/tmp/emmc-debug.img` with `CH_EMAC_TRACE=1` and slirp
`hostfwd=tcp::2222-:22`:

- Linux probed the EMAC and userspace opened it: monitor state showed
  `CTL=0x2c`, `CFG=0x843`, `RBQP=0x05600000`, `IMR=0xfdff1bca`, with TX
  addresses in the driver bounce buffers around MIU0 `0x05680800+`;
- the patched customer hook configured `eth0` statically before/around
  dropbear startup;
- a raw TCP connection to `127.0.0.1:2222` received the real guest banner
  `SSH-2.0-dropbear_2024.86` repeatedly, not merely a slirp accept;
- the trace showed bidirectional traffic: guest `tcr` writes and TX frames
  to `52:55:0a:00:02:02`, slirp RX frames deposited in guest descriptors,
  delayed-RX status reads, ISR handling, and descriptor index progression;
- full key-authenticated SSH succeeded:
  `ssh -i ~/.ssh/tv_chiq_key -p 2222 root@127.0.0.1` executed commands in
  the emulated guest. The guest reported Linux `4.9.44+` and
  `eth0 <BROADCAST,MULTICAST,UP,LOWER_UP>` with MAC `00:55:66:00:00:01`
  and IPv4 `10.0.2.15/8`.

This validates the fundamental MStar EMAC model, the Albany PHY responses,
the TAR/TCR TX path, RX descriptor delivery, delayed RX interrupts, QEMU
slirp integration, and SSH reachability. Remaining practical issue: the
boot still takes many host minutes under TCG before userspace is ready,
so iterative validation remains slow.

## 2026-12-12 — ten-minute eMMC delay explained and fixed

The apparent post-`CMD6` eMMC stall was ultimately neither an FCIE hardware
completion bug nor the `PfModeSem` sharing path. The decisive clue was the
almost exact ten-minute delay between the `EXT_CSD_HS_TIMING` switch
(`CMD6`, byte 185) and the following Linux status/data commands.

Linux selects high-speed mode with `mmc_select_hs()` → `mmc_switch(...,
send_status=false)`. Because this host driver does not implement
`card_busy()`, `__mmc_switch()` cannot poll DAT0 after an unblocking CMD6;
it instead performs `mmc_delay(timeout_ms)`. The timeout comes from
`EXT_CSD[GENERIC_CMD6_TIME]` (byte 248, in 10 ms units) for eMMC revision
6 or newer. The synthetic card reported revision 7 but left byte 248 at
zero, so Linux treated the timeout as unspecified and applied its generic
fallback `MMC_OPS_TIMEOUT_MS`, exactly ten minutes. This fully explains the
former delay and why ordinary block I/O resumed afterwards.

The model now reports a realistic nonzero generic CMD6 completion time:
`EXT_CSD[248] = 10` (100 ms). No guest driver patch or semaphore bypass is
used; the experimental `CH_EMMC_ALWAYS_ACTIVE` probe remains removed.

Validation on `/tmp/emmc-debug.img`:

- `mmc0: new high speed MMC card` at guest time about 1.21 s;
- all 21 partitions are enumerated immediately;
- root filesystem `/dev/mmcblk0p12` is mounted at guest time about 1.89 s;
- `dropbear starting` appears about six host seconds after QEMU launch in
  this instrumented test configuration;
- key-authenticated SSH over slirp succeeds and executes commands in the
  guest (`SSH_FAST_OK`), with `eth0` still configured as `10.0.2.15/8`.

This supersedes the earlier statements that the long delay was primarily
ordinary block-I/O volume or generic TCG slowness. TCG remains slow, but
the dominant ten-minute pause was the missing EXT_CSD timing byte.

## 2026-12-12 — USB EHCI root hubs probe successfully

Two small but distinct USB hardware-model pieces were missing.

First, the vendor EHCI glue starts an analog UTMI calibration by writing
`CA_START` at UTMI register `0x3c`, releases it after about 1 ms, and then
spins until bit1 (`CA_END`) appears. The unimplemented RIU store returned
zero forever, so `insmod ehci-hcd.ko` remained permanently in the `Loading`
state. The emulator now completes the calibration while `CA_START` is
active for the four USB ports.

After that fix the module loaded but every controller failed with
`can't setup: -110`. The reason was the MStar register layout: despite the
standard EHCI struct definitions, the vendor `ehci_readl()`/`ehci_writel()`
helpers double logical offsets inside each 256-byte window and access each
logical u32 as two 16-bit halves four bytes apart. A contiguous EHCI
register model therefore put the capability, command and status registers
at the wrong physical locations.

The emulator now implements a minimal spread-register EHCI facade for the
four MStar UHC blocks:

- EHCI 1.0 capability registers with a logical 0x10 capability area;
- one powered root port and no companion controller;
- self-clearing `USBCMD.RESET`;
- `USBSTS.HALT` tracking the inverse of `USBCMD.RUN`.

No USB device model is attached yet; this is only the idle host-controller
register semantics. Validation on `/tmp/emmc-debug.img`:

- `insmod ehci-hcd.ko` no longer remains stuck;
- all four controllers register root hubs `usb1` through `usb4`;
- there are no `can't setup` or `probe ... failed -110` messages;
- `/sys/bus/usb/devices` contains the four root-hub interfaces in the
  guest and the expected Linux IRQs 65, 39, 68 and 94 are registered.

## 2026-12-12 — userspace GOP scanout translated through MMA/IOVA

The noisy userspace scanout was not a pixel-format or DirectFB problem.
GE already had an MMA/IOVA learning path, but GOP scanout read framebuffer
addresses as raw contiguous physical memory. Userspace graphics buffers are
instead allocated through the OP-TEE MMA trusted application as IOVAs in the
`0x2_00000000` window and backed by physically scattered pages, so direct
scanout read unrelated memory and produced pseudo-random noise.

The OP-TEE message parser was also using the wrong ABI. This kernel uses the
legacy `teesmc32_arg` format: a 24-byte header followed immediately by
12-byte parameters. For `MAP_IOVA`, parameter 2 is the physical run list and
parameter 3 is the temporary output cell receiving the assigned IOVA. The
emulator now parses that format, snapshots the run list at SMC entry because
the kernel reuses temporary OP-TEE memory, and learns the resulting page
mappings shortly after the trusted application writes the output cell.
Learned mappings are stored page-granularly; learned allocation ranges are
kept separately so temporary records can be recycled and unmaps invalidate
only the affected range.

GOP scanout now uses the same translation as GE and copies each scanline in
page-sized fragments before decoding pixels. Validation on
`/tmp/emmc-debug.img` produced two direct visual checkpoints:

- the bootlogo changed from noise to a clean centered white CHiQ logo on a
  black 1920x1080 screen;
- after userspace initialization the active planes were
  `gop0` 1280x720 at IOVA `0x2013a1000` and `gop2` 1920x1080 at IOVA
  `0x2007eb000`, and the screen showed the real TV UI message
  `Signal faible ou absent` instead of noise.

This validates the end-to-end userspace display path for the static UI:
MMA allocation tracking, scattered-page translation, GOP/GWIN scanout,
pixel decoding and composition. The implementation is still a learned-model
of the MMA ABI rather than an emulation of the real secure IOMMU page-table
format, so unusual remap pressure may expose remaining heuristic corner
cases.

## 2026-12-12 — audio SE/DEC IDMA busy storm fixed

The endless audio messages were a hardware-status modeling bug rather than
a required DSP emulation step. `HAL_AUDSP_CheckSeIdmaReady()` reads bank
0x11 register 0x2a80 through the MStar byte-swizzled audio window. That is
physical RIU byte `0x1F225500` when the audio base is the non-PM bank at
`0x1F200000`. The IDMA write path sets bit3 or bit4 there to start a DSP
SRAM transfer, then polls the same byte until the bit clears. Hardware
treats these as pulse-like transfer-control bits; QEMU's generic register
store left them set forever, so every transfer looked permanently busy and
userspace printed `DSP SE Idma check ready fail!(200)` /
`[MAD2]ERROR: SE DSP IDMA Busy` continuously.

The emulator now auto-clears bits 3 and 4 of that control byte after writes.
This does not emulate the DSP or move audio data; it only models the
control-bit lifetime needed by the driver state machine. Validation on
`/tmp/emmc-debug.img` after about 45 seconds of userspace showed:

- zero `DSP SE Idma check ready fail` messages;
- zero `SE DSP IDMA Busy` messages;
- only a small fixed number of `Loading the wrong DSP code type` messages
  (ten in the test boot), with no repeated IDMA storm.

The audio DSP/R2 processor and its firmware execution remain unemulated, so
real sound behavior is still out of scope. The remaining wrong-code-type
messages are therefore expected until either the DSP subsystem is modeled
or the audio stack is bypassed at a higher level.

## 2026-12-12 — irserv restart loop root-caused to missing Bluetooth USB device

The repeating `[irserv] starting dev=/dev/input/event0` loop is not an IR
input-device absence. The kernel registers `MStar Smart TV IR Receiver` as
`input0`/`event0` correctly, and `/dev/uinput` exists with the expected
`10:223` char device number. The failure is that opening it returns
`ENODEV` because `uinput.ko` is never loaded.

On the real TV this module is loaded as part of the internal Bluetooth USB
dongle path (`/applications/Bluetooth/ralink/7632/drv/uinput.ko`). The
emulator currently exposes only the four EHCI root hubs and no USB device
behind them, so that Bluetooth path never runs. This also explains why no
input devices beyond the IR receiver appear.

Live validation in the emulator confirmed the dependency chain:

- manual `insmod /applications/Bluetooth/ralink/7632/drv/uinput.ko`
  succeeds;
- `irserv` then creates `irserv-remote` as `/dev/input/event1`;
- it loads the four configured key bindings and enters proxy mode;
- the `[irserv] starting` restart loop stops.

This was a runtime-only validation, not a guest-image patch. The durable
emulator fix requires enough EHCI USB device enumeration for the internal
Bluetooth dongle to exist and trigger the stock module-loading path. A
simple fake VID/PID is not sufficient if the driver expects actual USB
transfers; the current minimal EHCI root-hub facade does not implement USB
device enumeration at all.

## 2026-12-12 — internal MT7668 USB enumeration reaches Bluetooth/uinput chain

The stock Bluetooth initialization path now runs in the emulator. The RIU
bridge no longer uses the small root-hub-only EHCI facade for the operational
registers: it instantiates QEMU's real EHCI cores, translates the MStar
byte-spread register layout onto those cores, and forwards the vendor USB
IRQs. EHCI DMA is translated from MStar MIU0 bus addresses to CPU physical
RAM (the DMA window is zero-based while CPU RAM starts at `0x20000000`).
A minimal `usb-mt7668` device is attached behind the controller exposed to
Linux as `Mstar-ehci-2` (UHC index 1).

The device model is an enumeration/transport facade, not a WiFi or Bluetooth
protocol implementation. Its descriptors expose the composite layout needed
by stock software: Bluetooth HCI interface 0, SCO interface 1, and vendor
wireless interface 2. The wireless interface includes the MT7668 endpoint
layout documented in the datasheet, in particular bulk IN `0x84`, event IN
`0x85`, and bulk OUT endpoints `0x04` through `0x09`. The missing `0x85`
endpoint previously made `wlan_mt7668_usb.ko` panic in `glSetHifInfo()`.

Validation on `/tmp/emmc-debug.img` showed the complete target chain:

- `usb 1-1` enumerates as `0e8d:7668` on `Mstar-ehci-2`;
- `/sys/bus/usb/devices/1-1/idVendor` and `idProduct` contain `0e8d` and
  `7668`;
- the WiFi driver no longer panics in `glSetHifInfo()`; it now exits its
  probe path cleanly with `probe failed -5` because no wireless protocol
  engine is emulated;
- MountNotifier receives the interface uevents and runs the stock Ralink
  Bluetooth initialization;
- `bluetooth.ko`, `btmtk_usb.ko` and `uinput.ko` are loaded;
- `irserv-remote` is created as a virtual input device and `irserv` enters
  proxy mode with its four configured bindings instead of restarting in a
  loop.

The remaining USB functional gap is intentional: unknown vendor control
requests and endpoint data are stalled. Consequently `btmtk_usb` reads chip
id `ffffffff`, reports `Unknown chip`, and unbinds, while the WiFi driver
cannot perform firmware/chip initialization. This is sufficient for the
input/uinput dependency chain, but real Bluetooth pairing and WiFi still
require a protocol-level MT7668 model or a pass-through device.

## 2026-12-12 — minimal MT7668 vendor protocol completes the Bluetooth probe

The USB facade now implements the small vendor-control subset used by the
stock Bluetooth probe instead of stalling every transfer:

- register reads/writes through vendor requests `0x63`/`0x66`;
- MT7668 chip id `0x7668` at `0x80000008`;
- firmware version `0x8b01` at `0x80000004`, which the stock driver treats
  as an MT7668 E2 chip and maps to `mt7668_patch_e2_hdr.bin`;
- WMT patch-status and power-status responses reporting the ROM patch as
  ready and Bluetooth power as available;
- successful HCI Command Complete events on interrupt endpoint `0x81`;
- NAK rather than STALL when interrupt/bulk IN endpoints have no data.

The exact firmware-version values were recovered from the stock, non-stripped
`btmtk_usb.ko`: the driver accepts only `0x8a00` as E1 and `0x8b01` as E2.
Returning zero previously produced `Unknown MT7668 fw version 0x0`, an empty
patch filename, and repeated `request_firmware` failures.

Validation on `/tmp/emmc-debug.img` reached a complete stock Bluetooth
kernel/userspace chain:

- `btmtk_usb_cap_init: chip id = 7668`;
- `This is MT7668 E2 chip`;
- `btmtk_usb_load_rom_patch_7668: no need to load rom patch`;
- `PROBE(3) -> WORKING(4)` and `btmtk_usb_probe: end`;
- `uinput.ko` is loaded by the stock Ralink Bluetooth initialization;
- `irserv-remote` is created and irserv remains in proxy mode with its four
  configured bindings;
- the userspace Bluetooth manager initializes GAP/HID/A2DP callbacks and
  finishes `Initialize() done`.

This is still a probe/initialization facade rather than a Bluetooth radio or
WiFi MAC implementation. The wireless driver now reaches
`nicpmWakeUpWiFi()` but rejects the chip id because the WiFi-facing register
map (`TOP_HCR`/`TOP_HVR` at `0x800210xx`, not the Bluetooth bootstrap register
at `0x80000008`) is not modeled yet.

## 2026-12-12 — MT7668 WiFi INIT probe succeeds; EP0 regression root-caused to EHCI DMA mapping

The MT7668 device facade now implements the small INIT command/event protocol
used by `wlan_mt7668_usb` during firmware download. Bulk endpoint `0x08`
accepts deterministic firmware-download packets, the model acknowledges
download/start/patch-semaphore commands, answers INIT register accesses, and
returns events on interrupt endpoint `0x85` using the stock 24-byte
`INIT_HIF_RX_HEADER_T` plus USB DWORD/CSO padding. The facade also exposes
the WiFi-facing identity/reset registers: chip id `0x7668` at `0x80021008`,
MT7668 E2 revision data at `0x80021000/0x80021004`, and
`WIFI_RGU_SW_SYNC0`/`WIFI_FUNC_INIT_DONE` at `0x81021250` after the vendor
power-on request.

The post-download endpoint-0 stall was not a WiFi protocol problem and not
primarily an async-scheduler fairness problem. The custom EHCI DMA window was
implemented as an I/O memory region. QEMU therefore mapped every USB packet
through bounce buffers, whose default total budget is only 4 KiB. WiFi RX
bulk/interrupt qTDs that NAK remain active and keep their packet mappings
alive; after the driver enabled those endpoints, the first large RX packet
consumed the whole budget and a later `usb_packet_map()` failed. QEMU's EHCI
core treats that as a processing error and performs an internal host-controller
reset. This reset clears `ASYNCLISTADDR` and `PERIODICLISTBASE` without
telling the guest. Linux keeps `USBCMD.RUN/ASE/PSE` set, never rewrites the
list bases, and endpoint 0 then times out (`usb_control_msg() status: -110`),
which made the subsequent Bluetooth probe read chip id `ffffffff`.

The durable fix is to expose the zero-based MIU0 RAM view as a direct alias
of `ms->ram`, not as an I/O region. The alias is deliberately one byte
shorter than the backing RAM: when an alias covers its entire target, QEMU's
FlatView sharing optimization uses the target itself as the root and wrongly
re-exposes the CPU physical base (`0x20000000`) in the DMA address space.
The shortened alias prevents that sharing while preserving the correct
zero-based MStar bus mapping for all practical DMA buffers.

Validation on `/tmp/emmc-debug.img` with a single QEMU instance showed:

- no QEMU EHCI `processing error` or packet-map failure;
- zero `usb_control_msg() status: -110` occurrences;
- `wlanProbe: probe success` after the N9/CR4 firmware-download exchange;
- `btmtk_usb_cap_init: chip id = 7668` and `This is MT7668 E2 chip`;
- `btmtk_usb_load_rom_patch_7668: no need to load rom patch`;
- `PROBE(3) -> WORKING(4)` and `btmtk_usb_probe: end`;
- the stock Bluetooth initialization loads `uinput.ko` afterwards.

This completes the stock probe/initialization chain for both sides of the
combo dongle. It is still not a wireless data-path implementation: runtime
WiFi TX frames are NAKed rather than consumed indefinitely, no real RX
packets are generated, and Bluetooth ACL/SCO traffic is discarded. WiFi
association, Bluetooth pairing, and remote-control transport over BT remain
future protocol work.

## 2026-12-12 — Stock `/dev/stpbt` HCI transport validated end to endpoint 1

The MT7668 facade now contains a small standard HCI command responder rather
than a one-size-fits-all success event. Class-specific control-OUT transfers
carry HCI commands exactly as the stock `btmtk_usb` transport expects. The
model answers the common Bluedroid initialization commands with correctly
shaped Command Complete events: reset, local version/commands/features,
classic and LE buffer sizes, BD_ADDR, local name, scan/page inquiry state,
class of device, current IAC, LE supported states/features, random numbers,
data lengths, resolving/filter-list sizes, and common write/enable commands.
Inquiry and connection-oriented asynchronous commands currently use Command
Status plus an empty Inquiry Complete result. Unknown opcodes still return
success so initialization does not wedge, and are logged behind
`CH_USB_MT_TRACE` for the next protocol increment. This is a controller
transport facade, not yet a Bluetooth radio, pairing peer, or HID remote.

The reverse-engineered stock userspace transport is now confirmed. The stack
writes H4-like frames through `/dev/stpbt`: packet type `1` is sent as a
separate one-byte write, followed by the HCI command payload. `btmtk_usb`
sends type-1 payloads as class-specific EP0 control-OUT transfers. Interrupt
endpoint `0x81` returns raw HCI events to the kernel driver, which inserts
H4 packet type `4` before exposing them through `/dev/stpbt`. Output HID
traffic will use ACL packet type `2` over bulk OUT endpoint `0x02`; inbound
ACL data is expected on bulk IN endpoint `0x82`. The Bluetooth HID host path
uses the existing kernel `/dev/uhid` node (10:239), so successful end-to-end
validation should create a new UHID-backed input device rather than only
using the existing `irserv-remote` uinput device.

A static ARM test program copied into the guest opened `/dev/stpbt`, sent
`HCI_Reset` and `HCI_Read_BD_ADDR`, and received exactly the expected H4
Command Complete frames:

```text
reset-rx   04 0e 04 01 03 0c 00
bdaddr-rx  04 0e 0a 01 09 10 00 01 00 68 76 00 02
STPBT_HCI_TEST_PASS
```

This validates the complete transport chain `/dev/stpbt` → `btmtk_usb` →
facade EP0 → interrupt EP1 → `btmtk_usb` receive ring → userspace. The next
increment is to trigger or reproduce the real Bluedroid initialization,
capture any vendor-specific commands, then implement the minimum ACL/L2CAP
HID path needed for a virtual MTK remote-control peer.

## 2026-12-13 — emulated MTKRC Bluetooth HID peer reaches evdev end to end

The `usb-mt7668` facade now implements enough of the Bluetooth controller
and peer protocol for the unmodified stock userspace stack to pair and use a
virtual remote control. This is no longer only an HCI probe responder: the
facade emits an Extended Inquiry Result for peer `MTKRC`
(`11:22:33:44:55:66`, class of device `0x00250c`), completes Secure Simple
Pairing and authentication, accepts ACL connections, implements the minimal
L2CAP signaling channel, serves static SDP records for PnP/HID, accepts the
HID control (`PSM 0x11`) and interrupt (`PSM 0x13`) channels, and injects a
small HID boot-keyboard ENTER press/release sequence as a validation hook.

The protocol details that were required by the stock Bluedroid/MTK
middleware included:

- correctly sized HCI events (notably events larger than 255 bytes;
  `intr_len` must not be `uint8_t`);
- vendor MTK command/result events for the kernel driver probe;
- extended inquiry results in inquiry mode 2;
- remote name/version/features and extended-feature pages;
- link-key reply authentication and encryption-change events;
- ACL flow-control `Number Of Completed Packets` events;
- state reset of HCI/ACL/L2CAP state on `HCI_Reset`;
- L2CAP connection/configuration/disconnection, including freeing closed
  channels so later SDP traffic cannot exhaust the small channel table;
- distinct SDP response layouts for `ServiceAttribute` and
  `ServiceSearchAttribute` PDUs;
- canonical HID SDP protocol descriptors with L2CAP PSM values encoded as
  uint16 rather than UUID16;
- HIDP report-protocol/idle responses on the control channel.

Validation used the stock middleware library inside the emulated guest. The
test client enabled Bluetooth, discovered and paired the peer, connected HID,
and the middleware wrote the paired-device history. The guest then exposed a
UHID-backed Linux input device:

```text
I: Bus=0005 Vendor=0e8d Product=7668 Version=0100
N: Name="MTKRC"
U: Uniq=66:55:44:33:22:11
H: Handlers=kbd event2
```

`evgrab` on `/dev/input/event2` captured repeated HID-generated ENTER key
press and release events:

```text
type=KEY code=0x001c(28) value=1
type=KEY code=0x001c(28) value=0
```

This validates the full chain facade EP0/EP1/EP2 -> `btmtk_usb` ->
`/dev/stpbt` -> stock Bluedroid/MTK middleware -> HID host -> `/dev/uhid` ->
Linux evdev. The remaining instability is in the guest test/middleware
process, which sometimes prints glibc heap-corruption diagnostics after the
UHID device is created. The input path nevertheless remains functional in
the validation run; whether this is a latent stock middleware bug or an
artifact of the synthetic test harness is still unresolved. WiFi data-path
emulation and interactive/general-purpose Bluetooth injection remain future
work.

## 2026-12-14 — interactive Bluetooth HID injection and compact SDP records

The emulated `MTKRC` peer is no longer limited to a fixed ENTER validation
sequence. The facade now polls `/tmp/ch-bt-hid-inject` (or the path in
`CH_USB_MT_HID_INJECT_FILE`) after the HID interrupt channel opens. Writing a
keyboard usage such as `0x28` or `0x4f` injects boot-keyboard report ID 1;
writing a consumer-control usage prefixed with `c`, such as `c0xe9`, injects
consumer report ID 2. Each token produces one press followed by a release.
`tools/ch_remote.py --bluetooth` uses this interface and maps the existing
remote-control buttons to keyboard/consumer-control usages.

Interactive validation in the stock middleware guest captured all three
report paths on `/dev/input/event2` after starting `evgrab` and then writing
tokens on the host:

```text
0x28  -> KEY code=0x001c(28)  value=1/0   # ENTER
c0xe9 -> KEY code=0x0073(115) value=1/0   # VOLUMEUP
0x4f  -> KEY code=0x006a(106) value=1/0   # RIGHT
```

The HID/PnP SDP records were also reduced to their technical attributes
(193-byte wrapped HID record and 88-byte wrapped PnP record, instead of the
earlier text/optional-attribute-heavy records). With these compact records
the stock middleware stayed alive through repeated interactive key injection,
the `MTKRC` input device remained present, and the previous glibc
heap-corruption diagnostics did not appear. This strongly suggests that the
earlier corruption was triggered by the oversized/verbose SDP discovery data
in this old Bluedroid/MTK middleware, although the exact overwriting code has
not been identified. The compact-record form is therefore kept as the
interoperable subset required by the stock stack.

## 2026-12-14 — runtime WiFi command/event emulation reaches wlan0 creation

The WiFi facade now goes beyond the ROM firmware-download probe. After both
N9 and CR4 firmware-start commands are observed, endpoint 8 accepts the
driver's remapped runtime command queue. Runtime commands do not keep the
firmware-download `0x8000`/`0xf800` port/queue identifier: the USB HIF layer
maps MCU command queues through `USB_TX_CMD_QUEUE_MASK`, producing `0xfxxx`
identifiers (typically `0xf000`). Treating those packets as downloads had
therefore left the first runtime command permanently NAKed.

Runtime commands are now consumed and answered as normal RX events framed
with the 16-byte `HW_MAC_RX_DESC_T` software-event type (`0xe000`) followed
by the 12-byte `WIFI_EVENT_T` header and DWORD padding/terminator. The first
real response is `EVENT_ID_NIC_CAPABILITY`; other currently unmodelled set
commands receive sequence-matching empty events so the driver's command
state machine can continue. Capability feature flags are deliberately zero,
which avoids entering the optional `NIC_CAPABILITY_V2` path until the base
subset is stable.

Validated in a stock-firmware boot:

```text
wlanQueryNicCapability no longer reports wait-for-event failure
wlanAdapterStart continues through the runtime configuration commands
wlanProbe: probe success
wlan0 exists with MAC 02:00:00:00:76:68
p2p0 and ap0 are also registered
```

This is initialization/runtime-command emulation, not yet a working wireless
data path. Scan-result, association, TX_DONE, and 802.11/Ethernet RX/TX data
framing remain future work.

### Scan completion milestone

A controlled scan can now be started with the stock `wpa_supplicant` binary
(`LD_LIBRARY_PATH=/mslib:/lib:/usr/lib`, ctrl interface `/tmp/wpa`). The
scan reaches `CMD_ID_SCAN_REQ_V2`; the facade answers with a version-3
`EVENT_ID_SCAN_DONE` whose sequence number is copied from the scan payload
rather than the command header. Validation shows the stock driver completing
the scan state machine:

```text
AIS: IDLE -> SCAN
SCN: IDLE -> SCANNING
SCN: SCANNING -> IDLE
AIS: SCAN -> IDLE
```

`wpa_cli scan_results` is still empty because no beacon/probe-response RX
frame is emulated yet. Scan completion is therefore validated, but visible
AP discovery and association remain future work.

## 2026-12-14 — native IR receiver emulation reaches stock tvos input

The infrared remote path is now emulated with the real CHiQ NEC frame format
rather than the earlier generic MStar one-byte key model. Virtual remote
buttons write only the low command byte `XX` of the real scancode
`0x40bfXX` to `/tmp/ch-ir-inject`; the facade supplies the complete frame
`0x40, 0xbf, XX, ~XX` and raises the IR interrupt.

The m7322 kernel dynamically changes the decoder interface while booting.
The emulator tracks `REG_IR_GLHRM_NUM` mode bits [13:12] and reproduces the
corresponding hardware-visible FIFO format:

- swdecode mode: NEC pulse/space duration entries (9000/4500 us header,
  560 us bit pulse, 560/1680 us bit spaces, LSB first);
- fulldecode mode: the decoded command byte;
- rawdecode mode: the four decoded frame bytes in order.

This distinction is required. The stock boot first logs `HW Full Decode`,
but after `/cusdata/config/ir/ir_config.ini` registers the two Changhong
keymaps it switches to `HW RAW Decode`; rawdecode reads four bytes through
`REG_IR_CKDIV_NUM_KEY_DATA` and pops the FIFO after each byte. The observed
emulated register sequence is therefore the same as the driver expects:

```text
REG_IR_CKDIV_NUM_KEY_DATA reads: 0x40, 0xbf, cmd, ~cmd
```

All 49 physical CHiQ U43H7L remote buttons in `tools/ch_remote.py` and in
the embedded GTK remote strip now use the authoritative low command bytes
(`0x00`..`0x5f` sparse table), not the unrelated generic MStar table. The
button set was checked programmatically for exactly 49 unique values with
no missing or extra scancode byte.

Validation in a stock-firmware boot used digit 1 (`0x01`), volume up
(`0x1a`) and OK (`0x0a`). The stock kernel matched the dynamic keymap and
tvos consumed the key:

```text
[Raw Decode] Headcode =40bf Key =1
[Match] Keymap Name: KIR_Changhong_Keymap
[Match 8bit Scancode] Scancode =40bf01 -----> Keycode= 2
tvos get key
evt.key_code:2 ... MUF_key: MVK_NUM_1
```

`event0` is already grabbed by the stock input service, so raw validation
was captured on the forwarded `irserv-remote` device (`event1`). It shows
the expected full scan codes and Linux key press/release pairs:

```text
MSC_SCAN value=4243201 (0x40bf01), KEY code=2   value=1/0  # KEY_1
MSC_SCAN value=4243226 (0x40bf1a), KEY code=115 value=1/0  # KEY_VOLUMEUP
MSC_SCAN value=4243210 (0x40bf0a), KEY code=28  value=1/0  # KEY_ENTER
```

This validates the complete native IR chain: virtual button ->
`/tmp/ch-ir-inject` -> emulated NEC/rawdecode FIFO -> IR interrupt ->
stock `ir_mirc` driver -> dynamic Changhong keymap -> `irserv`/tvos ->
Linux evdev.

## 2026-12-14 — GOP stretch scaling fixes the stock settings menu geometry

The display compositor now honours the MStar GOP prescaler semantics. On
M7322, `STRCH_HSZ` and `STRCH_VSZ` describe the source-side stretch window,
while `HSTRCH`/`VSTRCH` contain fixed-point ratios in units of `0x1000`
programmed as approximately `source * 0x1000 / destination`. The previous
compositor treated the prescaler window as the final output rectangle, so a
1280x720 DirectFB plane appeared as a small, incorrectly cropped 720p region
instead of the UHD panel image.

Observed stock runtime values now decode as expected:

```text
GOP 1280x720 source, ratio 0x555/0x555 -> about 3840x2160 output
GOP 1920x1080 source, ratio 0x800/0x800 -> exactly 3840x2160 output
```

The crop mapping was also corrected for non-zero destination origins: source
coordinates are computed relative to the programmed destination origin rather
than the clipped surface origin. In addition, GOP numbers in the compositor
diagnostics now reflect the actual hardware engine rather than the internal
render-order array index.

Visual validation in a stock boot shows the UHD warning/notification text and
the settings menu correctly scaled and positioned. The remaining menu defects
are localized in icon/glyph composition and are being investigated in the GE
2D pipeline (alpha/blending/color-key), not in basic GOP scanout geometry.

## 2026-12-14 — GE DirectFB alpha blending repairs stock menu composition

The GE raster model now implements the DirectFB-style blending controls used
by the stock graphics stack. Real firmware traffic showed three dominant
source/destination factor pairs:

```text
dfbop=0x0100  ONE / ZERO                  copy
dfbop=0x5400  SRCALPHA / INVSRCALPHA      straight-alpha source-over
dfbop=0x5100  ONE / INVSRCALPHA           premultiplied source-over
```

ARGB8888 source decoding now preserves the alpha channel instead of forcing
all pixels opaque. Bitblt and rectangle primitives evaluate the programmed
blending factors against the existing destination pixel, including the usual
Porter-Duff coverage alpha for source-over operations. DFB colour-alpha,
colour modulation and XOR flags have initial handling; the dominant menu path
uses alpha-channel blending (`dfbflags & 0x0a`). GE execution is serialized
like the real single command stream, and distinct raster pipeline states are
logged once for future hardware-coverage work.

Visual validation in a stock boot is significant: the settings sidebar is now
translucent dark rather than an opaque white strip, and transparent icon and
radio-button artwork renders correctly (speaker, Radio, subtitle, football
and settings glyphs). This confirms that the remaining pre-Mali menu problems
were in the 2D GE/GOP pipeline, not missing 3D acceleration.

## Interactive debugging session (2025-12-24) — mire, source key, GPU autostart

### Root causes found and fixed

1. **dfb2i test pattern (mire) failed with relocation error**: the GPU bridge
   shim's pthread references (`pthread_once`, `pthread_create`, ...) were
   bound to a verneed entry naming **libc.so.6** because the host glibc >= 2.34
   keeps pthread symbols inside libc. The guest glibc 2.18 keeps them in
   **libpthread.so.0** and its loader fails the lookup even though the shim
   already had `DT_NEEDED libpthread.so.0` (patchelf) — LD_PRELOADing
   libpthread masked the problem. **Fix (gpu-bridge/build.sh)**: link the shim
   against the real guest `libpthread-2.18.so` (copied to
   `gpu-bridge/tvlib-link/libpthread.so` from chiqtvhack `buildenv/tvlib`), so
   the verneed correctly names `libpthread.so.0`. Validated live: dfb2i now
   starts with no LD_PRELOAD, `egl dpy idx=0 win idx=0`, and the rainbow test
   pattern renders on screen. The fixed shim (md5 0708923f2c3d45bdb8dde17b…)
   is deployed in the disposable image `/mslib/libMali.so` (needed
   `mount -o remount,rw /mslib`; busybox `cp` cannot overwrite, use
   `cat new > existing`).
2. **Nothing GPU accelerated ever worked in interactive sessions**: start.sh
   never launched the host GPU bridge server — the shim connects to
   10.0.2.2:18347 (CHGP_DEFAULT_PORT) and silently failed. **Fix**: start.sh
   now auto-starts `gpu-bridge/build/ch-gpu-host` (env overrides GPU_BRIDGE,
   GPU_BRIDGE_PORT, GPU_BRIDGE_LOG), skips when the port is already served,
   kills it on exit.
3. **"SOURCE key (104) doesn't open the source menu" — wrong key**: keycode
   104 is the **Netflix** button (NEC 0x58), hijacked by irserv to launch
   dfb2i. The real SOURCE button is NEC 0x14 → keycode 79. Validated in the
   emulator: injecting 0x14 opens the full source menu (Apps row + MEDIA /
   DTV / ATV / HDMI1 / HDMI2 / HDMI3 / AV row) and dfb2i's own key overlay
   shows "SOURCE #79 KEY 79", proving the whole IR → irserv → uinput path.
4. **Chromium covers the TV UI in the autobrowser image**: killing the
   browser processes reveals the real chicken UI (e.g. the "Signal faible ou
   absent" HDMI3 no-signal screen). Keys were never broken — the browser
   layer was just composited on top.

### Guest gotchas
- busybox `timeout` is broken/absent: don't use it; dfb2i has `--time N`.
- `nohup` doesn't exist; use `cmd &`.
- The emulator boot AUTO_SWITCHes to HDMI3 at boot (AUTO_TEST) — the UI
  starts on the no-signal screen, which is exactly the M2 test bed.

