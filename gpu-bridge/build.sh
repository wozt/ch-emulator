#!/bin/sh
set -eu
cd "$(dirname "$0")"
mkdir -p build/soft-include/gnu
python3 gen_gles.py
cc -O2 -Wall -Wextra -Ibuild -o build/ch-gpu-host host_server.c host_main.c -lEGL -lGLESv2 -lpthread
# The stock rootfs uses the ARM soft-float PCS. The installed cross libc is
# hard-float only, so compile the shim itself as soft-float with clang and
# merely link against the hard-float libc for integer/pointer-only POSIX APIs.
cp /usr/arm-linux-gnueabihf/include/gnu/stubs-hard.h \
   build/soft-include/gnu/stubs-soft.h
clang --target=armv7-unknown-linux-gnueabihf -march=armv7-a \
    -mfloat-abi=soft -fPIC -O2 -Wall -Wextra \
    -Ibuild/soft-include --sysroot=/usr/arm-linux-gnueabihf \
    -c guest_shim.c -o build/guest_shim.o -Ibuild
# Link pthread symbols against the real guest libpthread 2.18 (soft-float,
# SONAME libpthread.so.0): otherwise the references bind to the host libc.so.6
# verneed and the guest loader fails to resolve them (guest glibc 2.18 keeps
# pthread_create/pthread_once/... in libpthread, not libc).
arm-linux-gnueabihf-gcc -shared -fPIC -Wl,--no-warn-mismatch \
    -o build/libMali.so build/guest_shim.o \
    -Ltvlib-link -Wl,--no-as-needed -lpthread -Wl,--as-needed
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
# The stock rootfs has glibc 2.18: fail the build if any symbol reference
# requires a newer glibc, because the guest loader would reject the library.
if command -v arm-linux-gnueabihf-readelf >/dev/null 2>&1; then
    modern=$(arm-linux-gnueabihf-readelf -W --dyn-syms build/libMali.so |         grep -oE 'GLIBC_2\.[0-9]+' | sort -uV | awk -F. '$2 > 18' | head -3)
    if [ -n "$modern" ]; then
        echo "error: libMali.so references glibc versions newer than 2.18: $modern" >&2
        exit 1
    fi
fi
ln -sf libMali.so build/libEGL.so
# Native-test build of the same guest shim, used by integration tests with ctypes.
cc -fPIC -O2 -Wall -Wextra -Ibuild -shared guest_shim.c \
    -o build/libMali-hosttest.so -lpthread
printf 'built gpu-bridge/build/ch-gpu-host and gpu-bridge/build/libMali.so\n'
