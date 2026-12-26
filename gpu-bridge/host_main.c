/* Standalone entry point for the GPU bridge host rendering server.
 * The server core lives in host_server.c and is also embedded into the
 * ch-emulator QEMU machine; this binary remains for manual testing and
 * for the integration test suite. */
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "protocol.h"

extern int ch_gpu_host_start(uint16_t port);

int main(int argc, char **argv)
{
    int port = argc > 1 ? atoi(argv[1]) : CHGP_DEFAULT_PORT;
    signal(SIGPIPE, SIG_IGN);
    if (ch_gpu_host_start((uint16_t)port) < 0)
        return 1;
    fprintf(stderr, "ch-gpu-host: listening on port %d\n", port);
    for (;;)
        pause();
}
