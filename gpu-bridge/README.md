# CHiQ GPU bridge

This directory contains the userspace GPU bridge for the emulator. It does
not reverse-engineer or execute the Mali Utgard command stream. A soft-float
ARM guest shim exposes the EGL/GLES ABI that stock applications expect from
`/mslib/libMali.so`, then forwards those calls to a host process over the QEMU
user-network host address (`10.0.2.2` by default).

The host backend executes real rendering with Mesa EGL/GLES. The wire protocol
is independent of that choice: another host renderer can replace Mesa later
without changing the guest ABI.

The detailed architecture, compatibility inventory, limitations and test plan
are maintained in [../docs/gpu-bridge.md](../docs/gpu-bridge.md). The separate
Mali-470 register facade is documented in
[../docs/mali470-emulation.md](../docs/mali470-emulation.md).

## Build

```sh
gpu-bridge/build.sh
```

Outputs are local-only files under `gpu-bridge/build/`:

- `ch-gpu-host`: host rendering server, default TCP port 18347;
- `libMali.so`/`libEGL.so`: ARM soft-float guest shim.

## Host-side tests and benchmark

The main integration tests run without a television and without X11 by using
Mesa's surfaceless platform:

```sh
python3 -m unittest tests.test_gpu_bridge -v
```

They cover protocol framing, EGL initialization, context recreation, malformed
payload rejection, shader compilation/linking, VBO triangle rendering, alpha
blending, scissor clipping and tightly packed texture upload.

A small readback-path benchmark is also provided:

```sh
python3 gpu-bridge/bench_host.py --frames 300 --width 512 --height 512
```

Final paired measurements on the Debian 13/RX 6600 development machine are
recorded in `docs/gpu-bridge.md`. They show overlapping distributions rather
than a statistically reliable end-to-end improvement; the defensible result is
the structural removal of copies and large per-frame allocations.

It measures the synchronous host readback/transfer path. It is not a GPU
benchmark and does not measure the final DirectFB copy inside the emulator.

## Injection into a running emulator

Use the delayed helper:

```sh
gpu-bridge/inject-late.sh /tmp/ch-gfx-debug/uart.log
```

The helper waits for `Join success(SrafBrowserEngine)` by default, uploads the
shim through SSH, bind-mounts it over `/mslib/libMali.so`, verifies that the
bind is visible, and refuses to inject a second time unless requested. Useful
environment variables are:

- `CH_SSH_PORT` (default `2322`) and `CH_SSH_KEY`;
- `CHGP_TARGET_PATTERN` — alternate readiness pattern;
- `CHGP_WAIT_TIMEOUT` — readiness timeout in seconds;
- `CHGP_FORCE_REINJECT=1` — replace an existing active shim;
- `CHGP_CHECK_ONLY=1` — report whether the shim is active without changing it.

The bind mount is runtime-only and does not modify the read-only MSLIB
partition or the backing eMMC image. Applications already running must be
restarted before they see the replacement library. Injection timing matters:
injecting too early can affect system graphics processes that initialize EGL
before the browser.

## Runtime diagnostics

Host server:

- `CHGP_HOST_VERBOSE=1` — verbose first-use/EGL diagnostics;
- `CHGP_HOST_STATS=1` — periodic operation and readback statistics.

Guest shim:

- `CHGP_SHIM_VERBOSE=1` or `CHGP_DEBUG=1` — verbose per-call diagnostics;
- `CHGP_SHIM_STATS=1` — presentation timing every 60 frames;
- `CHGP_NO_DIRECT_PRESENT=1` — disable DirectFB presentation for A/B tests;
- `CHGP_HOST` / `CHGP_PORT` — override the backend address.

The shim also appends coarse progress milestones to `/tmp/ch-gpu-shim.status`
inside the guest: backend connection, EGL initialization, context creation,
surface creation, first swap and first successful DirectFB presentation.
`CHGP_CHECK_ONLY=1 ./gpu-bridge/inject-late.sh` prints that file when it is
available. This is a diagnostic journal, not proof that every later frame is
correct.

## Browser milestone

A clean validation boot with delayed injection and an APM-launched browser
previously reached the visible Chromium error page (`404 / Page not found`)
with real host-rendered GLES work: shader compilation/linking, texture and
buffer uploads, draw batches and swaps. The milestone demonstrated the bridge
concept and DirectFB presentation path. It does not mean that all Chromium
command-buffer features are implemented or that Mali hardware rendering is
emulated.

## Presentation model

The stock native EGL window handle is a DirectFB 1.4 `IDirectFBSurface`. At
`eglSwapBuffers`, the shim performs host `glReadPixels` in BGRA little-endian
order, copies rows into the locked DirectFB back buffer, unlocks it and flips
it. Large temporary allocations and staging copies have been reduced, but the
path remains synchronous and expensive: one full-frame network readback plus
an emulated-CPU copy. It is a correctness/validation path, not a performance
target.

## Current limitations

- No zero-copy dma-buf/EGLImage presentation path exists.
- Host GL work is serialized through one global mutex.
- Chromium mailbox/command-buffer texture behaviour is incomplete.
- Client-memory vertex arrays without VBOs are not fully supported.
- Host objects can leak if a guest connection dies without destroying them.
- The bridge is not a Mali-470 implementation; see
  `docs/mali470-emulation.md` for the separate register facade.
