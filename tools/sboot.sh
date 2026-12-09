#!/bin/sh
# Boot the real SBoot payload (sboot.bin extracted at boot0.bin+0xE000)
# on the ch-emulator-m7322 machine, against the real eMMC image.
#
# Usage: tools/sboot.sh [extra qemu args...]   (Ctrl+C to quit)
#
# Env overrides:
#   SBOOT_BIN       payload file            (default: firmware/sboot.bin,
#                   = boot0.bin[0xE000:0x20000+0xE000], regenerated from
#                   mmcblk0boot0.bin if lost)
#   EMMC_IMAGE      user-area image         (default: firmware/emmc-test.img)
#   EMMC_BOOT0/1    boot partition images   (default: chiqtvhack backup)
#   SEED_TEE        wrapped TEE seed file   (default: firmware/efuse-seed-tee.bin)
#   QEMU_MEM        guest RAM size          (default: 1024M)
#   SRAM_SIZE       experimental SRAM size  (default: 131072 = 128 KiB)
#   UART_LOG        serial output file      (default: live on stdio;
#                   set to a path to log to file instead)
#   TRACE_LOG       QEMU -D log file        (default: logs/sboot-trace.log)
#
# No timeout: Ctrl+C stops QEMU cleanly.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
QEMU=$ROOT/build/qemu/qemu-system-aarch64
CHIQ=${CHIQTVHACK:-$HOME/dev/chiqtvhack}

SBOOT_BIN=${SBOOT_BIN:-$ROOT/firmware/sboot.bin}
EMMC_IMAGE=${EMMC_IMAGE:-$CHIQ/backup_02_12_2026/mmcblk0_full_20261203.img}
EMMC_BOOT0=${EMMC_BOOT0:-$CHIQ/backup_02_12_2026/mmcblk0boot0.bin}
EMMC_BOOT1=${EMMC_BOOT1:-$CHIQ/backup_02_12_2026/mmcblk0boot1.bin}
SEED_TEE=${SEED_TEE:-$ROOT/firmware/efuse-seed-tee.bin}
QEMU_MEM=${QEMU_MEM:-1024M}
SRAM_SIZE=${SRAM_SIZE:-131072}
UART_LOG=${UART_LOG:-}
TRACE_LOG=${TRACE_LOG:-$ROOT/logs/sboot-trace.log}

mkdir -p "$(dirname "$TRACE_LOG")"
if [ -n "$UART_LOG" ]; then
    : > "$UART_LOG"
    SERIAL="file:$UART_LOG"
else
    SERIAL=stdio
fi

export CH_SRAM_SIZE=$SRAM_SIZE
export CH_AES_EXPERIMENTAL=1
export CH_EFUSE_SEED_TEE=$SEED_TEE
export CH_EMMC_IMAGE=$EMMC_IMAGE
export CH_EMMC_BOOT0=$EMMC_BOOT0
export CH_EMMC_BOOT1=$EMMC_BOOT1

exec "$QEMU" \
    -M ch-emulator-m7322 \
    -accel tcg -m "$QEMU_MEM" \
    -display none -monitor none \
    -serial "$SERIAL" -nic none -no-reboot \
    -d unimp,guest_errors -D "$TRACE_LOG" \
    -device "loader,file=$SBOOT_BIN,addr=0x1fc00000,force-raw=on" \
    -device "loader,addr=0x1fc00000,cpu-num=0" \
    "$@"
