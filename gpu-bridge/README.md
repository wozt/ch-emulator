# CHiQ GPU bridge prototype

This directory contains the userspace GPU bridge for the emulator.  It
intentionally does not try to reverse-engineer the Mali Utgard command stream.
Instead, a soft-float ARM guest shim exposes the EGL/GLES ABI that stock
applications expect from `/mslib/libMali.so`, then forwards those calls to a
host process over the QEMU user-network host address (`10.0.2.2`).

The current host backend executes the calls with Mesa EGL/GLES.  The wire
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
partition or the backing eMMC image.  Applications already running must be
restarted before they see the replacement library.

For browser validation prefer the delayed helper:

```sh
gpu-bridge/inject-late.sh /tmp/ch-gfx-debug/uart.log
```

It waits for `Join success(SrafBrowserEngine)` before bind-mounting the shim.
This avoids early system EGL users while still preceding the Chromium GPU
process.  The helper is required because Chromium dlopens the absolute path
`/mslib/libEGL.so` (a symlink to `libMali.so`), so `LD_LIBRARY_PATH` cannot
scope the override to the browser.  A clean validation boot using this helper
showed no `graphics_system` abort and reached the visible 404 page with 20
swaps, 401 `glDrawElements` calls and 73.7 MiB of frame readback.

## Browser milestone

The bridge now covers the EGL/GLES2 entry points needed by the stock Chromium
47 based Sraf browser: contexts, window/pbuffer surfaces, shaders, programs,
buffers, textures, vertex state, draw calls, common queries and the EGL sync
and image symbols enumerated at startup.

A clean boot with early shim injection and an APM-launched browser reached the
visible rendering milestone.  Launching `Sraf OpenBrowser` through the stock
application manager started `Sraf_Monitor Openinet`, loaded `sraf://web/`,
created a renderer process, and displayed Chromium's network error page
(`404 / Page not found`, caused by the emulator having no access to that
external service).  The page was animated; two framebuffer captures differed
by more than 500k pixels.

The host backend confirms that this was real GPU-side rendering rather than a
DirectFB placeholder.  During page rendering it received shader compilation
and linking, texture uploads, buffer uploads, `glDrawElements` batches and
`eglSwapBuffers` calls.  With the experimental direct-present path disabled,
the same browser remained blank and the only `glReadPixels` call was a 1x2
capability probe, showing that Chromium does not provide its own framebuffer
readback presentation path on this platform.

## Presentation model

The stock native EGL window handle is a DirectFB 1.4 `IDirectFBSurface`.
The interface layout is the DirectFB 1.4 object layout:

- slot 6: `GetSize`
- slot 8: `GetPixelFormat`
- slot 13: `Lock`
- slot 15: `Unlock`
- slot 16: `Flip`

At `eglSwapBuffers`, the shim currently performs a host `glReadPixels`, copies
the rows into the locked DirectFB back buffer in BGRA little-endian order, then
unlocks and flips the surface.  This is intentionally simple and correct for
validation, but it is expensive: one full-frame network readback plus an
emulated-CPU copy.  It is a presentation milestone, not a performance target.
`CHGP_NO_DIRECT_PRESENT=1` disables this path for A/B debugging.

## Current limitations

- The bind mount affects every process using `/mslib/libMali.so`.  Injection
  timing still matters because some system graphics processes may initialize
  EGL very early; injecting too early can make them abort before the browser
  test starts.
- The presentation path is synchronous and slow, especially at 1280x720 or
  1920x1080 on a TCG emulator.
- Chromium's mailbox/CHROMIUM texture extension path is only partially
  covered; command-buffer warnings remain.
- The host backend still serializes all GL work through one global lock and
  does not implement zero-copy dma-buf/EGLImage presentation.
