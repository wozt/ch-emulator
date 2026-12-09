# 0006: local MBoot experiments

Place only a local copy of the extracted bootloader under `firmware/` (ignored).
Run `python3 -m tools.mboot firmware/mboot.bin` to inspect its size, hash and header.
Inspection does not identify a load address or entry point. Do not publish the output
without reviewing it. For a confirmed raw ARM payload, use `--run --address ADDRESS
--entry ENTRY --instructions --seconds 3`. Both addresses must be independently
established and fit the current synthetic RAM window (0x40000000–0x43ffffff).
If they do not, adapt the machine map first; do not relocate firmware arbitrarily.
Logs are local and ignored. Instruction traces show translated blocks, not every
executed instruction. The UART and RIU are still experimental, CPU is Cortex-A15,
and no BootROM, eMMC or vendor image container is emulated. No actual firmware
boot is asserted by this tool. No writes to the original image are performed.

## 0007: M7322 direct-entry experiment

Use `python3 -m tools.mboot /local/MBOOT.bin --m7322 --run --instructions`.
The header and ARM vector are checked; the length field remains a candidate.
MIU0 bus base is 0x20000000 (SDK); 128 MiB is an experimental contiguous
allocation, not a physical RAM measurement. The stock DTB describes 128 MiB
starting at 0x20200000. Its GIC addresses are 0x16001000 and 0x16002000;
timer frequency is 12 MHz. GIC, MIU1, timer wiring, BootRAM and FCIE are
not implemented in this increment. The UART remains a candidate and the CPU
is still Cortex-A15. No vendor firmware or DTS is included. Direct entry
skips the earlier boot stages and does not establish a successful boot.

## 0008: GIC bring-up

GICv2 distributor and CPU interface are mapped at the stock DTB addresses;
IRQ/FIQ are connected to the single provisional Cortex-A15. 256 interrupt
lines are a bring-up choice. Timer frequency/wiring and peripheral IRQs are
not yet implemented. Run `python3 -m tools.smoke_gic` before MBoot.
The header length is now interpreted as a file end offset, consistent with
load end minus load start plus the payload offset. Child output files are
limited to 16 MiB each by default (`--log-mib` overrides this).

## 0009: UART spacing

M7322 uses eight-byte UART register spacing (LSR at 0x1f201328),
consistent with the observed MBoot polling and SDK register indices.
The old fixture retains four-byte spacing. The M7322 and GIC smoke
payloads now poll LSR using a 32-bit load and transmit bytes. The SDK
shift constant itself was not present in the supplied excerpt; the
remaining register layout is an inference, not a complete hardware model.

### 0010 MIU pipe handshake

M7322 cache HAL and stock trace establish FIRE at 0x1f203114 bit 0
and completion at 0x1f203140 bit 12. Model completion immediately on
FIRE assertion and clear on deassertion (the latter is a model choice).
No actual MIU queues or cache timing are modeled. Run
`python3 -m tools.smoke_miu` to exercise two cycles before UART output.

### 0022: CMD23 and explicit image layout

CMD23 separates bit 31 (reliable write) from the low 16-bit block count.
Writes remain unsupported; a reliable-write request does not authorize a read
via CMD18. CMD12 and CMD0 clear the pending count and flag.

`python3 -m tools.emmc_image firmware/layout.json firmware/emmc-real.img`
creates a new sparse image from an explicit JSON manifest with `size_bytes`
and `segments` (each with `file` relative to the manifest and `offset_bytes`).
Include original partition-table sectors if available. No GPT is synthesized;
unknown gaps read as zero. Keep the manifest and dumps under ignored firmware/.

### AESDMA observation (0024)

The M7322 trace suggests control at RIU offset 0x247940, paired 16-bit
source/length/destination/end registers at 0x247948/50/58/60, and status
at 0x2479f8/fc. The observer reports candidate MIU0 bounds and block
alignment, but performs no DMA or cryptographic operation and sets no
completion bit. The existing RIU backing retains register values.
The candidate material window 0x247980..0x2479d7 is excluded from generic
RIU value logging. This is not a guarantee that other trace channels or
registers contain no secrets: keep all real firmware logs private.

### 0025 experimental AES backend

`CH_AES_EXPERIMENTAL=1` enables a provisional software-key AES-128 ECB
 decrypt path for CTRL1=0x0300 only, using QEMU crypto and bounded MIU0
 buffers. The candidate key word layout is little-endian, not confirmed
 on M7322. The observed MBoot mode 0x8300 remains unsupported; no status
 bit is synthesized. Do not use this experiment as a boot-success test.

### 0026: AES software-key ordering

The supplied SigmaStar HAL `HAL_AESDMA_SetCipherKey` writes descending
registers 0x67..0x60 with byte-swapped halfwords. Decode accordingly.
The experimental mode requires zero key-size and key-selection registers;
this is a synthetic fixture assumption, not a verified M7322 selector.
Run `python3 -m tools.smoke_aes` for the FIPS 197 AES-128 ECB example.
The original 0x8300 mode remains unsupported; no DONE bit is fabricated.

### 0027: experimental AES completion

Accept 0x8300 as a compatibility hypothesis, not a confirmed M7322 MIU
selector. Permit the observed interrupt mask 0x80. Status bit 0 at
0x2479fc is hardware-owned and set only after successful DMA output;
clear on a new start or software reset. No interrupt is generated.
Nonzero key selector or key-size registers remain unsupported.
The synthetic FIPS test checks completion and reset using 0x8300.

### 0028: optional boot window snapshot

The real MBoot trace faults on a 32-bit read at 0x1fc00000. Its
hardware identity is not established. `--boot-window firmware/window.bin`
optionally maps an exact local snapshot read-only at that address, up to
4 MiB (experimental bound before MIU0). No image means no mapping.
Do not substitute the eMMC image or fabricated zero data. Keep snapshots
private; no acquisition from live MMIO is implied by this feature.

### 0029: experimental internal SRAM

The M7322 SDK header `sboot/src/mmc/inc/config/eMMC_M7322_bootram.h`
defines SRAM base 0x1fc00000 and FCIE offset 0x2c00. Replace the
0028 read-only window with writable RAM. Default capacity 64 KiB is
an unverified bring-up assumption; `--sram-size` overrides it in bytes.
`--boot-window` optionally seeds RAM from a local read-only file.
Without a snapshot RAM starts zeroed, not a reconstruction of SBoot state.
RAM persists across guest reset; no FCIE-specific SRAM behavior is modeled.

### 0032: stock memory measurements

The stock Linux memory layout is documented
in [docs/memory.md](docs/memory.md).
Physical MIU capacities remain unresolved.

