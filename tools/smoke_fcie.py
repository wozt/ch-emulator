"""Exercise FCIE v5 reset and read-only status bits."""
import struct
from unittest.mock import patch
from tools import smoke_m7322, smoke_mstar


def payload():
    # r0 = 0x1f2226fc; verify initial release, then two reset cycles.
    words = [0xe30206fc, 0xe3410f22, 0xe1d020b0,
             0xe3520001, 0x1afffffe]
    for _ in range(2):
        for written, expected in [(0, 0x1e), (0x1e, 0x1e), (0x1f, 1), (1, 1)]:
            words += [0xe3a01000 | written, 0xe1c010b0, 0xe1d020b0,
                      0xe3520000 | expected, 0x1afffffe]
    return struct.pack('<' + 'I' * len(words), *words) + smoke_m7322.payload()


if __name__ == '__main__':
    with patch.object(smoke_mstar, 'payload', payload), patch.object(smoke_mstar.subprocess, 'run', smoke_m7322.run):
        smoke_mstar.main(quiet=True)
    print('CH-EMU 0013 FCIE OK')
