#!/usr/bin/env python3
"""Small reproducible host-side GPU bridge throughput benchmark.

This is not a GPU benchmark. It measures the bridge's synchronous readback
path (Mesa glReadPixels plus loopback protocol transfer), which is the path
used by the current DirectFB presentation implementation.
"""
import argparse
import os
import socket
import struct
import subprocess
import tempfile
import time
from pathlib import Path

MAGIC = 0x43504742
ROOT = Path(__file__).resolve().parent


def u32(v):
    return struct.pack('<I', v & 0xffffffff)


def f32(v):
    return struct.pack('<f', v)


class Client:
    def __init__(self, port):
        self.sock = socket.create_connection(('127.0.0.1', port), timeout=3)
        self.sequence = 0

    def close(self):
        self.sock.close()

    def exact(self, size):
        out = b''
        while len(out) < size:
            chunk = self.sock.recv(size - len(out))
            if not chunk:
                raise EOFError('host closed connection')
            out += chunk
        return out

    def rpc(self, opcode, payload=b''):
        self.sequence += 1
        self.sock.sendall(struct.pack('<IIII', MAGIC, opcode, len(payload), self.sequence) + payload)
        magic, response_opcode, length, sequence = struct.unpack('<IIII', self.exact(16))
        if magic != MAGIC or response_opcode != opcode or sequence != self.sequence:
            raise RuntimeError('invalid response framing')
        return self.exact(length)


def words(data):
    return struct.unpack('<' + 'I' * (len(data) // 4), data)


def setup(client, width, height):
    attrs = [(0x3024, 8), (0x3023, 8), (0x3022, 8), (0x3021, 8),
             (0x3033, 1), (0x3040, 4)]
    payload = u32(len(attrs)) + u32(1) + b''.join(u32(a) + u32(b) for a, b in attrs)
    chosen = words(client.rpc(5, payload))
    if len(chosen) < 4 or chosen[0] != 1:
        raise RuntimeError('eglChooseConfig failed')
    config = chosen[3]
    ctx_payload = u32(config) + u32(0) + u32(1) + u32(0x3098) + u32(2)
    ctx = words(client.rpc(7, ctx_payload))[0]
    surf = words(client.rpc(11, u32(config) + u32(width) + u32(height)))[0]
    made = words(client.rpc(9, u32(surf) + u32(surf) + u32(ctx)))
    if not ctx or not surf or made[0] != 1:
        raise RuntimeError('EGL context setup failed')
    return ctx, surf


def free_port():
    probe = socket.socket()
    probe.bind(('127.0.0.1', 0))
    port = probe.getsockname()[1]
    probe.close()
    return port


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--binary', default=str(ROOT / 'build' / 'ch-gpu-host'))
    parser.add_argument('--width', type=int, default=512)
    parser.add_argument('--height', type=int, default=512)
    parser.add_argument('--frames', type=int, default=30)
    args = parser.parse_args()

    env = os.environ.copy()
    env['EGL_PLATFORM'] = 'surfaceless'
    env['CHGP_HOST_STATS'] = '1'
    port = free_port()
    with tempfile.TemporaryFile() as log:
        proc = subprocess.Popen([args.binary, str(port)], stdout=log,
                                stderr=subprocess.STDOUT, env=env)
        try:
            deadline = time.time() + 4
            while True:
                try:
                    client = Client(port)
                    break
                except OSError:
                    if time.time() > deadline:
                        raise
                    time.sleep(0.05)
            try:
                ctx, surf = setup(client, args.width, args.height)
                payload = (u32(0) + u32(0) + u32(args.width) + u32(args.height) +
                           u32(0x1908) + u32(0x1401) + u32(args.width * args.height * 4))
                start = time.perf_counter()
                for _ in range(args.frames):
                    client.rpc(17, f32(0.25) + f32(0.5) + f32(0.75) + f32(1))
                    client.rpc(18, u32(0x4000))
                    response = client.rpc(2025, payload)
                    if words(response[:4])[0] != args.width * args.height * 4:
                        raise RuntimeError('short readback')
                elapsed = time.perf_counter() - start
                mib = args.width * args.height * 4 * args.frames / (1024 * 1024)
                print(f'frames={args.frames} size={args.width}x{args.height} '
                      f'total={elapsed:.3f}s frame-avg={elapsed / args.frames * 1000:.3f}ms '
                      f'readback-throughput={mib / elapsed:.1f}MiB/s')
                try:
                    stats = words(client.rpc(21))
                    if len(stats) >= 6 and (stats[0] or stats[1]):
                        count = stats[0] | (stats[1] << 32)
                        ns = stats[4] | (stats[5] << 32)
                        print(f'host-glReadPixels-avg={ns / count / 1e6:.3f}ms count={count}')
                except (EOFError, OSError, RuntimeError):
                    pass
                client.rpc(13, u32(ctx))
                client.rpc(12, u32(surf))
            finally:
                client.close()
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=2)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
            log.seek(0)
            text = log.read().decode('utf-8', 'replace')
            for line in text.splitlines():
                if 'readpix avg=' in line:
                    print(line)


if __name__ == '__main__':
    main()
