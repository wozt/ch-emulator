"""Validate experimental M7322 RAM configurations."""
import argparse

MIB = 1024 * 1024

MIU0_BASE = 0x20000000
MIU1_BASE = 0xA0000000

LINUX_RAM = (
    (0x20200000, 0x25600000),
    (0x37100000, 0x58F00000),
)


def validate(miu0_mib, miu1_mib):
    if miu0_mib <= 0 or miu1_mib < 0:
        raise ValueError("Invalid bank capacity")

    banks = [
        (MIU0_BASE, MIU0_BASE + miu0_mib * MIB),
    ]

    if miu1_mib:
        banks.append(
            (MIU1_BASE, MIU1_BASE + miu1_mib * MIB)
        )

    for start, end in banks:
        if end > 0x100000000:
            raise ValueError("Bank exceeds 32-bit address space")

    for left, right in zip(banks, banks[1:]):
        if left[1] > right[0]:
            raise ValueError("Overlapping memory banks")

    for start, end in LINUX_RAM:
        if not any(
            lo <= start and end <= hi
            for lo, hi in banks
        ):
            raise ValueError(
                f"Uncovered Linux RAM: {start:#x}-{end - 1:#x}"
            )

    return banks


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--miu0-mib", type=int, required=True)
    parser.add_argument("--miu1-mib", type=int, required=True)
    args = parser.parse_args()

    try:
        banks = validate(args.miu0_mib, args.miu1_mib)
    except ValueError as exc:
        parser.exit(1, f"ERROR: {exc}\\n")

    for index, (start, end) in enumerate(banks):
        print(
            f"MIU{index}: {start:#010x}-{end - 1:#010x} "
            f"({(end - start) // MIB} MiB)"
        )

    total = sum(end - start for start, end in LINUX_RAM)
    print(f"Confirmed Linux RAM: {total // MIB} MiB")
    print("Physical bank capacities: 2 GiB total (1 GiB per MIU, "
          "TV-measured; see docs/hardware-verified.md)")
    print("CH-EMU 0035 MEMORY LAYOUT OK")


if __name__ == "__main__":
    main()
