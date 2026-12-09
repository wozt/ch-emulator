"""Exercise the candidate 16550 UART with four-byte register spacing."""
import struct
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MARKER = b'CH-EMU 0005 UART OK\n'


def payload(regshift=2):
    stride = 1 << regshift
    # r0 = 0x1f201300; set DLAB; write divisor; clear DLAB.
    words = [0xe3010300, 0xe3410f20, 0xe3a01083, 0xe5c01000 | (3 * stride),
             0xe3a01001, 0xe5c01000, 0xe3a01000, 0xe5c01000 | stride,
             0xe5d02000, 0xe3520001, 0x1afffffe,
             0xe3a01003, 0xe5c01000 | (3 * stride)]
    for char in MARKER:
        # Poll THRE before each byte.
        words += [(0xe5902000 if regshift == 3 else 0xe5d02000) | (5 * stride), 0xe3120020, 0x0afffffc,
                  0xe3a01000 | char, 0xe5c01000]
    words.append(0xeafffffe)
    return struct.pack('<' + 'I' * len(words), *words)


def main(*, quiet=False):
    with tempfile.TemporaryDirectory() as tmp:
        image = Path(tmp) / 'test.bin'
        image.write_bytes(payload())
        cmd = [str(ROOT / 'build/qemu/qemu-system-aarch64'), '-M',
               'ch-emulator-mstar', '-accel', 'tcg', '-m', '64M',
               '-display', 'none', '-monitor', 'none', '-serial', 'stdio',
               '-nic', 'none', '-no-reboot', '-device',
               f'loader,file={image},addr=0x40000000,cpu-num=0,force-raw=on']
        try:
            r = subprocess.run(cmd, capture_output=True, timeout=5, check=True)
            out = r.stdout
        except subprocess.TimeoutExpired as e:
            out = e.stdout or b''
        if MARKER not in out:
            raise SystemExit(f'Missing spaced UART marker: {out!r}')
        if not quiet:
            print(MARKER.decode().strip())


if __name__ == '__main__':
    main()
