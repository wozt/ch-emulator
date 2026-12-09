"""Check XIU reset value, mixed-width accesses and RIU independence."""
import struct
from unittest.mock import patch
from tools import smoke_m7322, smoke_mstar


def payload():
    # r0 = XIU + 0x3500, r3 = RIU + 0x3500.
    words = [0xe3030500, 0xe3410f60, 0xe3033500, 0xe3413f00,
             0xe1d020b0, 0xe3520000, 0x1afffffe,
             0xe3011234, 0xe1c010b0, 0xe1d020b0, 0xe1520001, 0x1afffffe,
             0xe5d02001, 0xe3520012, 0x1afffffe,
             0xe3451678, 0xe5801000, 0xe5902000, 0xe1520001, 0x1afffffe,
             0xe5932000, 0xe3520000, 0x1afffffe]
    return struct.pack('<' + 'I' * len(words), *words) + smoke_m7322.payload()


if __name__ == '__main__':
    with patch.object(smoke_mstar, 'payload', payload), patch.object(smoke_mstar.subprocess, 'run', smoke_m7322.run):
        smoke_mstar.main(quiet=True)
    print('CH-EMU 0011 XIU OK')
