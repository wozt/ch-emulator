#!/bin/sh
# Boot the real SBoot payload (sboot.bin extracted at boot0.bin+0xE000)
# on the ch-emulator-m7322 machine, against the real eMMC image.
#
# Usage: tools/start.sh [options] [--] [extra qemu args...]  (Ctrl+C to quit)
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
#   DISPLAY_BACKEND QEMU display backend    (default: auto = sdl when a
#                   desktop display is available, none otherwise; use
#                   --headless for explicit headless mode)
#   GTK_REMOTE      auto/1/0 external GTK remote control with SDL
#                   (default: auto = enabled for sdl, disabled otherwise;
#                   gtk already embeds its own remote strip)
#   GTK_REMOTE_ON_TOP 1 keeps the external GTK remote above other windows
#                   (default: 0)
#   GPU_BRIDGE      auto/1/0 starts the GPU bridge host server needed by
#                   in-guest EGL/GLES apps (default: auto = on when the
#                   ch-gpu-host binary exists; the shim connects to
#                   10.0.2.2:18347 by default)
#   CH_GPU_SHIM     guest ARM library for the stock eMMC volatile overlay
#                   (default: gpu-bridge/build/libMali.so; empty disables)
#
# No timeout: Ctrl+C stops QEMU cleanly.
set -eu

usage()
{
    cat <<'EOF'
Usage: tools/start.sh [options] [--] [extra qemu args...]

Default desktop mode starts everything needed for interactive emulation:
the QEMU SDL video window plus the standalone GTK CHiQ remote control.
Press Ctrl+C in the terminal to stop QEMU and the remote.

Display/input options:
  --headless          run without a video window or GTK remote
  --sdl               use the SDL video window and external GTK remote
  --gtk               use the GTK video window with its embedded remote strip
  --4k                keep full UHD scanout instead of native desktop UI size
  --hdmi1 FILE|test   loop a local video or a moving test pattern (FFmpeg)
  --hdmi2 FILE|test   attach an independent HDMI2 source
  --hdmi3 FILE|test   attach an independent HDMI3 source
  --av FILE|test      experimental PAL composite input
  --silent-inputs     disable audio decoding for video files
  --no-display        disable the video window but leave remote selection unchanged
  --remote            force the standalone GTK remote on
  --no-remote         disable the standalone GTK remote
  --remote-on-top     keep the standalone GTK remote above other windows

Common machine options:
  --smp N             number of emulated CPUs (default: 4; this firmware needs 4)
  --mem SIZE          guest RAM size (default: 1024M)
  --ssh-port PORT     host TCP port forwarded to guest SSH (default: 2222)

I/O and logging options:
  --uart-log FILE     log serial output to FILE instead of the terminal
  --trace-log FILE    QEMU debug trace file (default: logs/sboot-trace.log)
  --serial SPEC       full QEMU -serial specification, overriding UART_LOG
  --monitor SPEC      full QEMU monitor specification (default: unix socket)
  -h, --help          show this help and exit

Everything after the first unknown option or after -- is passed directly to
qemu-system-aarch64. Examples:

  tools/start.sh
  tools/start.sh --headless --uart-log /tmp/ch-uart.log
  tools/start.sh --sdl --remote-on-top --ssh-port 2356
  tools/start.sh --gtk -- -full-screen

Advanced inputs can still be overridden with environment variables:
  SBOOT_BIN EMMC_IMAGE EMMC_BOOT0 EMMC_BOOT1 SEED_TEE SRAM_RSA_KEY
  QEMU_MEM SRAM_SIZE SMP PATCH_AUTH SSH_HOSTFWD_PORT UART_LOG SERIAL
  UART_TIMESTAMP UART_COLOR MONITOR MONITOR_SOCK TRACE_LOG CH_TRACE_REGS
  DISPLAY_BACKEND GTK_REMOTE GTK_REMOTE_ON_TOP
EOF
}

missing_option_value()
{
    echo "error: option '$1' requires a value" >&2
    echo "try 'tools/start.sh --help'" >&2
    exit 2
}

cli_display_backend=
hdmi1=
hdmi2=
hdmi3=
av=
input_audio=1
full_panel=0
cli_gtk_remote=
cli_remote_on_top=
cli_smp=
cli_mem=
cli_ssh_port=
cli_uart_log=
cli_trace_log=
cli_serial=
cli_monitor=

while [ "$#" -gt 0 ]; do
    case "$1" in
        -h|--help)
            usage
            exit 0
            ;;
        --headless)
            cli_display_backend=none
            cli_gtk_remote=0
            ;;
        --sdl)
            cli_display_backend=sdl
            ;;
        --gtk)
            cli_display_backend=gtk
            ;;
        --4k)
            full_panel=1
            ;;
        --silent-inputs)
            input_audio=0
            ;;
        --hdmi1|--hdmi2|--hdmi3|--av)
            [ "$#" -ge 2 ] || missing_option_value "$1"
            case "$1" in
                --hdmi1) hdmi1=$2 ;;
                --hdmi2) hdmi2=$2 ;;
                --hdmi3) hdmi3=$2 ;;
                --av) av=$2 ;;
            esac
            shift 2
            continue
            ;;
        --no-display)
            cli_display_backend=none
            ;;
        --remote)
            cli_gtk_remote=1
            ;;
        --no-remote)
            cli_gtk_remote=0
            ;;
        --remote-on-top)
            cli_remote_on_top=1
            ;;
        --smp)
            [ "$#" -ge 2 ] || missing_option_value "$1"
            cli_smp=$2
            shift 2
            continue
            ;;
        --mem)
            [ "$#" -ge 2 ] || missing_option_value "$1"
            cli_mem=$2
            shift 2
            continue
            ;;
        --ssh-port)
            [ "$#" -ge 2 ] || missing_option_value "$1"
            cli_ssh_port=$2
            shift 2
            continue
            ;;
        --uart-log)
            [ "$#" -ge 2 ] || missing_option_value "$1"
            cli_uart_log=$2
            shift 2
            continue
            ;;
        --trace-log)
            [ "$#" -ge 2 ] || missing_option_value "$1"
            cli_trace_log=$2
            shift 2
            continue
            ;;
        --serial)
            [ "$#" -ge 2 ] || missing_option_value "$1"
            cli_serial=$2
            shift 2
            continue
            ;;
        --monitor)
            [ "$#" -ge 2 ] || missing_option_value "$1"
            cli_monitor=$2
            shift 2
            continue
            ;;
        --smp=*)
            cli_smp=${1#*=}
            ;;
        --mem=*)
            cli_mem=${1#*=}
            ;;
        --ssh-port=*)
            cli_ssh_port=${1#*=}
            ;;
        --uart-log=*)
            cli_uart_log=${1#*=}
            ;;
        --trace-log=*)
            cli_trace_log=${1#*=}
            ;;
        --serial=*)
            cli_serial=${1#*=}
            ;;
        --monitor=*)
            cli_monitor=${1#*=}
            ;;
        --)
            shift
            break
            ;;
        *)
            # Unknown arguments belong to QEMU. Keep them and the rest in $@.
            break
            ;;
    esac
    shift
done

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
QEMU=$ROOT/build/qemu/qemu-system-aarch64
CHIQ=${CHIQTVHACK:-$HOME/dev/chiqtvhack}

SBOOT_BIN=${SBOOT_BIN:-$ROOT/firmware/sboot.bin}
EMMC_IMAGE=${EMMC_IMAGE:-$ROOT/firmware/emmc-stock.img}
EMMC_BOOT0=${EMMC_BOOT0:-$CHIQ/backup_02_12_2026/mmcblk0boot0.bin}
EMMC_BOOT1=${EMMC_BOOT1:-$CHIQ/backup_02_12_2026/mmcblk0boot1.bin}
SEED_TEE=${SEED_TEE:-$ROOT/firmware/efuse-seed-tee.bin}
SRAM_RSA_KEY=${SRAM_RSA_KEY:-$ROOT/firmware/sram-rsa-key.bin}
QEMU_MEM=${cli_mem:-${QEMU_MEM:-1024M}}
SRAM_SIZE=${SRAM_SIZE:-131072}
SMP=${cli_smp:-${SMP:-4}}
PATCH_AUTH=${PATCH_AUTH:-1}
UART_LOG=${cli_uart_log:-${UART_LOG:-}}
SERIAL=${cli_serial:-${SERIAL:-}}
TRACE_LOG=${cli_trace_log:-${TRACE_LOG:-$ROOT/logs/sboot-trace.log}}
DISPLAY_BACKEND=${cli_display_backend:-${DISPLAY_BACKEND:-auto}}
export CH_REMOTE_UI=1
MONITOR_SOCK=${MONITOR_SOCK:-/tmp/ch-emulator-monitor.sock}
MONITOR=${cli_monitor:-${MONITOR-unix:$MONITOR_SOCK,server,nowait}}
SSH_HOSTFWD_PORT=${cli_ssh_port:-${SSH_HOSTFWD_PORT:-2222}}

# Auto means desktop mode when a display server is available. In a shell
# without X11/Wayland it degrades to headless mode instead of making QEMU
# fail while trying to open SDL.
if [ "$DISPLAY_BACKEND" = "auto" ]; then
    if [ -n "${DISPLAY:-}" ] || [ -n "${WAYLAND_DISPLAY:-}" ]; then
        DISPLAY_BACKEND=sdl
    else
        DISPLAY_BACKEND=none
        echo "note: no display server detected; using headless mode" >&2
    fi
fi

if [ "$full_panel" = 0 ] && [ "$DISPLAY_BACKEND" != none ]; then
    export CH_NATIVE_UI=1
fi
mkdir -p "$(dirname "$TRACE_LOG")"
video_pid=
video_dir=
audio_args=
uart_logger_pid=
uart_sock=
monitor_sock_cleanup=
remote_pid=
gpu_host_pid=
GTK_REMOTE=${cli_gtk_remote:-${GTK_REMOTE:-auto}}
GTK_REMOTE_ON_TOP=${cli_remote_on_top:-${GTK_REMOTE_ON_TOP:-0}}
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
    if [ -n "$video_pid" ]; then
        kill "$video_pid" 2>/dev/null || true
        wait "$video_pid" 2>/dev/null || true
    fi
    if [ -n "$video_dir" ]; then
        rm -f "$video_dir"/*.bgra "$video_dir"/*.bgra.tmp "$video_dir"/*.bgra.pcm \
            "$video_dir"/*.request "$video_dir"/*.reading "$video_dir"/*.status "$video_dir"/*.log
        rmdir "$video_dir" || true
    fi
    if [ -n "$uart_logger_pid" ]; then
        kill "$uart_logger_pid" 2>/dev/null || true
        wait "$uart_logger_pid" 2>/dev/null || true
    fi
    if [ -n "$uart_sock" ]; then
        rm -f "$uart_sock"
    fi
    if [ -n "$remote_pid" ]; then
        kill "$remote_pid" 2>/dev/null || true
        wait "$remote_pid" 2>/dev/null || true
    fi
    if [ -n "$gpu_host_pid" ]; then
        kill "$gpu_host_pid" 2>/dev/null || true
        wait "$gpu_host_pid" 2>/dev/null || true
    fi
    if [ -n "$monitor_sock_cleanup" ]; then
        rm -f "$monitor_sock_cleanup"
    fi
}
trap cleanup_uart_logger EXIT INT TERM

if [ "$DISPLAY_BACKEND" = sdl ] || [ "$GTK_REMOTE" = 1 ] ||
   [ -n "$hdmi1$hdmi2$hdmi3$av" ]; then
    for src in "$hdmi1" "$hdmi2" "$hdmi3" "$av"; do
        case "$src" in
            ''|test|/dev/video*) ;;
            *) [ -f "$src" ] || { echo "Video not found: $src" >&2; exit 1; } ;;
        esac
    done
    video_dir=$(mktemp -d /dev/shm/ch-inputs.XXXXXXXX)
    export CH_INPUT_DIR="$video_dir"
    export CH_HDMI1_SOURCE="$hdmi1" CH_HDMI2_SOURCE="$hdmi2" CH_HDMI3_SOURCE="$hdmi3" CH_AV_SOURCE="$av"
    if [ "$input_audio" = 1 ] && { [ -n "${CH_AUDIO_DRIVER:-}" ] || pactl info >/dev/null 2>&1; }; then
        export CH_INPUT_AUDIO=1
        audio_args="-audiodev ${CH_AUDIO_DRIVER:-pa},id=chvideo"
    fi
    for port in HDMI1 HDMI2 HDMI3 AV; do
        export "CH_${port}_FRAME=$video_dir/$port.bgra"
        if [ -n "$audio_args" ]; then
            mkfifo "$video_dir/$port.bgra.pcm"
        fi
    done
    python3 "$ROOT/tools/video_inputs.py" "$video_dir" "$hdmi1" "$hdmi2" "$hdmi3" "$av" &
    video_pid=$!
fi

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

args="-M ch-emulator-m7322 -accel tcg -m $QEMU_MEM -smp $SMP $audio_args \
    -display $DISPLAY_BACKEND $monitor_args \
    -serial $SERIAL -netdev user,id=ch-net0,hostfwd=tcp::${SSH_HOSTFWD_PORT}-:22 -no-reboot \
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

# With the SDL backend there is no GTK container in which the embedded
# remote strip can live, so launch the standalone GTK remote beside the
# emulator window. The gtk backend already has the integrated strip.
want_gtk_remote=0
case "$GTK_REMOTE" in
    1|yes|true)
        want_gtk_remote=1
        ;;
    auto)
        if [ "$DISPLAY_BACKEND" = "sdl" ]; then
            want_gtk_remote=1
        fi
        ;;
esac
if [ "$want_gtk_remote" = "1" ]; then
    if [ -n "${DISPLAY:-}" ] || [ -n "${WAYLAND_DISPLAY:-}" ]; then
        if [ "$GTK_REMOTE_ON_TOP" != "0" ]; then
            python3 "$ROOT/tools/ch_remote.py" --always-on-top &
        else
            python3 "$ROOT/tools/ch_remote.py" &
        fi
        remote_pid=$!
        echo "GTK remote control started (pid $remote_pid)"
    else
        echo "warning: GTK remote requested but no display is available" >&2
    fi
fi

# GPU bridge: the host rendering server is integrated into the QEMU binary
# (qemu-overlay/hw/arm/ch_gpuhost.c) since the standalone process repeatedly
# died or never started while the machine kept running, silently breaking
# every guest EGL client (SOURCE menu, test patterns, PIP renderer).
# GPU_BRIDGE=external starts the legacy standalone server instead, e.g. when
# running an older QEMU binary; GPU_BRIDGE=0 disables guest GPU rendering.
GPU_BRIDGE=${GPU_BRIDGE:-auto}
GPU_BRIDGE_PORT=${GPU_BRIDGE_PORT:-18347}
GPU_HOST_BIN=$ROOT/gpu-bridge/build/ch-gpu-host
if [ "$GPU_BRIDGE" = "external" ]; then
    if [ ! -x "$GPU_HOST_BIN" ]; then
        echo "warning: $GPU_HOST_BIN missing; run gpu-bridge/build.sh" >&2
    elif ss -tln 2>/dev/null | grep -q ":$GPU_BRIDGE_PORT "; then
        echo "note: GPU bridge port $GPU_BRIDGE_PORT already served; reusing it"
    else
        "$GPU_HOST_BIN" "$GPU_BRIDGE_PORT" >"${GPU_BRIDGE_LOG:-/tmp/ch-gpu-host.log}" 2>&1 &
        gpu_host_pid=$!
        echo "GPU bridge host server started (pid $gpu_host_pid, port $GPU_BRIDGE_PORT)"
    fi
fi
if [ "$GPU_BRIDGE" != "0" ]; then
    CH_GPU_SHIM=${CH_GPU_SHIM-"$ROOT/gpu-bridge/build/libMali.so"}
    if [ -r "$CH_GPU_SHIM" ]; then
        export CH_GPU_SHIM
    elif [ -n "$CH_GPU_SHIM" ]; then
        echo "warning: missing $CH_GPU_SHIM; run gpu-bridge/build.sh for the SOURCE menu" >&2
    fi
else
    unset CH_GPU_SHIM
fi

# shellcheck disable=SC2086
"$QEMU" $args "$@"
