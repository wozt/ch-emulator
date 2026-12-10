#!/usr/bin/env python3
"""Timestamped UART socket relay for the emulator.

Connects to QEMU's unix serial socket and writes complete lines with a
monotonic host timestamp. The byte stream is left otherwise unchanged.
"""
import os
import re
import socket
import sys
import time
from datetime import datetime


def color_enabled(out):
    setting = os.environ.get("UART_COLOR", "auto").lower()
    if setting in ("1", "yes", "always"):
        return True
    if setting in ("0", "no", "never"):
        return False
    return out == "-" and sys.stdout.isatty()


def main():
    if len(sys.argv) != 3:
        print("usage: uart_timestamp.py SOCKET OUTPUT", file=sys.stderr)
        return 2
    sock_path, out_path = sys.argv[1:]
    start = time.monotonic()
    last_emit = start
    use_color = color_enabled(out_path)

    deadline = time.monotonic() + 15
    while True:
        try:
            sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            sock.connect(sock_path)
            break
        except OSError:
            try:
                sock.close()
            except Exception:
                pass
            if time.monotonic() > deadline:
                print(f"uart timestamp relay: cannot connect to {sock_path}",
                      file=sys.stderr)
                return 1
            time.sleep(0.02)

    out = sys.stdout if out_path == "-" else open(out_path, "w", encoding="utf-8", errors="replace")
    pending = b""
    error_re = re.compile(r"error|fail|panic|oops|timeout|bug", re.I)
    warn_re = re.compile(r"warn", re.I)

    def emit(raw):
        nonlocal last_emit
        now = time.monotonic()
        gap = now - last_emit
        last_emit = now
        text = raw.rstrip(b"\r").decode("utf-8", "replace")
        now_dt = datetime.now()
        stamp = now_dt.strftime("%d/%m/%y %H:%M:%S:") + f"{now_dt.microsecond // 10000:02d}"
        prefix = f"[{stamp}]"
        gap_note = f" gap={gap:.3f}s" if gap >= 0.250 else ""
        line = f"{prefix}{gap_note} {text}\n"
        if use_color:
            if error_re.search(text):
                line = "\x1b[31m" + line.rstrip("\n") + "\x1b[0m\n"
            elif warn_re.search(text):
                line = "\x1b[33m" + line.rstrip("\n") + "\x1b[0m\n"
            else:
                line = "\x1b[36m" + prefix + "\x1b[0m" + gap_note + " " + text + "\n"
        out.write(line)
        out.flush()

    try:
        while True:
            data = sock.recv(4096)
            if not data:
                if pending:
                    emit(pending)
                break
            pending += data
            while b"\n" in pending:
                line, pending = pending.split(b"\n", 1)
                emit(line)
    finally:
        try:
            sock.close()
        finally:
            if out is not sys.stdout:
                out.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
