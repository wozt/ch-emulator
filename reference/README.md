# OP-TEE reference BL33

Synthetic AArch64 BL33 for the TF-A + OP-TEE reference environment
documented in `docs/optee-reference.md`.

Build:

    aarch64-linux-gnu-gcc -nostdlib -ffreestanding -mgeneral-regs-only \
        -c bl33.S -o bl33.o
    aarch64-linux-gnu-ld -Ttext=0x60000000 -o bl33.elf bl33.o
    aarch64-linux-gnu-objcopy -O binary bl33.elf bl33.bin

Pack into the TF-A FIP as `--nt-fw` together with
`tee-header_v2.bin` (`--tos-fw`) and `tee-pager_v2.bin`
(`--tos-fw-extra1`), then `dd` the FIP into `qemu_fw.bios` at offset
256 KiB. See `docs/optee-reference.md` §3/§8 for the full recipe.

Results are written to guest physical memory at `0x70000000` and can be
inspected with the QEMU monitor (`xp /24xw 0x70000000`).
