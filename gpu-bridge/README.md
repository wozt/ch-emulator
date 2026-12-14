# CHiQ GPU bridge prototype

This directory contains the first userspace GPU bridge for the emulator.
It intentionally does not try to reverse-engineer the Mali Utgard command
stream. Instead, a soft-float ARM guest shim exposes the EGL/GLES ABI that
stock applications expect from `/mslib/libMali.so`, then forwards those calls
to a host process over the QEMU user-network host address (`10.0.2.2`).

The current host backend executes the calls with Mesa EGL/GLES. The wire
protocol is independent of that choice: a Vulkan/Zink backend can replace the
host renderer later without changing the guest ABI.

## Build

```sh
gpu-bridge/build.sh
```

Outputs are local-only files under `gpu-bridge/build/`:

- `ch-gpu-host`: host rendering server, default TCP port 18347;
- `libMali.so`/`libEGL.so`: ARM soft-float guest shim.

## Manual validation in a running emulator

```sh
gpu-bridge/build/ch-gpu-host 18347 &
cat gpu-bridge/build/libMali.so |
  ssh -i ~/.ssh/tv_chiq_key -p 2322 root@127.0.0.1 \
    'cat >/tmp/libMali.so; chmod 755 /tmp/libMali.so; mount --bind /tmp/libMali.so /mslib/libMali.so'
```

The bind mount is runtime-only and does not modify the read-only MSLIB
partition or the backing eMMC image. Applications already running must be
restarted before they see the replacement library.

The proof-of-concept currently implements enough EGL/GLES for displayless
initialization, a pbuffer context, GL string queries, `glClearColor`,
`glClear`, and `glFinish`. It has been validated with the stock firmware:

```text
egl version=1.5
gl renderer=AMD Radeon RX 6600 (radeonsi, ...)
gl version=OpenGL ES 3.2 Mesa ...
glClear+glFinish ok
```

The next milestone is browser coverage: the remaining EGL surface functions,
GLES2 shader/program/buffer/texture/vertex/draw calls, `eglGetProcAddress`,
and a presentation path that copies host-rendered frames into the DirectFB
surface used by Cobalt.
