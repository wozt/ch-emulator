#!/usr/bin/env python3
"""Drive the emulated U-Boot console over a unix-socket serial.

Spawns sboot.sh with -serial unix:..., waits for the << MStar >>#
prompt, sends commands from stdin (one per line, waited on), and logs
all UART traffic to logs/boot-uart.log.

Usage: tools/boot.py [--cmd "boot"] [--wait SECONDS]
"""
import argparse
import os
import socket
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SOCK = "/tmp/ch-uart.sock"
LOG = ROOT / "logs" / "boot-uart.log"


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--cmd", action="append", default=[],
                   help="U-Boot command to send once the prompt appears "
                        "(repeatable)")
    p.add_argument("--wait", type=float, default=300,
                   help="seconds to wait for the prompt (default 300)")
    p.add_argument("--after", type=float, default=30,
                   help="seconds to wait for the prompt to return after "
                        "each command (default 30)")
    p.add_argument("--script", type=Path,
                   help="file with one U-Boot command per line")
    p.add_argument("--gdb", action="store_true",
                   help="run QEMU with -s (gdbstub on :1234)")
    p.add_argument("--load", action="append", default=[],
                   metavar="FILE=ADDR",
                   help="restore FILE into guest RAM at ADDR via the gdb "
                        "stub once the prompt appears (implies --gdb)")
    a = p.parse_args()

    cmds = list(a.cmd)
    if a.script:
        cmds += [l.strip() for l in a.script.read_text().splitlines()
                 if l.strip() and not l.startswith("#")]

    try:
        os.unlink(SOCK)
    except FileNotFoundError:
        pass
    LOG.parent.mkdir(exist_ok=True)
    uart = LOG.open("wb")

    env = os.environ.copy()
    env["SERIAL"] = f"unix:{SOCK},server,nowait"
    qemu_args = []
    if a.gdb or a.load:
        qemu_args.append("-s")
    qemu = subprocess.Popen(
        [str(ROOT / "tools" / "sboot.sh"), *qemu_args],
        stdin=subprocess.DEVNULL, env=env)

    # wait for qemu to create the socket
    for _ in range(100):
        if os.path.exists(SOCK):
            break
        time.sleep(0.1)
    else:
        print("serial socket never appeared", file=sys.stderr)
        qemu.kill()
        sys.exit(1)

    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.connect(SOCK)
    s.settimeout(0.5)

    buf = b""
    deadline = time.time() + a.wait
    prompt = b"<< MStar >>#"
    while time.time() < deadline and prompt not in buf:
        try:
            data = s.recv(65536)
        except socket.timeout:
            continue
        if not data:
            break
        uart.write(data)
        uart.flush()
        buf += data
        sys.stdout.buffer.write(data)
        sys.stdout.buffer.flush()

    if prompt not in buf:
        print(f"\n[prompt not seen within {a.wait}s]", file=sys.stderr)
    else:
        for spec in a.load:
            path, _, addr = spec.partition("=")
            print(f"\n>>> gdb restore {path} -> {addr}")
            r = subprocess.run(
                ["gdb", "-batch", "-ex", "target remote :1234",
                 "-ex", f"restore {path} binary {addr}"],
                capture_output=True, text=True, timeout=300)
            sys.stdout.write(r.stdout)
            sys.stderr.write(r.stderr)
            if r.returncode != 0:
                print(f"[gdb restore failed for {spec}]", file=sys.stderr)
        for c in cmds:
            s.sendall(c.encode() + b"\r")
            print(f"\n>>> {c}")
            # drain until the prompt returns or the deadline expires
            end = time.time() + a.after
            tail = b""
            while time.time() < end:
                try:
                    data = s.recv(65536)
                except socket.timeout:
                    continue
                if not data:
                    break
                uart.write(data)
                uart.flush()
                sys.stdout.buffer.write(data)
                sys.stdout.buffer.flush()
                tail = (tail + data)[-64:]
                if prompt in tail:
                    break

    qemu.terminate()
    try:
        qemu.wait(timeout=5)
    except subprocess.TimeoutExpired:
        qemu.kill()
    uart.close()
    print(f"\n[uart log: {LOG}]")


if __name__ == "__main__":
    main()
