#!/bin/sh
# Inject the GPU bridge after the stock graphics stack has initialized.
# The browser opens the absolute path /mslib/libEGL.so, so a library-path
# scoped override is impossible.  Waiting for the Sraf browser engine join
# keeps early system EGL users on the stock library while still preceding the
# Chromium GPU process by several seconds.
set -eu

UART_LOG=${1:-/tmp/ch-gfx-debug/uart.log}
SSH_PORT=${CH_SSH_PORT:-2322}
SSH_KEY=${CH_SSH_KEY:-$HOME/.ssh/tv_chiq_key}
SHIM=$(dirname "$0")/build/libMali.so

[ -r "$SHIM" ] || {
    echo "missing $SHIM; run gpu-bridge/build.sh first" >&2
    exit 1
}

echo "waiting for SrafBrowserEngine join in $UART_LOG" >&2
for i in $(seq 1 240); do
    if grep -aq 'Join success(SrafBrowserEngine)' "$UART_LOG" 2>/dev/null; then
        break
    fi
    sleep 0.25
done

grep -aq 'Join success(SrafBrowserEngine)' "$UART_LOG" 2>/dev/null || {
    echo "timed out waiting for SrafBrowserEngine" >&2
    exit 1
}

# Write through a temporary file and bind it over libMali.so.  libEGL.so and
# libGLESv2.so are symlinks to libMali.so in the stock firmware, so this covers
# Chromium's absolute dlopen('/mslib/libEGL.so') path as well.
cat "$SHIM" | ssh -o BatchMode=yes -o ConnectTimeout=2 \
    -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
    -i "$SSH_KEY" -p "$SSH_PORT" root@127.0.0.1 \
    'cat >/tmp/ch-gpu-shim.so && chmod 755 /tmp/ch-gpu-shim.so && mount --bind /tmp/ch-gpu-shim.so /mslib/libMali.so'

echo "GPU bridge shim injected after SrafBrowserEngine join" >&2
