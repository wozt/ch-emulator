"""Exercise CMD0, CMD1, response packing and W1C acknowledgement."""
import struct
from unittest.mock import patch
from tools import smoke_m7322, smoke_mstar


def payload():
    words = [0xe3020600, 0xe3410f22]
    def write(off, val):
        words.extend([0xe3001000 | ((val & 0xf000) << 4) | (val & 0xfff),
                      0xe1c010b0 | ((off & 0xf0) << 4) | (off & 15)])
    def check(off, val):
        words.extend([0xe1d020b0 | ((off & 0xf0) << 4) | (off & 15),
                      0xe3001000 | ((val & 0xf000) << 4) | (val & 0xfff),
                      0xe1520001, 0x1afffffe])
    write(0x80, 0x40)
    write(0x84, 0)
    write(0x88, 0)
    write(0x30, 4)
    check(0, 0)
    write(0x30, 0x44)
    check(0, 2)
    check(0x30, 4)
    write(0, 2)
    check(0, 0)
    write(0x80, 0x4041)
    write(0x84, 0x80ff)
    write(0x88, 0x80)
    write(0x30, 0x46)
    check(0, 2)
    check(0x80, 0xc03f)
    check(0x84, 0x80ff)
    check(0x88, 0xff80)
    write(0, 2)
    check(0, 0)
    return struct.pack('<' + 'I' * len(words), *words) + smoke_m7322.payload()


if __name__ == '__main__':
    with patch.object(smoke_mstar, 'payload', payload), patch.object(smoke_mstar.subprocess, 'run', smoke_m7322.run):
        smoke_mstar.main(quiet=True)
    print('CH-EMU 0015 FCIE CMD OK')
