"""Synthetic AES-128 ECB DMA test, FIPS 197 public example."""
import struct
from unittest.mock import patch
from tools import smoke_mstar, smoke_m7322


def payload(mode=0x8300):
    words = []
    def load(reg, value):
        for opcode, half in ((0xe3000000, value & 65535), (0xe3400000, value >> 16)):
            words.append(opcode | (reg << 12) | ((half & 0xf000) << 4) | (half & 0xfff))
    def write(off, value):
        load(1, value)
        words.append(0xe1c010b0 | ((off & 0xf0) << 4) | (off & 15))
    load(0, 0x20100000)
    ciphertext = bytes.fromhex('69c4e0d86a7b0430d8cdb78070b4c55a')
    for i, value in enumerate(struct.unpack('<4I', ciphertext)):
        load(1, value)
        words.append(0xe5801000 | (i * 4))
    load(0, 0x1f247940)
    for off, value in ((4, mode), (8, 0), (12, 0x10), (16, 16), (20, 0), (24, 0), (28, 0x10), (32, 15), (36, 0x10)):
        write(off, value)
    for i in range(8):
        write(0x5c - i * 4, (2*i << 8) | (2*i+1))
    write(0x38, 0x80)
    write(0, 0x101)
    def check_status(expected):
        load(1, expected)
        words.extend([0xe1d02bbc, 0xe1520001, 0x1afffffe])
    check_status(1)
    write(0, 0x100)
    check_status(1)
    write(0, 0x80)
    check_status(0)
    load(0, 0x20100000)
    for i, value in enumerate(struct.unpack('<4I', bytes.fromhex('00112233445566778899aabbccddeeff'))):
        load(1, value)
        words.extend([0xe5902000 | (i*4), 0xe1520001, 0x1afffffe])
    return struct.pack('<%dI' % len(words), *words) + smoke_m7322.payload()


if __name__ == '__main__':
    with patch.dict('os.environ', {'CH_AES_EXPERIMENTAL': '1'}), patch.object(smoke_mstar, 'payload', payload), patch.object(smoke_mstar.subprocess, 'run', smoke_m7322.run):
        smoke_mstar.main(quiet=True)
    print('CH-EMU 0027 AES FIPS197 DONE RESET OK')
