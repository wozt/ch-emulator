# M7322 memory map

Measurements from the stock CHiQ U43H7L,
2026-12-09.

## Confirmed Linux RAM

| Start | Inclusive end | Size |
|---|---|---:|
| 0x20200000 | 0x255fffff | 84 MiB |
| 0x37100000 | 0x58efffff | 542 MiB |

- Linux RAM ranges: 626 MiB.
- MemTotal: 623724 KiB (609.1 MiB).
- HighTotal: 62464 KiB (61 MiB).
- CMA: 16384 KiB (16 MiB).
- Swap: 409596 KiB.

CMA and HighMem are not additional physical RAM.
Swap is not physical RAM.

## Unresolved physical memory

MIU0 bus base: 0x20000000.
MIU1 bus base: 0xa0000000.

Physical bank capacities remain unconfirmed.
A contiguous 1 GiB MIU0 is a hypothesis only.

The gap between Linux RAM ranges is 283 MiB.
Its ownership has not been established.

Do not infer physical DRAM capacity from
MemTotal or the stock DTB alone.

## Emulator requirements

- Keep experimental RAM sizes configurable.
- Preserve confirmed Linux memory ranges.
- Validate DMA bounds and bank separation.
- Do not silently alias unknown memory.
- Keep physical capacity assumptions explicit.
