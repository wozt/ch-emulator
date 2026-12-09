"""Exercise CMD0, CMD1, response packing and W1C acknowledgement."""
import struct
from unittest.mock import patch
from tools import smoke_m7322, smoke_mstar


def payload(ext=False, switch=False, config=False, bus=False, storage=False, multiblock=False):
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
    def cmd(index, arg, ctrl):
        write(0x80, ((arg >> 24) << 8) | 0x40 | index)
        write(0x84, (arg & 0xff00) | ((arg >> 16) & 0xff))
        write(0x88, arg & 0xff)
        write(0x30, ctrl | 0x40)
        events = 0x12 if index in (6, 12) else 2
        check(0, events)
        write(0, events)
    cmd(2, 0, 7)
    check(0x80, 0x013f)
    cmd(3, 0x10000, 6)
    check(0x80, 3)
    check(0x84, 0x0700)
    cmd(9, 0x10000, 7)
    check(0x80, 0xd03f)
    cmd(7, 0x10000, 6)
    check(0x84, 0x0900)
    cmd(13, 0x10000, 6)
    check(0x80, 13)
    check(0x84, 0x0900)
    cmd(16, 512, 6)
    check(0x80, 16)
    if ext:
        cmd(6, 0x03b90100, 6)
        if switch:
            cmd(6, 0x01af0100, 6)
            cmd(6, 0x02af0100, 6)
            cmd(6, 0x01af0100, 6)
        if config:
            cmd(6, 0x03a20100, 6)
            check(0x88, 0xff00)
            cmd(6, 0x03bb0300, 6)
            cmd(6, 0x03b30800, 6)
            cmd(6, 0x03b30100, 6)  # unsupported boot partition access
            check(0x88, 0xff80)
        if bus:
            cmd(6, 0x03b70200, 6)
            check(0x88, 0xff00)
            write(0xfc, 0)
            write(0xfc, 1)
            cmd(13, 0x10000, 6)
            check(0x84, 0x0900)
        write(0x0c, 0)
        write(0x10, 0x10)  # MIU0 offset 0x100000
        write(0x14, 512)
        write(0x18, 0)
        write(0x20, 1)
        write(0x24, 512)
        write(0x80, 0x48)
        write(0x84, 0)
        write(0x88, 0)
        write(0x30, 0x4e)
        check(0, 3)
        write(0, 3)
        # Read EXT_CSD[185] and [192] from physical RAM.
        words.extend([0xe3000000, 0xe3420010])
        words.extend([0xe5d020b9, 0xe3520001, 0x1afffffe,
                      0xe5d020c0, 0xe3520007, 0x1afffffe])
        if switch:
            words.extend([0xe5d020af, 0xe3520001, 0x1afffffe])
        if config:
            words.extend([0xe5d020a2, 0xe3520001, 0x1afffffe,
                          0xe5d020bb, 0xe3520003, 0x1afffffe,
                          0xe5d020b3, 0xe3520008, 0x1afffffe])
        if bus:
            words.extend([0xe5d020b7, 0xe3520002, 0x1afffffe])
    if storage:
        write(0x0c, 0)
        write(0x10, 0x10)
        write(0x14, 512)
        write(0x18, 0)
        write(0x20, 1)
        write(0x24, 512)
        write(0x80, 0x51)
        write(0x84, 0)
        write(0x88, 1)
        write(0x30, 0x4e)
        check(0, 3)
        write(0, 3)
        write(0x14, 1024)
        write(0x20, 2)
        cmd(23, 0x8000003e, 6)
        check(0x84, 0x0900)
        cmd(12, 0, 6)
        cmd(23, 2, 6)
        write(0x80, 0x52)
        write(0x84, 0)
        write(0x88, 1)
        write(0x30, 0x4e)
        check(0, 3)
        write(0, 3)
        words.extend([0xe3000000, 0xe3420010,
                      0xe5d02000, 0xe352005a, 0x1afffffe,
                      0xe5d02200, 0xe35200a5, 0x1afffffe])
    if multiblock:
        write(0x0c, 0x3d38)
        write(0x10, 0x0462)
        write(0x14, 31744)
        write(0x18, 0)
        write(0x20, 62)
        write(0x24, 512)
        cmd(23, 0x8000003e, 6)
        write(0x80, 0x52)
        write(0x84, 0)
        write(0x88, 1)
        write(0x30, 0x4e)
        check(0, 3)
        write(0, 3)
        # Compare every byte against the known 0x5a pattern.
        words.extend([0xe3030d38, 0xe3420462, 0xe3071c00,
                      0xe4d02001, 0xe352005a, 0x1afffffe,
                      0xe2511001, 0x1afffffa])
    return struct.pack('<' + 'I' * len(words), *words) + smoke_m7322.payload()


if __name__ == '__main__':
    with patch.object(smoke_mstar, 'payload', payload), patch.object(smoke_mstar.subprocess, 'run', smoke_m7322.run):
        smoke_mstar.main(quiet=True)
    print('CH-EMU 0016 FCIE IDENT OK')
