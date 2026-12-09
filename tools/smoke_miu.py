"""Exercise two MIU flush cycles using the stock firmware's 16-bit protocol."""
import struct
from unittest.mock import patch
from tools import smoke_m7322, smoke_mstar


def payload():
    # r0 = 0x1f203100; FIRE +0x14, DONE +0x40.
    words = [0xe3030100, 0xe3410f20]
    for _ in range(2):
        words += [0xe3a01000, 0xe1c011b4, 0xe1d024b0,
                  0xe3120a01, 0x1afffffe,
                  0xe3a01001, 0xe1c011b4, 0xe1d024b0,
                  0xe3120a01, 0x0afffffe,
                  0xe3a01000, 0xe1c011b4, 0xe1d024b0,
                  0xe3120a01, 0x1afffffe]
    return struct.pack('<' + 'I' * len(words), *words) + smoke_m7322.payload()


if __name__ == '__main__':
    with patch.object(smoke_mstar, 'payload', payload), patch.object(smoke_mstar.subprocess, 'run', smoke_m7322.run):
        smoke_mstar.main(quiet=True)
    print('CH-EMU 0010 MIU OK')
