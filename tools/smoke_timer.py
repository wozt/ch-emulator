"""Poll PIU timer, verify stopped count and restart on M7322."""
import struct
from unittest.mock import patch
from tools import smoke_m7322, smoke_mstar


def payload():
    # r0 = 0x1f006040; max=0xffffffff, enable=1.
    words = [0xe3060040, 0xe3410f00, 0xe30f1fff,
             0xe1c010b8, 0xe1c010bc, 0xe3a01000, 0xe1c010b0,
             0xe3a01001, 0xe1c010b0]
    # Wait until low half nonzero; stop and compare two reads.
    words += [0xe1d021b0, 0xe3520000, 0x0afffffc,
              0xe3a01000, 0xe1c010b0, 0xe1d021b0, 0xe1d031b0,
              0xe1520003, 0x1afffffe]
    # Restart and verify high half initially zero, then stop.
    words += [0xe3a01001, 0xe1c010b0, 0xe1d021b4, 0xe3520000,
              0x1afffffe, 0xe3a01000, 0xe1c010b0]
    return struct.pack('<' + 'I' * len(words), *words) + smoke_m7322.payload()


if __name__ == '__main__':
    with patch.object(smoke_mstar, 'payload', payload), patch.object(smoke_mstar.subprocess, 'run', smoke_m7322.run):
        smoke_mstar.main(quiet=True)
    print('CH-EMU 0012 TIMER OK')
