#!/bin/sh
# Inject the GPU bridge after the stock HomePortal graphics process has
# started but before SrafBrowserEngine execs. The browser opens the absolute
# path /mslib/libEGL.so, so a library-path scoped override is impossible.
# Chromium zygotes inherit already loaded libraries, making a later bind mount
# unreliable even when it precedes the first visible eglInitialize call.
set -eu

UART_LOG=${1:-/tmp/ch-gfx-debug/uart.log}
SSH_PORT=${CH_SSH_PORT:-2322}
SSH_KEY=${CH_SSH_KEY:-$HOME/.ssh/tv_chiq_key}
SHIM=$(dirname "$0")/build/libMali.so
TARGET_PATTERN=${CHGP_TARGET_PATTERN:-vendor/cobalt}
WAIT_TIMEOUT=${CHGP_WAIT_TIMEOUT:-90}
SSH_WAIT_TIMEOUT=${CHGP_SSH_WAIT_TIMEOUT:-75}
FORCE=${CHGP_FORCE_REINJECT:-0}
CHECK_ONLY=${CHGP_CHECK_ONLY:-0}

usage() {
    cat >&2 <<EOF
usage: $0 [uart.log]

Environment:
  CH_SSH_PORT             emulator SSH forwarding port (default 2322)
  CH_SSH_KEY              SSH private key (default ~/.ssh/tv_chiq_key)
  CHGP_TARGET_PATTERN     UART log readiness pattern
  CHGP_WAIT_TIMEOUT       seconds to wait for the pattern (default 90)
  CHGP_SSH_WAIT_TIMEOUT   seconds to wait for SSH before upload (default 75)
  CHGP_FORCE_REINJECT=1   replace an existing shim bind mount
  CHGP_CHECK_ONLY=1       report injection state without changing it
EOF
}

if [ "${1:-}" = "-h" ] || [ "${1:-}" = "--help" ]; then
    usage
    exit 0
fi

[ -r "$SHIM" ] || {
    echo "error: missing $SHIM; run gpu-bridge/build.sh first" >&2
    exit 1
}
[ -r "$SSH_KEY" ] || {
    echo "error: missing SSH key $SSH_KEY" >&2
    exit 1
}

ssh_tv() {
    ssh -o BatchMode=yes -o ConnectTimeout=3 \
        -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
        -i "$SSH_KEY" -p "$SSH_PORT" root@127.0.0.1 "$@"
}

shim_bound() {
    ssh_tv 'test -e /tmp/ch-gpu-shim.so && test -e /mslib/libMali.so &&
        out=$(ls -li /tmp/ch-gpu-shim.so) && set -- $out && src_inode=$1 &&
        out=$(ls -li /mslib/libMali.so) && set -- $out && dst_inode=$1 &&
        test "$src_inode" = "$dst_inode"' >/dev/null 2>&1
}

print_shim_status() {
    ssh_tv 'if [ -r /tmp/ch-gpu-shim.status ]; then echo "guest shim status:"; cat /tmp/ch-gpu-shim.status; else echo "guest shim status: no status file yet"; fi' \
        2>/dev/null || echo "guest shim status: unavailable over SSH" >&2
}

if [ "$CHECK_ONLY" = 1 ]; then
    if shim_bound; then
        echo "GPU bridge state: shim is uploaded and bound over /mslib/libMali.so" >&2
        print_shim_status
        exit 0
    fi
    echo "GPU bridge state: shim is not active" >&2
    exit 1
fi

if shim_bound && [ "$FORCE" != 1 ]; then
    echo "GPU bridge shim already active; skipping injection" >&2
    echo "set CHGP_FORCE_REINJECT=1 to replace it" >&2
    exit 0
fi

echo "waiting for SSH on port $SSH_PORT (timeout ${SSH_WAIT_TIMEOUT}s)" >&2
ssh_ready=0
elapsed=0
ssh_ticks=$((SSH_WAIT_TIMEOUT * 4))
while [ "$elapsed" -lt "$ssh_ticks" ]; do
    if ssh_tv 'true' >/dev/null 2>&1; then
        ssh_ready=1
        break
    fi
    sleep 0.25
    elapsed=$((elapsed + 1))
done
if [ "$ssh_ready" != 1 ]; then
    echo "error: SSH did not become ready within ${SSH_WAIT_TIMEOUT}s" >&2
    exit 1
fi

# Upload before the graphics readiness point. The bind mount itself is the
# timing-sensitive operation; keeping only that small action after the pattern
# avoids losing the race against Chromium's zygote under TCG emulation.
if ! gzip -c "$SHIM" | ssh -o BatchMode=yes -o ConnectTimeout=3 \
    -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
    -i "$SSH_KEY" -p "$SSH_PORT" root@127.0.0.1 \
    'gunzip -c >/tmp/ch-gpu-shim.so.tmp && chmod 755 /tmp/ch-gpu-shim.so.tmp && mv /tmp/ch-gpu-shim.so.tmp /tmp/ch-gpu-shim.so'; then
    echo "error: unable to upload the compressed shim over SSH" >&2
    exit 1
fi

# Start a guest-local watcher before the graphics boot race begins. Doing the
# bind from inside the guest removes the second SSH connection from the critical
# path; under TCG that connection can take tens of seconds and lose against
# Chromium's zygote even when the readiness pattern was seen on time.
if ! ssh_tv 'cat >/tmp/ch-gpu-shim-watch.sh && chmod 755 /tmp/ch-gpu-shim-watch.sh &&
    (nohup /tmp/ch-gpu-shim-watch.sh >/tmp/ch-gpu-shim-watch.log 2>&1 &)' <<'WATCHER'
#!/bin/sh
i=0
while [ "$i" -lt 180 ]; do
    if ps | grep -q '[W]ebUIService'; then
        break
    fi
    sleep 1
    i=$((i + 1))
done
umount /mslib/libMali.so 2>/dev/null || true
mount --bind /tmp/ch-gpu-shim.so /mslib/libMali.so
{
    echo "bind attempted at uptime $(cut -d' ' -f1 /proc/uptime 2>/dev/null)"
    ls -li /tmp/ch-gpu-shim.so /mslib/libMali.so 2>&1
} >/tmp/ch-gpu-shim-watch.status 2>&1
WATCHER
then
    echo "error: unable to install the guest-local shim watcher" >&2
    exit 1
fi

echo "waiting for the guest-local watcher to bind the shim (timeout ${WAIT_TIMEOUT}s)" >&2
if ! ssh_tv "i=0; while [ \$i -lt $WAIT_TIMEOUT ]; do test -e /tmp/ch-gpu-shim-watch.status && exit 0; sleep 1; i=\$((i + 1)); done; exit 1"; then
    echo "error: timed out after ${WAIT_TIMEOUT}s waiting for the guest-local shim bind" >&2
    exit 1
fi
echo "target process readiness detected" >&2

if ! shim_bound; then
    echo "error: bind-mount command returned success but the shim is not visible" >&2
    exit 1
fi

echo "GPU bridge shim injected and verified over /mslib/libMali.so" >&2
echo "diagnostics: guest shim logs are on stderr of graphics processes; host server logs are local" >&2
printf '%s\n' "guest progress markers: ssh -i $SSH_KEY -p $SSH_PORT root@127.0.0.1 'cat /tmp/ch-gpu-shim.status'" >&2
print_shim_status
