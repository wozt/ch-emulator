# Hardware facts versus test fixtures

| Component | Target evidence | 0001 implementation |
| --- | --- | --- |
| Board | CHiQ U43H7L, MSD6886 / m7322 | Machine name only |
| CPU | Cortex-A53, stock ARMv7/AArch32 userspace | Cortex-A53, one core, AArch64 smoke |
| RAM | Research reports approximately 624 MB visible to Linux; physical map not established here | 64 MiB at synthetic PA 0x40000000 |
| UART | Stock console 115200 8N1 | Synthetic PL011 at 0x10000000, polling only |
| Boot ROM / MBoot / U-Boot | Stock chain documented in research | Not implemented |
| eMMC | Partition map documented in research | Not attached |
| Interrupts, clocks, watchdog, RIU | Require target-specific evidence | Not implemented |
| VDEC, GPU, display, audio, TEE | Require target-specific evidence | Not implemented |

Sources: [research README](https://github.com/wozt/ch-tv-research/blob/main/README.md),
[findings](https://github.com/wozt/ch-tv-research/blob/main/findings.md),
[MODS](https://github.com/wozt/ch-tv-research/blob/main/analysis/MODS.md).
No synthetic address is a claim about the real hardware. Linux-visible RAM is
not necessarily installed physical RAM. Do not copy this map into a real TV.

## 0002: AArch32 bring-up

`ch-emulator32` uses the same synthetic RAM and PL011 as 0001, with a temporary Cortex-A15
CPU for AArch32 TCG testing. Cortex-A53 reset-state modeling remains pending.

| Target item | Evidence / status |
| --- | --- |
| Cortex-A53 / ARMv7 userspace | Research findings; exact boot exception level unknown |
| RIU base, bank stride, access width | Not established for this target |
| UART physical base, register stride, clock | Not established; 115200 8N1 observed |
| DDR physical base, MIU translation | Not established; Linux-visible size is not a physical map |
| MBoot load address, entry, image container | Not established |

Do not treat the synthetic PL011 as the MStar UART. `tools/trace32.py` logs
QEMU guest errors and unimplemented operations, not a complete MMIO trace.
No physical TV, disk device or network is attached.

## 0003: RIU trace fixture

The third machine `ch-emulator-riu` retains the synthetic Cortex-A15, RAM
and PL011. It adds a candidate RIU aperture at 0x1f000000, size 4 MiB.
Neither base nor size is verified for MSD6886. Reads return zero and writes
are discarded; both are logged with offset, width and write value. This is
not a register model, and polling loops may stall. No UART MStar, clock,
interrupt controller or boot ROM behavior is claimed.

Run `python3 -m tools.smoke_riu` for the synthetic integration test.
For local raw ARM32 images, `tools/trace32.py --riu IMAGE --address ADDRESS`
uses the synthetic RAM map and logs accesses in the experimental aperture.
It does not parse MBoot containers or infer their entry point. Keep all
firmware and traces private. Before a stock boot attempt, establish the
physical DDR map, RIU base and stride, UART registers and MBoot entry from
actual target evidence. Never publish raw firmware or device-specific logs.

## 0004: Stateful RIU fixture

`ch-emulator-riu-state` retains the synthetic map and adds zero-initialized
byte storage with little-endian 8/16/32-bit accesses. Values persist within
one QEMU process; reset/migration semantics and hardware side effects are
not modeled. This is not a verified MStar register layout or UART.
Run `python3 -m tools.smoke_riu_state` to verify write/readback.
`tools/trace32.py --stateful IMAGE --address LOAD --entry ENTRY` separates
raw image placement from ARM entry (both within synthetic RAM).
No stock MBoot container parsing or real physical addresses are claimed.

## 0005: Candidate MStar UART

`ch-emulator-mstar` replaces PL011 with QEMU's 16550 serial model at
candidate physical address 0x1f201300, register shift 2. Neither address
nor stride is verified on this TV. RIU backing is reset to zero on system
reset; UART registers are reset by the serial device. No interrupt routing,
clock tree, pinmux or target-specific UART extensions are modeled.
The CPU and DDR map remain synthetic. `python3 -m tools.smoke_mstar`
checks divisor latch readback and polling transmission. Use `--mstar`
with trace32.py for local raw images only, not stock MBoot containers.

### XIU (0011)

M7322 SDK MIU and AESDMA headers identify XIU at 0x1f600000.
The original MBoot reads 16 bits at 0x1f603500 during Utopia MIU setup.
Map a separate experimental 64 KiB little-endian register backing, reset
to zero, with 8/16/32-bit accesses and ch-xiu traces. No alias to RIU,
silicon reset values, register semantics or actual aperture size are claimed.
Run `python3 -m tools.smoke_xiu` after building QEMU.

### 0012: PIU timer

M7322-only overlay at 0x1f006040–0x1f006057, 16-bit accesses,
12 MHz from SDK eMMC_HW_TIMER_HZ (marked FIXME in SDK). Virtual clock,
32-bit count, restart on enable rising edge, freeze on disable. Wrap at
MAX+1, sticky HIT bit 0 and write-one-clear are provisional assumptions;
no interrupt or atomic split-register latch yet. Timer reads are sampled
(first 32 then powers of two), not general RIU/XIU compression.
Run `python3 -m tools.smoke_timer` after rebuilding. FCIE clock warning
is left unchanged because the SDK reset-pre routine returns success.

### 0013 FCIE v5 reset

M7322 eMMC common `eMMC_reg_v5.h` defines RESET index 0x3f,
active-low bit 0 and status mask 0x001e (not SDIO's 0x000a).
At physical 0x1f2226fc the model starts released, immediately asserts
status on reset and clears it on release. Status bits are read-only.
Timing and initial value are provisional; no card commands or DMA yet.
Repeated identical RIU/XIU reads are sampled by address, width and value;
writes remain logged. `python3 -m tools.diagnose` summarizes local logs.

### 0014 FCIE events

FCIE0 index 0 is W1C: guest writes acknowledge existing event bits,
including the 0x37 mask used by eMMC_FCIE_ClearEvents. Index 1 retains
interrupt enables, but no IRQ delivery or hardware event producer exists
yet. Reset clears both registers in this provisional model. SD_STATUS
semantics and command execution are deferred. RIU/XIU writes are sampled
by tuple (first four and powers of two); collisions can increase logging.
The diagnostic warns when a log reaches its 16 MiB limit. Sampled logs
are not complete access histories. Run `python3 -m tools.smoke_fcie_events`.

### FCIE command engine (0015)

Command FIFO words at RIU offsets 0x222680/84/88 carry the command
byte followed by the four argument bytes in wire order. SD_CTRL bit 6
starts a job; bit 2 enables command transmission. CMD0 and CMD1 are
completed synchronously, with CMD_END latched until acknowledged. CMD1
returns a synthetic OCR based on the requested voltage and sector mode.
Unknown commands report response timeout and ERR_STS, not success.
Data jobs are unsupported. SD_STATUS error bits 0–5 are W1C.
No physical card identity, DMA, storage, IRQ delivery or timing fidelity
is claimed. Controller reset does not reset the virtual card state.

### FCIE identification (0016)

CMD2/3/9/7/13/16 implement a minimal MMC identification state machine.
CID and CSD are synthetic fixtures, not a dump of the physical card. The
CSD is provisional; actual capacity must be supplied by EXT_CSD and a
backing image later. Responses are packed into the sparse 16-bit FIFO
using the SDK byte order. Controller reset does not reset card state;
CMD0 and machine reset do. Only 512-byte block length is supported.
No DMA, data jobs, busy timing, response CRC generation or IRQ delivery
is implemented by this change. Unknown or invalid-state commands fail.

### 0017: experimental EXT_CSD DMA
CMD6 supports write-byte HS_TIMING and BUS_WIDTH values 0/1 only. CMD8 supports combined command/read DMA, one 512-byte block, MIU0-relative byte address, no ADMA or CIFD. The MIU selection and address interpretation remain hypotheses to validate against MBoot. EXT_CSD is synthetic (4 GiB advertised, no backing storage); reset of the machine resets it, controller reset does not. No original dump is accessed. Unsupported setups return an error rather than DMA_END.

### 0018: experimental SHARNG

SHARNG shares the AESDMA register block (SDK halAESDMA.h, M7322). Modeled
at RIU 0x247820 ctrl (start/busy/clr/rst/sel_sha256/bypass), 0x247828
v2 MIU address, 0x247830 length, 0x24783C status (ready/busy), 0x247840
digest output. Two trigger paths: v2 SHA_Start (ctrl bit0 rising edge)
hashes a MIU bus buffer directly; v1 AESDMA_Start with AESDMA ctrl2
SHA_FROM_IN (0x24797C bit8) hashes either the programmed file-in buffer
(file-in regs written) or streams 16-byte XIU W-FIFO entries. SHA-256 and
SHA-1 via qcrypto_hash_bytes; completion is synchronous (READY set, BUSY
clear, AESDMA status DMA_DONE). Digest byte order and the stream tail
handling (floor(len/16) entries) are hypotheses. RSA engine, WB FIFO and
POR_STATUS key offsets are not modeled; auth comparison will fail until
then. Real MBoot boot reaches the `<< MStar >>#` console with
CH_AES_EXPERIMENTAL=1 and the stock eMMC image.

### 0019: RSA IND32 engine + AES-CBC keybank path

RSA-2048 modexp (Montgomery CIOS) behind the IND32 register protocol:
arm via IND32_ADDR+START, D0/D1 word pairs deswizzled into a 256-entry
u32 scratch (E@0x00, N@0x40, A@0x80, Z@0xC0), EXP_START strobed and
auto-cleared, FileOut reads Z back. Verified end-to-end: boot chunk
auth produces valid PKCS#1 v1.5 padding with the real SHA-256.

Two key-loading conventions coexist. v1 (SBoot chunk auth) reads E/N
from POR_STATUS-provisioned SRAM; we provision the boot modulus from
boot0[0:256] = RSAboot_pub.bin at machine reset. The guest reads the
modulus as raw u32 words and reverses their order (getHash0PublicKeyN/E
in U-Boot), so the served image must be boot0 with the 64 modulus words
reversed - verified against a real SRAM dump (`/dev/mem` on the live TV)
to yield publicKeyN == boot0[0..255] and exponent 0x00010001.
v2 (MDrv_AESDMA_SecureMain_v2, embedded .data keys) loads N backwards
and E as a single word: N/E arrive byte-swapped vs limb order. Detected
by the swapped exponent word 0x01000100 (or an even modulus limb) and
normalized per-u32; the signature region is a byte string in both
variants and is always normalized. Verified: TEE keybank auth now
produces the exact expected RSA output (offline Python cross-check).

AES: EFUSEKEY0 known-answer injection for the 16-byte 0xAA seed wrap
(CH_EFUSE_SEED_TEE file, extracted once from real hardware); software
AES-128-CBC for SWKEY ops (key/IV register layout verified: decrypt of
the eMMC keybank yields the "SECURITY" magic).

Keybank layout (ns_uboot_loader.c): two 0x400-byte banks in the eMMC
keybank region - TEE at +0x2000 (LBA 8925 on the stock image), REE at
+0x3000. TEE_KEY_BANK holds SecureInfo (8B "SECURITY" identify +
IMAGE_INFO + 256B signature), MSID, version, u8RSATEEKey[260] (RSA
public key = RSAcus) and u8AESTEEKey[16]. Auth input is the 284 bytes
after the 272-byte _SUB_SECURE_INFO header.

The REE keybank is absent on this TV: the flash region after the TEE
bank is all zeros AND EmbeddedReeRsaPub is empty in the shipped
boot0.bin (RSAree_pub.bin bytes appear nowhere in the image), so the
REE auth can never succeed - on real hardware either. The single
AUTH_KEYBANK_FAIL at boot is therefore expected and benign; the TEE
keybank (which feeds OPTEE/armfw auth via _gTEEKeybank.u8RSATEEKey)
does authenticate correctly.

## Stock Linux memory measurements

See [memory.md](memory.md) for confirmed RAM
ranges, HighMem and CMA measurements.

