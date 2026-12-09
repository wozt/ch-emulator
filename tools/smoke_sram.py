"""Check experimental SRAM read/write at base and FCIE offset."""
import struct
from unittest.mock import patch
from tools import smoke_m7322, smoke_mstar


def payload():
    # r0 = SRAM base; r3 = SRAM + 0x2c00.
    words = [0xe3000000, 0xe3410fc0, 0xe3023c00, 0xe3413fc0,
             0xe3011234, 0xe3451678, 0xe5801000, 0xe5902000,
             0xe1520001, 0x1afffffe, 0xe5831000, 0xe5932000,
             0xe1520001, 0x1afffffe]
    return struct.pack('<' + 'I' * len(words), *words) + smoke_m7322.payload()


if __name__ == '__main__':
    with patch.object(smoke_mstar, 'payload', payload), patch.object(smoke_mstar.subprocess, 'run', smoke_m7322.run):
        smoke_mstar.main(quiet=True)
    print('CH-EMU 0029 SRAM OK')
