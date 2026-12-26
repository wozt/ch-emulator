/*
 * Integrated GPU bridge host server for the ch-emulator machine.
 *
 * The in-guest libMali shim speaks the gpu-bridge wire protocol over TCP
 * to 10.0.2.2 (slirp host).  Historically a separate ch-gpu-host process
 * terminated those connections; when it died or never started, every
 * EGL client in the guest (Chromium SOURCE menu, test patterns, the PIP
 * renderer) broke silently while the machine kept running.  Embedding
 * the server inside the QEMU process ties its lifecycle to the machine:
 * a booted television always has its rendering backend.
 *
 * The server core (gpu-bridge/host_server.c, copied into the tree as
 * ch_gpuhost_server.c by tools/build.py) uses host Mesa EGL/GLES in
 * surfaceless mode and spawns one plain pthread per client.  GL objects
 * stay on their own worker threads, so the QEMU main loop and SDL/GTK
 * display are never touched by GL calls.
 */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "ch_emulator.h"

extern int ch_gpu_host_start(uint16_t port);

#define CH_GPUHOST_DEFAULT_PORT 18347

void ch_gpuhost_init(void)
{
    const char *toggle = getenv("CH_GPU_BRIDGE");
    const char *port_env = getenv("CH_GPU_BRIDGE_PORT");
    long port = port_env ? strtol(port_env, NULL, 0) : CH_GPUHOST_DEFAULT_PORT;

    if (toggle && !strcmp(toggle, "0")) {
        info_report("GPU bridge: integrated host server disabled by CH_GPU_BRIDGE=0");
        return;
    }
    if (port <= 0 || port > 65535) {
        warn_report("GPU bridge: invalid CH_GPU_BRIDGE_PORT '%s', using %u",
                    port_env, CH_GPUHOST_DEFAULT_PORT);
        port = CH_GPUHOST_DEFAULT_PORT;
    }
    if (ch_gpu_host_start((uint16_t)port) == 0) {
        info_report("GPU bridge: integrated host server listening on port %ld",
                    port);
    } else {
        /* Not fatal: a manually managed external server may own the port,
         * or the user runs without GPU rendering on purpose. */
        warn_report("GPU bridge: cannot listen on port %ld (already served?); "
                    "guest EGL will fail unless an external server exists",
                    port);
    }
}
