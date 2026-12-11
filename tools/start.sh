#!/bin/sh
# Boot the real SBoot payload (sboot.bin extracted at boot0.bin+0xE000)
# on the ch-emulator-m7322 machine, against the real eMMC image.
#
# Usage: tools/start.sh [extra qemu args...]   (Ctrl+C to quit)
#
# Env overrides:
#   SBOOT_BIN       payload file            (default: firmware/sboot.bin,
#                   = boot0.bin[0xE000:0x20000+0xE000], regenerated from
#                   mmcblk0boot0.bin if lost)
#   EMMC_IMAGE      user-area image         (default: firmware/emmc-stock.img)
#   EMMC_BOOT0/1    boot partition images   (default: chiqtvhack backup)
#   SRAM_RSA_KEY    real mask-ROM SRAM key dump (default:
#                   firmware/sram-rsa-key.bin; empty = derive from EMMC_BOOT0)
#   SEED_TEE        wrapped TEE seed file   (default:
#                   firmware/efuse-seed-tee.bin; empty = no injection, OP-TEE
#                   never starts and the chain stops before U-Boot)
#   QEMU_MEM        guest RAM size          (default: 1024M)
#   SRAM_SIZE       experimental SRAM size  (default: 131072 = 128 KiB)
#   UART_LOG        serial output file      (default: live on stdio;
#                   set to a path to log to file instead)
#   UART_TIMESTAMP  1 timestamps UART_LOG lines as host-relative boot time
#                   (default: 1 when UART_LOG is used; 0 keeps raw output)
#   UART_COLOR      auto/1/0 colors terminal output in timestamp mode
#   SERIAL          full -serial spec       (overrides UART_LOG/stdin)
#   MONITOR         QEMU monitor spec       (default: unix socket; empty = none)
#   MONITOR_SOCK    monitor socket path     (default: /tmp/ch-emulator-monitor.sock)
#   TRACE_LOG       QEMU -D log file        (default: logs/sboot-trace.log)
#   CH_TRACE_REGS   set to any value        (default: unset = concise logs.
#                   Per-access MMIO register dumps - ch-riu/ch-riu-state/
#                   ch-timer/ch-xiu/ch-str/ch-magic - are gated behind this;
#                   milestone events (ch-smc64, ch-exc3) and errors always log)
#   PATCH_AUTH      1 applies the hardware-compatible runtime U-Boot auth
#                   bypass after relocation (default: 1; set 0 for strict
#                   secure-boot behaviour)
#   DISPLAY_BACKEND QEMU display backend    (default: none; sdl or gtk opens
#                   the native emulated-panel window while UART stays on the
#                   configured serial output)
#
# No timeout: Ctrl+C stops QEMU cleanly.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
QEMU=$ROOT/build/qemu/qemu-system-aarch64
CHIQ=${CHIQTVHACK:-$HOME/dev/chiqtvhack}

SBOOT_BIN=${SBOOT_BIN:-$ROOT/firmware/sboot.bin}
EMMC_IMAGE=${EMMC_IMAGE:-$ROOT/firmware/emmc-stock.img}
EMMC_BOOT0=${EMMC_BOOT0:-$CHIQ/backup_02_12_2026/mmcblk0boot0.bin}
EMMC_BOOT1=${EMMC_BOOT1:-$CHIQ/backup_02_12_2026/mmcblk0boot1.bin}
SEED_TEE=${SEED_TEE:-$ROOT/firmware/efuse-seed-tee.bin}
SRAM_RSA_KEY=${SRAM_RSA_KEY:-$ROOT/firmware/sram-rsa-key.bin}
QEMU_MEM=${QEMU_MEM:-1024M}
SRAM_SIZE=${SRAM_SIZE:-131072}
SMP=${SMP:-4}
PATCH_AUTH=${PATCH_AUTH:-1}
UART_LOG=${UART_LOG:-}
SERIAL=${SERIAL:-}
TRACE_LOG=${TRACE_LOG:-$ROOT/logs/sboot-trace.log}
DISPLAY_BACKEND=${DISPLAY_BACKEND:-none}
export CH_REMOTE_UI=1
MONITOR_SOCK=${MONITOR_SOCK:-/tmp/ch-emulator-monitor.sock}
MONITOR=${MONITOR-unix:$MONITOR_SOCK,server,nowait}

mkdir -p "$(dirname "$TRACE_LOG")"
uart_logger_pid=
uart_sock=
monitor_sock_cleanup=
UART_TIMESTAMP=${UART_TIMESTAMP:-1}
if [ -z "$SERIAL" ]; then
    if [ -n "$UART_LOG" ]; then
        : > "$UART_LOG"
        if [ "$UART_TIMESTAMP" != "0" ]; then
            uart_sock=${UART_SOCK:-/tmp/ch-emulator-uart.sock}
            rm -f "$uart_sock"
            SERIAL="unix:$uart_sock,server,nowait"
            python3 "$ROOT/tools/uart_timestamp.py" "$uart_sock" "$UART_LOG" &
            uart_logger_pid=$!
        else
            SERIAL="file:$UART_LOG"
        fi
    else
        SERIAL=stdio
    fi
fi
cleanup_uart_logger()
{
    if [ -n "$uart_logger_pid" ]; then
        kill "$uart_logger_pid" 2>/dev/null || true
        wait "$uart_logger_pid" 2>/dev/null || true
    fi
    if [ -n "$uart_sock" ]; then
        rm -f "$uart_sock"
    fi
    if [ -n "$monitor_sock_cleanup" ]; then
        rm -f "$monitor_sock_cleanup"
    fi
}
trap cleanup_uart_logger EXIT INT TERM

export CH_SRAM_SIZE=$SRAM_SIZE
export CH_AES_EXPERIMENTAL=1
export CH_PATCH_AUTH=$PATCH_AUTH
if [ -n "$SEED_TEE" ]; then
    export CH_EFUSE_SEED_TEE=$SEED_TEE
fi
if [ -n "$SRAM_RSA_KEY" ]; then
    export CH_RSA_KEY_FILE=$SRAM_RSA_KEY
fi
export CH_EMMC_IMAGE=$EMMC_IMAGE
export CH_EMMC_BOOT0=$EMMC_BOOT0
export CH_EMMC_BOOT1=$EMMC_BOOT1

if [ -n "$MONITOR" ]; then
    case "$MONITOR" in
        unix:*)
            rm -f "$MONITOR_SOCK"
            monitor_sock_cleanup=$MONITOR_SOCK
            ;;
    esac
    monitor_args="-monitor $MONITOR"
else
    monitor_args="-monitor none"
fi

args="-M ch-emulator-m7322 -accel tcg -m $QEMU_MEM -smp $SMP \
    -display $DISPLAY_BACKEND $monitor_args \
    -serial $SERIAL -netdev user,id=ch-net0,hostfwd=tcp::${SSH_HOSTFWD_PORT:-2222}-:22 -no-reboot \
    -d unimp,guest_errors -D $TRACE_LOG \
    -device loader,file=$SBOOT_BIN,addr=0x1fc00000,force-raw=on"
i=0
while [ "$i" -lt "$SMP" ]; do
    # Every core enters SBoot at the same address: boot.S checks
    # MPIDR bits [9:8] and routes secondaries to Boot_SecondaryCore,
    # which parks them in wfi until the secure monitor releases them.
    cpu_addr=0x1fc00000
    args="$args -device loader,addr=$cpu_addr,cpu-num=$i"
    i=$((i + 1))
done
# shellcheck disable=SC2086
"$QEMU" $args "$@"
