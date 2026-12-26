#!/usr/bin/env python3
"""Headless synthetic GOP/GWIN colour-bar test for the M7322 machine."""
import argparse
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
WIDTH, HEIGHT = 640, 480
COLORS = [
    (255, 255, 255), (255, 255, 0), (0, 255, 255), (0, 255, 0),
    (255, 0, 255), (255, 0, 0), (0, 0, 255), (0, 0, 0),
]


def pattern(width=WIDTH, height=HEIGHT):
    data = bytearray(width * height * 4)
    for y in range(height):
        for x in range(width):
            r, g, b = COLORS[x * len(COLORS) // width]
            value = (0xff << 24) | (r << 16) | (g << 8) | b
            data[(y * width + x) * 4:(y * width + x + 1) * 4] = value.to_bytes(4, 'little')
    return bytes(data)


def read_ppm(path):
    data = path.read_bytes()
    parts = data.split(b'\n', 3)
    if len(parts) != 4 or parts[0] != b'P6':
        raise ValueError('unsupported screendump format')
    width, height = map(int, parts[1].split())
    return width, height, parts[3]


def hmp(sock_path, command):
    deadline = time.time() + 5
    while not sock_path.exists() and time.time() < deadline:
        time.sleep(0.05)
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
        sock.connect(str(sock_path))
        sock.sendall((command + '\n').encode())
        time.sleep(0.2)


def run(qemu=ROOT / 'build/qemu/qemu-system-aarch64', timeout=8, hdmi3=False):
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        program = tmp / 'display-test.bin'
        framebuffer = tmp / 'framebuffer.bin'
        screen = tmp / 'screen.ppm'
        monitor = tmp / 'monitor.sock'
        elf = tmp / 'display-test.elf'
        env = os.environ.copy()
        subprocess.run([
            'arm-linux-gnueabihf-gcc', '-nostdlib', '-ffreestanding',
            *(['-DHDMI3_TEST'] if hdmi3 else []),
            '-Ttext=0x23500000', str(ROOT / 'tests/display_test.S'), '-o', str(elf),
        ], check=True)
        subprocess.run([
            'arm-linux-gnueabihf-objcopy', '-O', 'binary', '-j', '.text',
            str(elf), str(program),
        ], check=True)
        if hdmi3:
            # Opaque red, half-transparent green and transparent over blue.
            framebuffer.write_bytes(bytes.fromhex('0000ffff 00ff0080 00000000'))
            frame = tmp / 'frame.bgra'
            frame.write_bytes(bytes.fromhex('ff0000ff') * (1920 * 1080))
            env.update(CH_NATIVE_UI='1', CH_HDMI3_FRAME=str(frame))
        else:
            framebuffer.write_bytes(pattern())
        cmd = [
            str(qemu), '-M', 'ch-emulator-m7322', '-accel', 'tcg', '-m', '1024M',
            '-smp', '1', '-display', 'none', '-monitor',
            f'unix:{monitor},server,nowait', '-serial', 'none', '-nic', 'none',
            '-no-reboot',
            '-device', f'loader,file={program},addr=0x23500000,cpu-num=0,force-raw=on',
            '-device', f'loader,file={framebuffer},addr=0x23000000,force-raw=on',
        ]
        proc = subprocess.Popen(cmd, env=env, stdout=subprocess.DEVNULL,
                                stderr=subprocess.PIPE)
        try:
            time.sleep(1)
            hmp(monitor, f'screendump {screen}')
            deadline = time.time() + timeout
            while not screen.exists() and time.time() < deadline:
                time.sleep(0.1)
            width, height, pixels = read_ppm(screen)
            expected_size = (1920, 1080) if hdmi3 else (WIDTH, HEIGHT)
            if (width, height) != expected_size:
                raise AssertionError(f'unexpected console size {width}x{height}')
            def pixel(x, y):
                off = (y * width + x) * 3
                return tuple(pixels[off:off + 3])
            samples = {
                (0, 0): (255, 0, 0), (1, 0): (0, 128, 127),
                (2, 0): (0, 0, 255), (1919, 1079): (0, 0, 255),
            } if hdmi3 else {
                (0, 0): COLORS[0], (79, 100): COLORS[0],
                (80, 100): COLORS[1], (319, 240): COLORS[3],
                (320, 240): COLORS[4], (639, 479): COLORS[7],
            }
            for point, expected in samples.items():
                got = pixel(*point)
                if got != expected:
                    raise AssertionError(f'{point}: got {got}, expected {expected}')
        finally:
            proc.kill()
            proc.wait()
    print('CH-EMU HDMI3 OVERLAY OK' if hdmi3 else 'CH-EMU DISPLAY COLORBAR OK')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--qemu', type=Path, default=ROOT / 'build/qemu/qemu-system-aarch64')
    parser.add_argument('--hdmi3', action='store_true')
    args = parser.parse_args()
    run(args.qemu, hdmi3=args.hdmi3)


if __name__ == '__main__':
    main()
