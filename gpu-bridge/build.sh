#!/bin/sh
set -eu
cd "$(dirname "$0")"
mkdir -p build/soft-include/gnu
python3 gen_gles.py
cc -O2 -Wall -Wextra -Ibuild -o build/ch-gpu-host host_server.c -lEGL -lGLESv2 -lpthread
# The stock rootfs uses the ARM soft-float PCS. The installed cross libc is
# hard-float only, so compile the shim itself as soft-float with clang and
# merely link against the hard-float libc for integer/pointer-only POSIX APIs.
cp /usr/arm-linux-gnueabihf/include/gnu/stubs-hard.h \
   build/soft-include/gnu/stubs-soft.h
clang --target=armv7-unknown-linux-gnueabihf -march=armv7-a \
    -mfloat-abi=soft -fPIC -O2 -Wall -Wextra \
    -Ibuild/soft-include --sysroot=/usr/arm-linux-gnueabihf \
    -c guest_shim.c -o build/guest_shim.o -Ibuild
arm-linux-gnueabihf-gcc -shared -fPIC -Wl,--no-warn-mismatch \
    -o build/libMali.so build/guest_shim.o
if command -v patchelf >/dev/null 2>&1; then
    # The stock firmware uses the pre-armhf dynamic-linker SONAME.
    patchelf --replace-needed ld-linux-armhf.so.3 ld-linux.so.3 build/libMali.so
    patchelf --add-needed libpthread.so.0 build/libMali.so
fi
python3 - <<'PY'
from pathlib import Path
p = Path('build/libMali.so')
data = bytearray(p.read_bytes())
flags = int.from_bytes(data[36:40], 'little')
flags &= ~0x400  # EF_ARM_ABI_FLOAT_HARD: code uses the soft-float PCS.
data[36:40] = flags.to_bytes(4, 'little')
p.write_bytes(data)
PY
ln -sf libMali.so build/libEGL.so
printf 'built gpu-bridge/build/ch-gpu-host and gpu-bridge/build/libMali.so\n'
