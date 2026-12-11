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
import selectors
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

    # Optional input-mux socket: bytes written by any client are forwarded
    # to QEMU. QEMU accepts only one serial client, so input cannot simply
    # bypass this relay when timestamp logging is enabled.
    input_path = os.environ.get("UART_INPUT_SOCK", "/tmp/ch-emulator-uart-input.sock")
    input_server = None
    input_clients = set()
    selector = selectors.DefaultSelector()
    selector.register(sock, selectors.EVENT_READ, "serial")
    if input_path:
        try:
            os.unlink(input_path)
        except FileNotFoundError:
            pass
        input_server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        input_server.bind(input_path)
        input_server.listen(4)
        input_server.setblocking(False)
        selector.register(input_server, selectors.EVENT_READ, "listen")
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
            for key, _ in selector.select():
                if key.data == "serial":
                    data = sock.recv(4096)
                    if not data:
                        if pending:
                            emit(pending)
                        return 0
                    pending += data
                    while b"\n" in pending:
                        line, pending = pending.split(b"\n", 1)
                        emit(line)
                elif key.data == "listen":
                    client, _ = input_server.accept()
                    client.setblocking(False)
                    input_clients.add(client)
                    selector.register(client, selectors.EVENT_READ, "input")
                else:
                    client = key.fileobj
                    try:
                        data = client.recv(4096)
                    except OSError:
                        data = b""
                    if data:
                        try:
                            sock.sendall(data)
                        except OSError:
                            return 0
                    else:
                        selector.unregister(client)
                        input_clients.discard(client)
                        client.close()
    finally:
        for client in list(input_clients):
            client.close()
        if input_server is not None:
            input_server.close()
            if input_path:
                try:
                    os.unlink(input_path)
                except FileNotFoundError:
                    pass
        try:
            sock.close()
        finally:
            if out is not sys.stdout:
                out.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
