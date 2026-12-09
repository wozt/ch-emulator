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
