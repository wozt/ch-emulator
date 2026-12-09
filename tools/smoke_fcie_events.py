"""Check guest acknowledgement cannot create FCIE events."""
import struct
from unittest.mock import patch
from tools import smoke_m7322, smoke_mstar


def payload():
    # r0 = 0x1f222600; event register starts clear.
    words = [0xe3020600, 0xe3410f22]
    for value in (0x37, 0, 0xff, 2):
        words += [0xe3a01000 | value, 0xe1c010b0, 0xe1d020b0,
                  0xe3520000, 0x1afffffe]
    # Interrupt enable is ordinary storage, not W1C.
    words += [0xe3a01037, 0xe1c010b4, 0xe1d020b4,
              0xe3520037, 0x1afffffe, 0xe1d020b0,
              0xe3520000, 0x1afffffe]
    return struct.pack('<' + 'I' * len(words), *words) + smoke_m7322.payload()


if __name__ == '__main__':
    with patch.object(smoke_mstar, 'payload', payload), patch.object(smoke_mstar.subprocess, 'run', smoke_m7322.run):
        smoke_mstar.main(quiet=True)
    print('CH-EMU 0014 FCIE EVENTS OK')
