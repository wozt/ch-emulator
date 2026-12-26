#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#if defined(__arm__)
__asm__(".symver fcntl,fcntl@GLIBC_2.4");
/* The cross toolchain glibc is 2.34+, where thread creation entry points
   resolve to GLIBC_2.34 symbols in libc.so.6. The stock rootfs has glibc
   2.18, so bind them to the original libpthread versions exactly like the
   fcntl reference above. */
__asm__(".symver pthread_create,pthread_create@GLIBC_2.4");
__asm__(".symver pthread_detach,pthread_detach@GLIBC_2.4");
__asm__(".symver pthread_once,pthread_once@GLIBC_2.4");
#endif

#include "protocol.h"
#include "generated_ops.h"

typedef unsigned int GLenum;
typedef unsigned char GLboolean;
typedef unsigned int GLbitfield;
typedef signed char GLbyte;
typedef short GLshort;
typedef int GLint;
typedef int GLsizei;
typedef unsigned int GLuint;
typedef float GLfloat;
typedef float GLclampf;
typedef int GLintptr;
typedef int GLsizeiptr;

#define EGL_SUCCESS 0x3000
#define EGL_NOT_INITIALIZED 0x3001
#define EGL_BAD_ACCESS 0x3002
#define EGL_BAD_ALLOC 0x3003
#define EGL_BAD_DISPLAY 0x3008
#define EGL_BAD_PARAMETER 0x300C

typedef int EGLint;
typedef unsigned int EGLenum;
typedef void *EGLDisplay;
typedef void *EGLConfig;
typedef void *EGLContext;
typedef void *EGLSurface;
typedef void *EGLNativeDisplayType;
typedef void *EGLNativeWindowType;
typedef unsigned int EGLBoolean;
typedef unsigned int GLbitfield;
typedef unsigned int GLenum;
typedef float GLfloat;
typedef unsigned char GLubyte;

static pthread_mutex_t rpc_lock = PTHREAD_MUTEX_INITIALIZER;
static __thread int rpc_fd = -1;
static __thread uint32_t rpc_sequence;
static __thread uint32_t thread_egl_error = EGL_SUCCESS;
static int debug_enabled = -1;

/* The shim is loaded into browser processes whose environment cannot be
   controlled externally. As an operational escape hatch, optional KEY=VALUE
   lines in /tmp/ch-gpu-shim.env are applied once at library use, before any
   CHGP_* variable is consulted. */
static void shim_envfile_load(void)
{
    FILE *f = fopen("/tmp/ch-gpu-shim.env", "r");
    char line[256];
    if (!f) return;
    while (fgets(line, sizeof(line), f)) {
        char *eq = strchr(line, '=');
        char *nl;
        if (!eq) continue;
        nl = strchr(eq, '\n');
        if (nl) *nl = 0;
        *eq = 0;
        if (line[0] && eq[1] && !getenv(line)) setenv(line, eq + 1, 0);
    }
    fclose(f);
}

static void shim_envfile_init(void)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, shim_envfile_load);
}

__attribute__((constructor)) static void shim_constructor(void)
{
    shim_envfile_init();
}

static int shim_verbose(void)
{
    shim_envfile_init();
    if (debug_enabled < 0)
    if (debug_enabled < 0)
        debug_enabled = (getenv("CHGP_SHIM_VERBOSE") || getenv("CHGP_DEBUG")) ? 1 : 0;
    return debug_enabled;
}

static int shim_stats_enabled(void)
{
    static int enabled = -1;
    if (enabled < 0) enabled = getenv("CHGP_SHIM_STATS") ? 1 : 0;
    return enabled;
}

static uint64_t monotonic_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void shim_status_event(const char *fmt, ...)
{
    FILE *f = fopen("/tmp/ch-gpu-shim.status", "a");
    va_list ap;
    if (!f) return;
    fprintf(f, "pid=%d ", getpid());
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

static int write_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = buf;
    while (len) {
        ssize_t n = send(fd, p, len, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (!n) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int read_all(int fd, void *buf, size_t len)
{
    uint8_t *p = buf;
    while (len) {
        ssize_t n = recv(fd, p, len, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (!n) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int parse_port(const char *s)
{
    int v = 0;
    if (!s) return 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + *s++ - '0';
    }
    return v;
}

static int handshake_backend(int fd)
{
    struct chgp_header hdr = {
        .magic = CHGP_MAGIC,
        .opcode = CHGP_OP_PING,
        .length = 0,
        .sequence = 0,
    };
    struct chgp_header rsp;
    uint8_t payload[4];
    uint32_t version;

    if (write_all(fd, &hdr, sizeof(hdr)) < 0 ||
        read_all(fd, &rsp, sizeof(rsp)) < 0 ||
        rsp.magic != CHGP_MAGIC || rsp.opcode != CHGP_OP_PING ||
        rsp.sequence != 0 || rsp.length != sizeof(payload) ||
        read_all(fd, payload, sizeof(payload)) < 0) {
        return -1;
    }
    memcpy(&version, payload, sizeof(version));
    if (version != CHGP_VERSION) {
        fprintf(stderr, "ch-gpu-shim: backend protocol version %u, expected %u\n",
                version, CHGP_VERSION);
        return -1;
    }
    return 0;
}

static int connect_backend_once(const char *host, int port)
{
    struct sockaddr_in addr;
    struct pollfd pfd;
    int fd, flags, error = 0, connect_pending = 0;
    socklen_t error_len = sizeof(error);
    int one = 1;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = inet_addr(host);

    flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        if (errno != EINPROGRESS) {
            close(fd);
            return -1;
        }
        connect_pending = 1;
    }
    if (connect_pending) {
        memset(&pfd, 0, sizeof(pfd));
        pfd.fd = fd;
        pfd.events = POLLOUT;
        if (poll(&pfd, 1, 750) != 1 ||
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &error_len) < 0 ||
            error) {
            close(fd);
            return -1;
        }
    }
    if (flags >= 0) fcntl(fd, F_SETFL, flags);
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    if (handshake_backend(fd) < 0) {
        close(fd);
        return -1;
    }
    shim_status_event("backend connected host=%s port=%d", host, port);
    return fd;
}

static unsigned connect_timeout_ms(void)
{
    const char *text = getenv("CHGP_CONNECT_TIMEOUT_MS");
    unsigned value = 0;
    if (text) {
        while (*text >= '0' && *text <= '9')
            value = value * 10 + (unsigned)(*text++ - '0');
    }
    return value ? value : 20000;
}

static int connect_backend(void)
{
    const char *host = getenv("CHGP_HOST");
    const char *port_text = getenv("CHGP_PORT");
    int port = parse_port(port_text);
    uint64_t deadline = monotonic_ns() + (uint64_t)connect_timeout_ms() * 1000000ull;
    int fd;
    if (!port) port = CHGP_DEFAULT_PORT;
    if (!host || !*host) host = "10.0.2.2";

    for (;;) {
        fd = connect_backend_once(host, port);
        if (fd >= 0) return fd;
        if (monotonic_ns() >= deadline) return -1;
        usleep(100000);
    }
}

static int rpc_call_mode(uint32_t opcode, const uint8_t *payload, uint32_t len,
                         uint8_t **out, uint32_t *out_len, int wait_reply)
{
    struct chgp_header hdr;
    struct chgp_header rsp;
    uint8_t *buf;
    int rc = -1;

    pthread_mutex_lock(&rpc_lock);
    if (rpc_fd < 0) rpc_fd = connect_backend();
    if (rpc_fd < 0) {
        static unsigned connect_failures;
        if (!(connect_failures++ & 0x3f))
            fprintf(stderr, "ch-gpu-shim: connect failed (%u suppressed)\n",
                    connect_failures - 1);
        goto done;
    }
    rpc_sequence = (rpc_sequence + 1) & 0x7fffffffu;
    if (!rpc_sequence) rpc_sequence = 1;
    hdr.magic = CHGP_MAGIC;
    hdr.opcode = opcode;
    hdr.length = len;
    hdr.sequence = rpc_sequence;
    if (!wait_reply) hdr.sequence |= CHGP_SEQUENCE_NO_REPLY;
    if (write_all(rpc_fd, &hdr, sizeof(hdr)) < 0 ||
        (len && write_all(rpc_fd, payload, len) < 0)) {
        close(rpc_fd);
        rpc_fd = -1;
        goto done;
    }
    if (!wait_reply) {
        *out = NULL;
        *out_len = 0;
        rc = 0;
        goto done;
    }
    if (read_all(rpc_fd, &rsp, sizeof(rsp)) < 0 ||
        rsp.magic != CHGP_MAGIC || rsp.opcode != opcode ||
        rsp.sequence != hdr.sequence || rsp.length > CHGP_MAX_PAYLOAD) {
        close(rpc_fd);
        rpc_fd = -1;
        goto done;
    }
    buf = malloc(rsp.length ? rsp.length : 1);
    if (!buf) goto done;
    if (read_all(rpc_fd, buf, rsp.length) < 0) {
        free(buf);
        close(rpc_fd);
        rpc_fd = -1;
        goto done;
    }
    *out = buf;
    *out_len = rsp.length;
    rc = 0;
done:
    pthread_mutex_unlock(&rpc_lock);
    return rc;
}

static int rpc_call(uint32_t opcode, const uint8_t *payload, uint32_t len,
                    uint8_t **out, uint32_t *out_len)
{
    return rpc_call_mode(opcode, payload, len, out, out_len, 1);
}

static int rpc_call_noreply(uint32_t opcode, const uint8_t *payload, uint32_t len)
{
    uint8_t *rsp = NULL;
    uint32_t rsp_len = 0;
    return rpc_call_mode(opcode, payload, len, &rsp, &rsp_len, 0);
}

static void egl_error_from(const uint8_t **p)
{
    thread_egl_error = chgp_get32(p);
}

static void append_attrib_list(uint8_t **out, const EGLint *attrs)
{
    uint32_t pairs = 0;
    if (attrs) {
        while (attrs[pairs * 2] != 0x3038 && pairs < 31) pairs++;
    }
    chgp_put32(out, pairs);
    for (uint32_t i = 0; i < pairs * 2; i++) {
        chgp_put32(out, (uint32_t)attrs[i]);
    }
}

static void debug(const char *name)
{
    if (shim_verbose()) fprintf(stderr, "ch-gpu-shim: %s\n", name);
}

extern void glReadPixels(GLint x, GLint y, GLsizei width, GLsizei height,
                         GLenum format, GLenum type, void *pixels);

#define DSPF_RGB32_VALUE 0x00400c03u
#define DSPF_ARGB_VALUE  0x00418c04u

#define PRESENT_SLOTS_PER_SURFACE 3

struct present_slot {
    uint8_t *data;
    uint32_t capacity;
    int state; /* 0 free, 1 filling, 2 queued, 3 copying */
};

struct guest_window_surface {
    void *native;
    uint32_t width;
    uint32_t height;
    uint32_t format;
    uint8_t *pixels;
    uint32_t pixel_bytes;
    struct present_slot slots[PRESENT_SLOTS_PER_SURFACE];
};

static struct guest_window_surface window_surfaces[4096];

typedef int (*dfb_get_size_fn)(void *thiz, int *width, int *height);
typedef int (*dfb_get_format_fn)(void *thiz, uint32_t *format);
typedef int (*dfb_lock_fn)(void *thiz, uint32_t flags, void **ptr, int *pitch);
typedef int (*dfb_unlock_fn)(void *thiz);
typedef int (*dfb_flip_fn)(void *thiz, const void *region, uint32_t flags);

static int dfb_surface_get_size(void *surface, uint32_t *width, uint32_t *height)
{
    void **slots = (void **)surface;
    int w = 0, h = 0;
    dfb_get_size_fn fn;
    if (!surface) return -1;
    fn = (dfb_get_size_fn)slots[6];
    if (!fn || fn(surface, &w, &h)) return -1;
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096) return -1;
    *width = (uint32_t)w;
    *height = (uint32_t)h;
    return 0;
}

static uint32_t dfb_surface_get_format(void *surface)
{
    void **slots = (void **)surface;
    uint32_t format = 0;
    dfb_get_format_fn fn;
    if (!surface) return 0;
    fn = (dfb_get_format_fn)slots[8];
    if (!fn || fn(surface, &format)) return 0;
    return format;
}

static uint64_t present_frame_count;
static uint64_t rpc_total_ns;
static uint64_t copy_total_ns;
static uint64_t copied_bytes_total;

/* Copy one BGRA frame into the native DirectFB surface with vertical flip,
   then unlock and flip the surface. Callable from any thread; the DirectFB
   method table is thread-safe in the stock userspace. */
static void dfb_copy_and_flip(void *native, const uint8_t *pixels,
                              uint32_t width, uint32_t height)
{
    void **slots = (void **)native;
    dfb_lock_fn lock_fn = (dfb_lock_fn)slots[13];
    dfb_unlock_fn unlock_fn = (dfb_unlock_fn)slots[15];
    dfb_flip_fn flip_fn = (dfb_flip_fn)slots[16];
    uint8_t *dst = NULL;
    int pitch = 0;
    int rc;
    uint64_t c0 = 0;
    if (!lock_fn || !unlock_fn || !flip_fn) return;
    if (shim_stats_enabled()) c0 = monotonic_ns();
    rc = lock_fn(native, 2, (void **)&dst, &pitch); /* DSLF_WRITE */
    {
        static unsigned lock_log_count;
        if (lock_log_count < 8) {
            lock_log_count++;
            fprintf(stderr, "ch-gpu-shim: dfb lock rc=%d dst=%p pitch=%d %ux%u native=%p\n",
                    rc, dst, pitch, width, height, native);
        }
    }
    if (rc || !dst || pitch < (int)(width * 4u)) return;
    for (uint32_t y = 0; y < height; y++) {
        const uint8_t *src = pixels + (height - 1u - y) * width * 4u;
        uint8_t *out = dst + y * (uint32_t)pitch;
        memcpy(out, src, width * 4u);
    }
    {
        static unsigned present_log_count;
        if (present_log_count < 4) {
            uint32_t nonzero_rgb = 0, nonzero_alpha = 0, nonzero_any = 0;
            uint32_t max_rgb = 0, max_alpha = 0;
            for (uint32_t pi = 0; pi < width * height; pi++) {
                const uint8_t *px = pixels + pi * 4u;
                uint32_t rgb = px[0] | px[1] | px[2];
                if (rgb) nonzero_rgb++;
                if (px[3]) nonzero_alpha++;
                if (rgb || px[3]) nonzero_any++;
                if (rgb > max_rgb) max_rgb = rgb;
                if (px[3] > max_alpha) max_alpha = px[3];
            }
            present_log_count++;
            fprintf(stderr,
                    "ch-gpu-shim: present %ux%u pitch=%d first=%02x%02x%02x%02x mid=%02x%02x%02x%02x nzrgb=%u nzalpha=%u nzany=%u maxrgb=%u maxalpha=%u\n",
                    width, height, pitch,
                    pixels[0], pixels[1], pixels[2], pixels[3],
                    pixels[(height / 2) * width * 4u + (width / 2) * 4u],
                    pixels[(height / 2) * width * 4u + (width / 2) * 4u + 1u],
                    pixels[(height / 2) * width * 4u + (width / 2) * 4u + 2u],
                    pixels[(height / 2) * width * 4u + (width / 2) * 4u + 3u],
                    nonzero_rgb, nonzero_alpha, nonzero_any, max_rgb, max_alpha);
        }
    }
    unlock_fn(native);
    flip_fn(native, NULL, 0);
    {
        static int present_logged;
        if (!present_logged) {
            present_logged = 1;
            shim_status_event("first DirectFB present %ux%u", width, height);
        }
    }
    if (shim_stats_enabled()) {
        copy_total_ns += monotonic_ns() - c0;
        copied_bytes_total += (uint64_t)width * height * 4u;
    }
}

/* Asynchronous presentation worker. glReadPixels must stay on the swapping
   thread because it is ordered against subsequent GL commands on the same
   wire connection, but the DirectFB lock/copy/unlock/flip sequence is pure
   CPU work on the emulated guest and can run on a sibling vCPU. A bounded
   queue with frame-drop accounting prevents unbounded latency buildup. */

#define PRESENT_QUEUE_SIZE 16

struct present_job {
    uint32_t surface_id;
    int slot;
    void *native;
    uint32_t width;
    uint32_t height;
};

static pthread_mutex_t present_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t present_cond = PTHREAD_COND_INITIALIZER;
static struct present_job present_queue[PRESENT_QUEUE_SIZE];
static unsigned present_q_head, present_q_count;
static int present_worker_started;
static uint64_t present_dropped;

static void *present_worker_main(void *arg)
{
    (void)arg;
    for (;;) {
        struct present_job job;
        struct guest_window_surface *window;
        uint8_t *data;
        pthread_mutex_lock(&present_lock);
        while (!present_q_count)
            pthread_cond_wait(&present_cond, &present_lock);
        job = present_queue[present_q_head];
        present_q_head = (present_q_head + 1) % PRESENT_QUEUE_SIZE;
        present_q_count--;
        window = &window_surfaces[job.surface_id];
        if (window->slots[job.slot].state != 2) {
            /* The surface was destroyed while this frame was queued. */
            pthread_mutex_unlock(&present_lock);
            continue;
        }
        window->slots[job.slot].state = 3;
        data = window->slots[job.slot].data;
        pthread_mutex_unlock(&present_lock);

        dfb_copy_and_flip(job.native, data, job.width, job.height);

        pthread_mutex_lock(&present_lock);
        window->slots[job.slot].state = 0;
        present_frame_count++;
        pthread_cond_broadcast(&present_cond);
        pthread_mutex_unlock(&present_lock);
    }
    return NULL;
}

static void present_start_worker_locked(void)
{
    pthread_t thread;
    if (present_worker_started) return;
    if (!pthread_create(&thread, NULL, present_worker_main, NULL)) {
        pthread_detach(thread);
        present_worker_started = 1;
    }
}

/* Drop queued frames for a surface and wait for any in-flight copy, so the
   caller may then release the pixel memory safely. */
static void present_drain_surface(uint32_t surface_id)
{
    struct guest_window_surface *window = &window_surfaces[surface_id];
    int copying;
    pthread_mutex_lock(&present_lock);
    do {
        copying = 0;
        for (int i = 0; i < PRESENT_SLOTS_PER_SURFACE; i++) {
            if (window->slots[i].state == 2) window->slots[i].state = 0;
            if (window->slots[i].state == 3) copying = 1;
        }
        if (copying)
            pthread_cond_wait(&present_cond, &present_lock);
    } while (copying);
    pthread_mutex_unlock(&present_lock);
}

static void present_to_dfb_surface(struct guest_window_surface *window, uint32_t surface_id)
{
    uint8_t *pixels = NULL;
    uint32_t width, height, bytes;
    static int async_present = -1;

    if (!window || !window->native) return;
    width = window->width;
    height = window->height;
    if (!width || !height || width > 4096 || height > 4096) return;
    bytes = width * height * 4u;
    if (!bytes || bytes > CHGP_MAX_PAYLOAD) return;
    if (async_present < 0)
        async_present = getenv("CHGP_PRESENT_SYNC") ? 0 : 1;

    if (window->format &&
        window->format != DSPF_ARGB_VALUE && window->format != DSPF_RGB32_VALUE) {
        static unsigned unsupported_format_count;
        if (!(unsupported_format_count++ & 0x3f))
            fprintf(stderr, "ch-gpu-shim: unsupported DirectFB format %x; presentation disabled\n",
                    window->format);
        return;
    }

    /* Mesa exposes GL_BGRA_EXT readback, which is exactly the little-endian
       memory layout of DirectFB DSPF_ARGB/DSPF_RGB32. Keeping this as a row
       copy avoids a per-pixel swizzle on the emulated ARM CPU. */
    uint64_t t0 = 0, t1 = 0;
    int slot = -1;
    if (async_present) {
        pthread_mutex_lock(&present_lock);
        present_start_worker_locked();
        for (int i = 0; i < PRESENT_SLOTS_PER_SURFACE; i++) {
            if (!window->slots[i].state) {
                slot = i;
                window->slots[i].state = 1;
                break;
            }
        }
        pthread_mutex_unlock(&present_lock);
        if (slot < 0) {
            pthread_mutex_lock(&present_lock);
            present_dropped++;
            if (!((present_dropped - 1) % 60))
                fprintf(stderr, "ch-gpu-shim: present frame drop total=%llu (worker busy)\n",
                        (unsigned long long)present_dropped);
            pthread_mutex_unlock(&present_lock);
            return;
        }
        if (!window->slots[slot].data || window->slots[slot].capacity < bytes) {
            free(window->slots[slot].data);
            window->slots[slot].data = malloc(bytes);
            window->slots[slot].capacity = window->slots[slot].data ? bytes : 0;
        }
        pixels = window->slots[slot].data;
        if (!pixels) {
            window->slots[slot].state = 0;
            return;
        }
    } else {
        if (!window->pixels || window->pixel_bytes < bytes) {
            free(window->pixels);
            window->pixels = malloc(bytes);
            window->pixel_bytes = window->pixels ? bytes : 0;
        }
        pixels = window->pixels;
        if (!pixels) return;
    }

    if (shim_stats_enabled()) t0 = monotonic_ns();
    glReadPixels(0, 0, (GLint)width, (GLint)height, 0x80e1, 0x1401, pixels);
    if (shim_stats_enabled()) {
        t1 = monotonic_ns();
        rpc_total_ns += t1 - t0;
    }

    if (!async_present) {
        dfb_copy_and_flip(window->native, pixels, width, height);
        present_frame_count++;
        if (shim_stats_enabled() && !(present_frame_count % 60))
            fprintf(stderr,
                    "ch-gpu-shim: present stats frames=%llu rpc-avg=%.3fms copy-avg=%.3fms mib=%.1f dropped=%llu\n",
                    (unsigned long long)present_frame_count,
                    (double)rpc_total_ns / (double)present_frame_count / 1e6,
                    (double)copy_total_ns / (double)present_frame_count / 1e6,
                    (double)copied_bytes_total / (1024.0 * 1024.0),
                    (unsigned long long)present_dropped);
        return;
    }

    pthread_mutex_lock(&present_lock);
    if (present_q_count >= PRESENT_QUEUE_SIZE) {
        window->slots[slot].state = 0;
        present_dropped++;
        pthread_mutex_unlock(&present_lock);
        return;
    }
    window->slots[slot].state = 2;
    {
        unsigned tail = (present_q_head + present_q_count) % PRESENT_QUEUE_SIZE;
        present_queue[tail].surface_id = surface_id;
        present_queue[tail].slot = slot;
        present_queue[tail].native = window->native;
        present_queue[tail].width = width;
        present_queue[tail].height = height;
        present_q_count++;
    }
    pthread_cond_signal(&present_cond);
    pthread_mutex_unlock(&present_lock);

    if (shim_stats_enabled() && !(present_frame_count % 60) && present_frame_count) {
        fprintf(stderr,
                "ch-gpu-shim: present stats frames=%llu rpc-avg=%.3fms copy-avg=%.3fms mib=%.1f dropped=%llu\n",
                (unsigned long long)present_frame_count,
                (double)rpc_total_ns / (double)present_frame_count / 1e6,
                (double)copy_total_ns / (double)present_frame_count / 1e6,
                (double)copied_bytes_total / (1024.0 * 1024.0),
                (unsigned long long)present_dropped);
    }
}

EGLint eglGetError(void)
{
    uint32_t e = thread_egl_error;
    thread_egl_error = EGL_SUCCESS;
    return (EGLint)e;
}

EGLDisplay eglGetDisplay(EGLNativeDisplayType native)
{
    uint8_t req[4], *rsp = NULL;
    uint8_t *p = req;
    const uint8_t *in;
    uint32_t len = 0, result = 0;
    (void)native;
    debug("eglGetDisplay");
    chgp_put32(&p, 0);
    if (rpc_call(CHGP_OP_EGL_GET_DISPLAY, req, 4, &rsp, &len) || len < 8) {
        thread_egl_error = EGL_BAD_ALLOC;
        return NULL;
    }
    in = rsp;
    result = chgp_get32(&in);
    egl_error_from(&in);
    free(rsp);
    return result ? (EGLDisplay)(uintptr_t)1 : NULL;
}

EGLBoolean eglInitialize(EGLDisplay display, EGLint *major, EGLint *minor)
{
    uint8_t req[4], *rsp = NULL;
    uint8_t *p = req;
    const uint8_t *in;
    uint32_t len = 0, result;
    debug("eglInitialize");
    chgp_put32(&p, (uint32_t)(uintptr_t)display);
    if (rpc_call(CHGP_OP_EGL_INITIALIZE, req, 4, &rsp, &len) || len < 16) {
        thread_egl_error = EGL_BAD_ALLOC;
        return 0;
    }
    in = rsp;
    result = chgp_get32(&in);
    egl_error_from(&in);
    if (major) *major = (EGLint)chgp_get32(&in);
    if (minor) *minor = (EGLint)chgp_get32(&in);
    free(rsp);
    shim_status_event("eglInitialize result=%u error=%x", result, thread_egl_error);
    return result ? 1 : 0;
}

const char *eglQueryString(EGLDisplay display, EGLint name)
{
    static __thread char string[8192];
    uint8_t req[8], *rsp = NULL;
    uint8_t *p = req;
    const uint8_t *in;
    uint32_t len = 0, slen;
    char *dst;
    (void)display;
    debug("eglQueryString");
    chgp_put32(&p, (uint32_t)name);
    if (rpc_call(CHGP_OP_EGL_QUERY_STRING, req, 4, &rsp, &len) || len < 8) {
        thread_egl_error = EGL_BAD_ALLOC;
        return NULL;
    }
    in = rsp;
    slen = chgp_get32(&in);
    egl_error_from(&in);
    if (!slen || slen > sizeof(string) || len < 8 + slen) {
        free(rsp);
        return NULL;
    }
    dst = string;
    memcpy(dst, in, slen);
    dst[slen - 1] = 0;
    free(rsp);
    return dst;
}

EGLBoolean eglChooseConfig(EGLDisplay display, const EGLint *attrs,
                           EGLConfig *configs, EGLint config_size,
                           EGLint *num_config)
{
    uint8_t req[512], *rsp = NULL;
    uint8_t *p = req;
    const uint8_t *in;
    uint32_t len = 0, result, count, want;
    (void)display;
    debug("eglChooseConfig");
    chgp_put32(&p, 0);
    /* The host protocol expects pair count after max count, so patch count in
     * after serializing the list. */
    {
        uint8_t *count_at = p;
        uint32_t pairs = 0;
        chgp_put32(&p, (uint32_t)config_size);
        if (attrs) {
            while (attrs[pairs * 2] != 0x3038 && pairs < 63) pairs++;
        }
        /* Replace the first zero with the pair count compactly by rebuilding. */
        p = req;
        chgp_put32(&p, pairs);
        chgp_put32(&p, (uint32_t)config_size);
        for (uint32_t i = 0; i < pairs * 2; i++) chgp_put32(&p, (uint32_t)attrs[i]);
        for (uint32_t i = 0; i < pairs; i++)
            if (shim_verbose()) fprintf(stderr, "ch-gpu-shim: config attr %x=%x\n",
                    (unsigned)attrs[i * 2], (unsigned)attrs[i * 2 + 1]);
        (void)count_at;
    }
    if (rpc_call(CHGP_OP_EGL_CHOOSE_CONFIG, req, (uint32_t)(p - req), &rsp, &len) || len < 12) {
        thread_egl_error = EGL_BAD_ALLOC;
        return 0;
    }
    in = rsp;
    result = chgp_get32(&in);
    thread_egl_error = chgp_get32(&in);
    count = chgp_get32(&in);
    want = count < (uint32_t)config_size ? count : (uint32_t)config_size;
    for (uint32_t i = 0; i < want && len >= 12 + (i + 1) * 4; i++) {
        if (configs) configs[i] = (EGLConfig)(uintptr_t)chgp_get32(&in);
    }
    if (num_config) *num_config = (EGLint)count;
    free(rsp);
    return result ? 1 : 0;
}

EGLBoolean eglBindAPI(EGLenum api)
{
    uint8_t req[4], *rsp = NULL;
    uint8_t *p = req;
    const uint8_t *in;
    uint32_t len = 0, result;
    debug("eglBindAPI");
    chgp_put32(&p, api);
    if (rpc_call(CHGP_OP_EGL_BIND_API, req, 4, &rsp, &len) || len < 8) return 0;
    in = rsp;
    result = chgp_get32(&in);
    egl_error_from(&in);
    free(rsp);
    return result ? 1 : 0;
}

EGLContext eglCreateContext(EGLDisplay display, EGLConfig config,
                            EGLContext share, const EGLint *attrs)
{
    uint8_t req[512], *rsp = NULL;
    uint8_t *p = req;
    const uint8_t *in;
    uint32_t len = 0, result;
    (void)display;
    debug("eglCreateContext");
    chgp_put32(&p, (uint32_t)(uintptr_t)config);
    chgp_put32(&p, (uint32_t)(uintptr_t)share);
    append_attrib_list(&p, attrs);
    if (rpc_call(CHGP_OP_EGL_CREATE_CONTEXT, req, (uint32_t)(p - req), &rsp, &len) || len < 8) {
        thread_egl_error = EGL_BAD_ALLOC;
        return NULL;
    }
    in = rsp;
    result = chgp_get32(&in);
    egl_error_from(&in);
    fprintf(stderr, "ch-gpu-shim: context id=%x err=%x\n", result, thread_egl_error);
    if (result) shim_status_event("eglCreateContext id=%x", result);
    free(rsp);
    return (EGLContext)(uintptr_t)result;
}

EGLSurface eglCreatePbufferSurface(EGLDisplay display, EGLConfig config,
                                   const EGLint *attrs)
{
    uint8_t req[512], *rsp = NULL;
    uint8_t *p = req;
    const uint8_t *in;
    uint32_t len = 0, result;
    (void)display;
    debug("eglCreatePbufferSurface");
    chgp_put32(&p, (uint32_t)(uintptr_t)config);
    append_attrib_list(&p, attrs);
    if (rpc_call(CHGP_OP_EGL_CREATE_PBUFFER_SURFACE, req, (uint32_t)(p - req), &rsp, &len) || len < 8) {
        thread_egl_error = EGL_BAD_ALLOC;
        return NULL;
    }
    in = rsp;
    result = chgp_get32(&in);
    egl_error_from(&in);
    fprintf(stderr, "ch-gpu-shim: pbuffer id=%x err=%x\n", result, thread_egl_error);
    if (result) shim_status_event("eglCreatePbufferSurface id=%x", result);
    free(rsp);
    return (EGLSurface)(uintptr_t)result;
}

EGLBoolean eglMakeCurrent(EGLDisplay display, EGLSurface draw,
                          EGLSurface read, EGLContext context)
{
    uint8_t req[12], *rsp = NULL;
    uint8_t *p = req;
    const uint8_t *in;
    uint32_t len = 0, result;
    (void)display;
    debug("eglMakeCurrent");
    chgp_put32(&p, (uint32_t)(uintptr_t)draw);
    chgp_put32(&p, (uint32_t)(uintptr_t)read);
    chgp_put32(&p, (uint32_t)(uintptr_t)context);
    if (rpc_call(CHGP_OP_EGL_MAKE_CURRENT, req, 12, &rsp, &len) || len < 8) {
        thread_egl_error = EGL_BAD_ALLOC;
        return 0;
    }
    in = rsp;
    result = chgp_get32(&in);
    egl_error_from(&in);
    if (shim_verbose()) fprintf(stderr, "ch-gpu-shim: eglMakeCurrent result=%u err=%x draw=%x read=%x ctx=%x\n",
            result, thread_egl_error, (unsigned)(uintptr_t)draw,
            (unsigned)(uintptr_t)read, (unsigned)(uintptr_t)context);
    free(rsp);
    return result ? 1 : 0;
}

EGLBoolean eglGetConfigAttrib(EGLDisplay display, EGLConfig config,
                              EGLint name, EGLint *value)
{
    uint8_t req[8], *rsp = NULL;
    uint8_t *p = req;
    const uint8_t *in;
    uint32_t len = 0, result;
    (void)display;
    chgp_put32(&p, (uint32_t)(uintptr_t)config);
    chgp_put32(&p, (uint32_t)name);
    if (rpc_call(CHGP_OP_EGL_GET_CONFIG_ATTRIB, req, 8, &rsp, &len) || len < 12) return 0;
    in = rsp;
    result = chgp_get32(&in);
    egl_error_from(&in);
    if (value) *value = (EGLint)chgp_get32(&in);
    free(rsp);
    return result ? 1 : 0;
}

EGLSurface eglCreateWindowSurface(EGLDisplay display, EGLConfig config,
                                  EGLNativeWindowType window,
                                  const EGLint *attrs)
{
    uint8_t req[12], *rsp = NULL;
    uint8_t *p = req;
    const uint8_t *in;
    uint32_t len = 0, result;
    uint32_t width = 1280, height = 720, format = 0;
    (void)display; (void)attrs;
    debug("eglCreateWindowSurface");
    if (window && !dfb_surface_get_size(window, &width, &height)) {
        format = dfb_surface_get_format(window);
    } else {
        width = 1280;
        height = 720;
    }
    fprintf(stderr, "ch-gpu-shim: window surface native=%p %ux%u format=%x\n",
            window, width, height, format);
    chgp_put32(&p, (uint32_t)(uintptr_t)config);
    chgp_put32(&p, width);
    chgp_put32(&p, height);
    if (rpc_call(CHGP_OP_EGL_CREATE_WINDOW_SURFACE, req, 12, &rsp, &len) || len < 8) {
        thread_egl_error = EGL_BAD_ALLOC;
        return NULL;
    }
    in = rsp;
    result = chgp_get32(&in);
    egl_error_from(&in);
    free(rsp);
    if (result && result < sizeof(window_surfaces) / sizeof(window_surfaces[0])) {
        window_surfaces[result].native = window;
        window_surfaces[result].width = width;
        window_surfaces[result].height = height;
        window_surfaces[result].format = format;
    }
    fprintf(stderr, "ch-gpu-shim: window surface id=%u native=%p\n", result, window);
    if (result) shim_status_event("eglCreateWindowSurface id=%x native=%p", result, window);
    return (EGLSurface)(uintptr_t)result;
}

EGLBoolean eglDestroySurface(EGLDisplay display, EGLSurface surface)
{
    uint8_t req[4], *rsp = NULL;
    uint8_t *p = req;
    const uint8_t *in;
    uint32_t len = 0, result;
    (void)display;
    chgp_put32(&p, (uint32_t)(uintptr_t)surface);
    if (rpc_call(CHGP_OP_EGL_DESTROY_SURFACE, req, 4, &rsp, &len) || len < 8) return 0;
    in = rsp;
    result = chgp_get32(&in);
    egl_error_from(&in);
    free(rsp);
    {
        uint32_t id = (uint32_t)(uintptr_t)surface;
        if (result && id < sizeof(window_surfaces) / sizeof(window_surfaces[0])) {
            fprintf(stderr, "ch-gpu-shim: destroy surface id=%u native=%p\n",
                    id, window_surfaces[id].native);
            present_drain_surface(id);
            free(window_surfaces[id].pixels);
            for (int i = 0; i < PRESENT_SLOTS_PER_SURFACE; i++)
                free(window_surfaces[id].slots[i].data);
            memset(&window_surfaces[id], 0, sizeof(window_surfaces[id]));
        }
    }
    return result ? 1 : 0;
}

EGLBoolean eglDestroyContext(EGLDisplay display, EGLContext context)
{
    uint8_t req[4], *rsp = NULL;
    uint8_t *p = req;
    const uint8_t *in;
    uint32_t len = 0, result;
    (void)display;
    chgp_put32(&p, (uint32_t)(uintptr_t)context);
    if (rpc_call(CHGP_OP_EGL_DESTROY_CONTEXT, req, 4, &rsp, &len) || len < 8) return 0;
    in = rsp;
    result = chgp_get32(&in);
    egl_error_from(&in);
    free(rsp);
    return result ? 1 : 0;
}

EGLBoolean eglSwapBuffers(EGLDisplay display, EGLSurface surface)
{
    uint8_t req[4], *rsp = NULL;
    uint8_t *p = req;
    const uint8_t *in;
    uint32_t len = 0, result;
    uint32_t id = (uint32_t)(uintptr_t)surface;
    (void)display;
    debug("eglSwapBuffers");
    {
        static unsigned swap_counts[4096];
        unsigned count = 0;
        if (id < sizeof(swap_counts) / sizeof(swap_counts[0]))
            count = ++swap_counts[id];
        if (count == 1)
            shim_status_event("first eglSwapBuffers id=%u", id);
        if (count <= 2 || (count && !(count % 60))) {
            if (shim_verbose()) fprintf(stderr, "ch-gpu-shim: swap id=%u count=%u native=%p\n", id, count,
                    id < sizeof(window_surfaces) / sizeof(window_surfaces[0]) ?
                    window_surfaces[id].native : NULL);
        }
    }
    {
        static int direct_present = -1;
        if (direct_present < 0)
            direct_present = getenv("CHGP_NO_DIRECT_PRESENT") ? 0 : 1;
        if (direct_present &&
            id < sizeof(window_surfaces) / sizeof(window_surfaces[0]) &&
            window_surfaces[id].native)
            present_to_dfb_surface(&window_surfaces[id], id);
    }
    chgp_put32(&p, id);
    if (rpc_call(CHGP_OP_EGL_SWAP_BUFFERS, req, 4, &rsp, &len) || len < 8) return 0;
    in = rsp;
    result = chgp_get32(&in);
    egl_error_from(&in);
    free(rsp);
    return result ? 1 : 0;
}

EGLBoolean eglTerminate(EGLDisplay display)
{
    uint8_t *rsp = NULL;
    const uint8_t *in;
    uint32_t len = 0, result;
    (void)display;
    if (rpc_call(CHGP_OP_EGL_TERMINATE, NULL, 0, &rsp, &len) || len < 8) return 0;
    in = rsp;
    result = chgp_get32(&in);
    egl_error_from(&in);
    free(rsp);
    return result ? 1 : 0;
}

EGLBoolean eglReleaseThread(void)
{
    pthread_mutex_lock(&rpc_lock);
    if (rpc_fd >= 0) {
        close(rpc_fd);
        rpc_fd = -1;
    }
    pthread_mutex_unlock(&rpc_lock);
    return 1;
}

const GLubyte *glGetString(GLenum name)
{
    static __thread char string[8192];
    uint8_t req[4], *rsp = NULL;
    uint8_t *p = req;
    const uint8_t *in;
    uint32_t len = 0, slen;
    char *dst;
    debug("glGetString");
    chgp_put32(&p, name);
    if (rpc_call(CHGP_OP_GL_GET_STRING, req, 4, &rsp, &len) || len < 4) return NULL;
    in = rsp;
    slen = chgp_get32(&in);
    if (shim_verbose())
        fprintf(stderr, "ch-gpu-shim: glGetString %x len=%u rpc_len=%u\n", name, slen, len);
    if (!slen) {
        fprintf(stderr, "ch-gpu-shim: null glGetString %x\n", name);
        free(rsp);
        return (const GLubyte *)"";
    }
    if (slen > sizeof(string) || len < 4 + slen) {
        free(rsp);
        return NULL;
    }
    dst = string;
    memcpy(dst, in, slen);
    dst[slen - 1] = 0;
    free(rsp);
    return (const GLubyte *)dst;
}

void glClearColor(GLfloat red, GLfloat green, GLfloat blue, GLfloat alpha)
{
    uint8_t req[16], *rsp = NULL;
    uint32_t len;
    memcpy(req, &red, 4);
    memcpy(req + 4, &green, 4);
    memcpy(req + 8, &blue, 4);
    memcpy(req + 12, &alpha, 4);
    rpc_call(CHGP_OP_GL_CLEAR_COLOR, req, 16, &rsp, &len);
    free(rsp);
}

void glClear(GLbitfield mask)
{
    uint8_t req[4], *rsp = NULL;
    uint8_t *p = req;
    uint32_t len;
    chgp_put32(&p, mask);
    rpc_call(CHGP_OP_GL_CLEAR, req, 4, &rsp, &len);
    free(rsp);
}

void glFinish(void)
{
    uint8_t *rsp = NULL;
    uint32_t len;
    rpc_call(CHGP_OP_GL_FINISH, NULL, 0, &rsp, &len);
    free(rsp);
}


/* Variable-size GLES entry points. Object kind values are private to the
 * bridge and select which glGen/glDelete family the host must use. */

#define GL_ARRAY_BUFFER_VALUE 0x8892u
#define GL_ELEMENT_ARRAY_BUFFER_VALUE 0x8893u
#define GL_WRITE_ONLY_OES_VALUE 0x88B9u
#define GL_READ_WRITE_VALUE 0x88BAu
#define GL_BUFFER_ACCESS_OES_VALUE 0x88BBu
#define GL_BUFFER_MAPPED_OES_VALUE 0x88BCu
#define GL_BUFFER_MAP_POINTER_OES_VALUE 0x88BDu
#define GL_MAP_READ_BIT_EXT_VALUE 0x0001u
#define GL_MAP_WRITE_BIT_EXT_VALUE 0x0002u

struct buffer_shadow {
    GLuint id;
    uint8_t *data;
    uint32_t size;
    uint32_t usage;
    int mapped;
    uint32_t map_offset;
    uint32_t map_length;
    uint32_t map_access;
    struct buffer_shadow *next;
};

static pthread_mutex_t buffer_shadow_lock = PTHREAD_MUTEX_INITIALIZER;
static struct buffer_shadow *buffer_shadows;
static __thread GLuint bound_array_buffer;
static __thread GLuint bound_element_buffer;

static GLuint *buffer_binding_slot(GLenum target)
{
    if (target == GL_ARRAY_BUFFER_VALUE) return &bound_array_buffer;
    if (target == GL_ELEMENT_ARRAY_BUFFER_VALUE) return &bound_element_buffer;
    return NULL;
}

static GLuint buffer_binding(GLenum target)
{
    GLuint *slot = buffer_binding_slot(target);
    return slot ? *slot : 0;
}

static struct buffer_shadow *buffer_shadow_find_locked(GLuint id)
{
    struct buffer_shadow *shadow = buffer_shadows;
    while (shadow) {
        if (shadow->id == id) return shadow;
        shadow = shadow->next;
    }
    return NULL;
}

static struct buffer_shadow *buffer_shadow_ensure_locked(GLuint id)
{
    struct buffer_shadow *shadow = buffer_shadow_find_locked(id);
    if (!shadow && id) {
        shadow = calloc(1, sizeof(*shadow));
        if (shadow) {
            shadow->id = id;
            shadow->next = buffer_shadows;
            buffer_shadows = shadow;
        }
    }
    return shadow;
}

static void buffer_shadow_note_data(GLenum target, GLsizeiptr size,
                                    const void *data, GLenum usage)
{
    GLuint id = buffer_binding(target);
    uint32_t bytes = size > 0 ? (uint32_t)size : 0;
    uint8_t *copy = NULL;
    if (!id) return;
    if (bytes) {
        copy = malloc(bytes);
        if (!copy) return;
        if (data) memcpy(copy, data, bytes);
        else memset(copy, 0, bytes);
    }
    pthread_mutex_lock(&buffer_shadow_lock);
    {
        struct buffer_shadow *shadow = buffer_shadow_ensure_locked(id);
        if (shadow) {
            free(shadow->data);
            shadow->data = copy;
            shadow->size = bytes;
            shadow->usage = usage;
            shadow->mapped = 0;
            shadow->map_offset = 0;
            shadow->map_length = 0;
            shadow->map_access = 0;
            copy = NULL;
        }
    }
    pthread_mutex_unlock(&buffer_shadow_lock);
    free(copy);
}

static void buffer_shadow_note_subdata(GLenum target, GLintptr offset,
                                       GLsizeiptr size, const void *data)
{
    GLuint id = buffer_binding(target);
    uint32_t bytes, pos;
    if (!id || !data || offset < 0 || size <= 0) return;
    bytes = (uint32_t)size;
    pos = (uint32_t)offset;
    pthread_mutex_lock(&buffer_shadow_lock);
    {
        struct buffer_shadow *shadow = buffer_shadow_find_locked(id);
        if (shadow && shadow->data && pos <= shadow->size &&
            bytes <= shadow->size - pos && !shadow->mapped)
            memcpy(shadow->data + pos, data, bytes);
    }
    pthread_mutex_unlock(&buffer_shadow_lock);
}

static void buffer_shadow_delete_many(GLsizei n, const GLuint *objects)
{
    if (!objects || n <= 0) return;
    pthread_mutex_lock(&buffer_shadow_lock);
    for (GLsizei i = 0; i < n; i++) {
        struct buffer_shadow **link = &buffer_shadows;
        while (*link) {
            struct buffer_shadow *shadow = *link;
            if (shadow->id == objects[i]) {
                *link = shadow->next;
                free(shadow->data);
                free(shadow);
                break;
            }
            link = &shadow->next;
        }
    }
    pthread_mutex_unlock(&buffer_shadow_lock);
}

static void forward_bind_buffer(GLenum target, GLuint buffer)
{
    uint8_t req[8], *p = req;
    chgp_put32(&p, target);
    chgp_put32(&p, buffer);
    rpc_call_noreply(CHGP_OP_GLBINDBUFFER, req, 8);
}

void glBindBuffer(GLenum target, GLuint buffer)
{
    GLuint *slot = buffer_binding_slot(target);
    forward_bind_buffer(target, buffer);
    if (slot) *slot = buffer;
}

static void forward_buffer_subdata(GLenum target, GLintptr offset,
                                   GLsizeiptr size, const void *data)
{
    uint32_t bytes = size > 0 ? (uint32_t)size : 0;
    uint8_t *req, *p;
    if (!data || !bytes || bytes > CHGP_MAX_PAYLOAD - 16) return;
    req = malloc(16 + bytes);
    if (!req) return;
    p = req;
    chgp_put32(&p, target);
    chgp_put32(&p, (uint32_t)offset);
    chgp_put32(&p, bytes);
    memcpy(p, data, bytes);
    p += bytes;
    rpc_call_noreply(CHGP_OP_GL_BUFFER_SUB_DATA, req, (uint32_t)(p - req));
    free(req);
}

static void buffer_shadow_upload_range(GLenum target, GLuint id,
                                       uint32_t offset, uint32_t bytes,
                                       const void *data)
{
    GLuint current = buffer_binding(target);
    if (!id || !bytes || !data) return;
    if (current != id) forward_bind_buffer(target, id);
    forward_buffer_subdata(target, offset, bytes, data);
    if (current != id) forward_bind_buffer(target, current);
}

static int buffer_shadow_access_writes(uint32_t access)
{
    return access == GL_WRITE_ONLY_OES_VALUE ||
           access == GL_READ_WRITE_VALUE ||
           (access & GL_MAP_WRITE_BIT_EXT_VALUE) != 0;
}

void *glMapBufferRangeEXT(GLenum target, GLintptr offset, GLsizeiptr length,
                          GLbitfield access)
{
    GLuint id = buffer_binding(target);
    void *result = NULL;
    uint32_t pos, bytes;
    if (!id || offset < 0 || length <= 0) return NULL;
    pos = (uint32_t)offset;
    bytes = (uint32_t)length;
    pthread_mutex_lock(&buffer_shadow_lock);
    {
        struct buffer_shadow *shadow = buffer_shadow_find_locked(id);
        if (shadow && shadow->data && !shadow->mapped &&
            pos <= shadow->size && bytes <= shadow->size - pos) {
            shadow->mapped = 1;
            shadow->map_offset = pos;
            shadow->map_length = bytes;
            shadow->map_access = access;
            result = shadow->data + pos;
        }
    }
    pthread_mutex_unlock(&buffer_shadow_lock);
    if (result) {
        static int logged;
        if (!logged) {
            logged = 1;
            shim_status_event("glMapBufferRangeEXT id=%u offset=%u length=%u access=%x",
                              id, pos, bytes, access);
        }
    }
    return result;
}

void *glMapBufferOES(GLenum target, GLenum access)
{
    GLuint id = buffer_binding(target);
    void *result = NULL;
    if (!id) return NULL;
    pthread_mutex_lock(&buffer_shadow_lock);
    {
        struct buffer_shadow *shadow = buffer_shadow_find_locked(id);
        if (shadow && shadow->data && shadow->size && !shadow->mapped) {
            shadow->mapped = 1;
            shadow->map_offset = 0;
            shadow->map_length = shadow->size;
            shadow->map_access = access;
            result = shadow->data;
        }
    }
    pthread_mutex_unlock(&buffer_shadow_lock);
    if (result) {
        static int logged;
        if (!logged) {
            logged = 1;
            shim_status_event("glMapBufferOES id=%u access=%x", id, access);
        }
    }
    return result;
}

void *glMapBuffer(GLenum target, GLenum access)
{
    return glMapBufferOES(target, access);
}

void *glMapBufferRange(GLenum target, GLintptr offset, GLsizeiptr length,
                       GLbitfield access)
{
    return glMapBufferRangeEXT(target, offset, length, access);
}

static uint8_t *buffer_shadow_take_flush_copy(GLenum target, GLintptr offset,
                                              GLsizeiptr length, int finish_map,
                                              GLuint *id_out, uint32_t *pos_out,
                                              uint32_t *len_out, int *valid_out)
{
    GLuint id = buffer_binding(target);
    uint8_t *copy = NULL;
    uint32_t pos = 0;
    uint32_t bytes = 0;
    *id_out = 0;
    *pos_out = 0;
    *len_out = 0;
    *valid_out = 0;
    if (!id || (!finish_map && (offset < 0 || length < 0))) return NULL;
    pthread_mutex_lock(&buffer_shadow_lock);
    {
        struct buffer_shadow *shadow = buffer_shadow_find_locked(id);
        if (shadow && shadow->mapped && shadow->data) {
            if (finish_map) {
                pos = shadow->map_offset;
                bytes = shadow->map_length;
            } else if ((uint64_t)offset + (uint64_t)length <= shadow->map_length) {
                pos = shadow->map_offset + (uint32_t)offset;
                bytes = (uint32_t)length;
            } else {
                pos = shadow->size + 1;
                bytes = 1;
            }
            if (pos <= shadow->size && bytes <= shadow->size - pos) {
                *valid_out = 1;
                if (bytes && buffer_shadow_access_writes(shadow->map_access)) {
                    copy = malloc(bytes);
                    if (copy) {
                        memcpy(copy, shadow->data + pos, bytes);
                        *id_out = id;
                        *pos_out = pos;
                        *len_out = bytes;
                    }
                }
            }
            if (finish_map) {
                shadow->mapped = 0;
                shadow->map_offset = 0;
                shadow->map_length = 0;
                shadow->map_access = 0;
            }
        }
    }
    pthread_mutex_unlock(&buffer_shadow_lock);
    return copy;
}

void glFlushMappedBufferRangeEXT(GLenum target, GLintptr offset, GLsizeiptr length)
{
    GLuint id = 0;
    uint32_t pos = 0, bytes = 0;
    int valid = 0;
    uint8_t *copy = buffer_shadow_take_flush_copy(target, offset, length, 0,
                                                  &id, &pos, &bytes, &valid);
    if (copy) {
        buffer_shadow_upload_range(target, id, pos, bytes, copy);
        free(copy);
    }
}

GLboolean glUnmapBufferOES(GLenum target)
{
    GLuint id = 0;
    uint32_t pos = 0, bytes = 0;
    int valid = 0;
    uint8_t *copy = buffer_shadow_take_flush_copy(target, 0, 0, 1,
                                                  &id, &pos, &bytes, &valid);
    if (copy) {
        buffer_shadow_upload_range(target, id, pos, bytes, copy);
        free(copy);
    }
    return valid ? 1 : 0;
}

GLboolean glUnmapBuffer(GLenum target)
{
    return glUnmapBufferOES(target);
}

void glFlushMappedBufferRange(GLenum target, GLintptr offset, GLsizeiptr length)
{
    glFlushMappedBufferRangeEXT(target, offset, length);
}

void glGetBufferPointervOES(GLenum target, GLenum pname, void **params)
{
    GLuint id = buffer_binding(target);
    if (params) *params = NULL;
    if (!params || pname != GL_BUFFER_MAP_POINTER_OES_VALUE || !id) return;
    pthread_mutex_lock(&buffer_shadow_lock);
    {
        struct buffer_shadow *shadow = buffer_shadow_find_locked(id);
        if (shadow && shadow->mapped && shadow->data)
            *params = shadow->data + shadow->map_offset;
    }
    pthread_mutex_unlock(&buffer_shadow_lock);
}

void glGetBufferPointerv(GLenum target, GLenum pname, void **params)
{
    glGetBufferPointervOES(target, pname, params);
}

#define CHGP_KIND_BUFFER 0u
#define CHGP_KIND_TEXTURE 1u
#define CHGP_KIND_FRAMEBUFFER 2u
#define CHGP_KIND_RENDERBUFFER 3u
#define CHGP_KIND_VERTEX_ARRAY 4u

static int simple_rpc(uint32_t opcode, const uint8_t *req, uint32_t req_len,
                      uint8_t **rsp, uint32_t *rsp_len)
{
    return rpc_call(opcode, req, req_len, rsp, rsp_len);
}

static void gen_objects(uint32_t kind, GLsizei n, GLuint *objects)
{
    uint8_t req[8], *rsp = NULL, *p = req;
    const uint8_t *in;
    uint32_t len = 0;
    if (!objects || n <= 0) return;
    memset(objects, 0, (size_t)n * sizeof(*objects));
    chgp_put32(&p, kind);
    chgp_put32(&p, (uint32_t)n);
    if (simple_rpc(CHGP_OP_GL_GEN_OBJECTS, req, 8, &rsp, &len) || len < 4) {
        free(rsp);
        return;
    }
    in = rsp;
    {
        uint32_t count = chgp_get32(&in);
        uint32_t want = count < (uint32_t)n ? count : (uint32_t)n;
        for (uint32_t i = 0; i < want && len >= 8 + i * 4; i++) {
            objects[i] = chgp_get32(&in);
        }
    }
    free(rsp);
}

static void delete_objects(uint32_t kind, GLsizei n, const GLuint *objects)
{
    uint8_t *req, *p;
    if (!objects || n <= 0) return;
    req = malloc(8 + (size_t)n * 4);
    if (!req) return;
    p = req;
    chgp_put32(&p, kind);
    chgp_put32(&p, (uint32_t)n);
    for (GLsizei i = 0; i < n; i++) chgp_put32(&p, objects[i]);
    rpc_call_noreply(CHGP_OP_GL_DELETE_OBJECTS, req, (uint32_t)(p - req));
    free(req);
}

void glGenBuffers(GLsizei n, GLuint *buffers) { gen_objects(CHGP_KIND_BUFFER, n, buffers); }
void glGenTextures(GLsizei n, GLuint *textures) { gen_objects(CHGP_KIND_TEXTURE, n, textures); }
void glGenFramebuffers(GLsizei n, GLuint *framebuffers) { gen_objects(CHGP_KIND_FRAMEBUFFER, n, framebuffers); }
void glGenRenderbuffers(GLsizei n, GLuint *renderbuffers) { gen_objects(CHGP_KIND_RENDERBUFFER, n, renderbuffers); }
void glDeleteBuffers(GLsizei n, const GLuint *buffers)
{
    if (buffers && n > 0) {
        for (GLsizei i = 0; i < n; i++) {
            if (bound_array_buffer == buffers[i]) bound_array_buffer = 0;
            if (bound_element_buffer == buffers[i]) bound_element_buffer = 0;
        }
    }
    buffer_shadow_delete_many(n, buffers);
    delete_objects(CHGP_KIND_BUFFER, n, buffers);
}
void glDeleteTextures(GLsizei n, const GLuint *textures) { delete_objects(CHGP_KIND_TEXTURE, n, textures); }
void glDeleteFramebuffers(GLsizei n, const GLuint *framebuffers) { delete_objects(CHGP_KIND_FRAMEBUFFER, n, framebuffers); }
void glDeleteRenderbuffers(GLsizei n, const GLuint *renderbuffers) { delete_objects(CHGP_KIND_RENDERBUFFER, n, renderbuffers); }

void glGenVertexArraysOES(GLsizei n, GLuint *arrays) { gen_objects(CHGP_KIND_VERTEX_ARRAY, n, arrays); }
void glDeleteVertexArraysOES(GLsizei n, const GLuint *arrays) { delete_objects(CHGP_KIND_VERTEX_ARRAY, n, arrays); }
void glBindVertexArrayOES(GLuint array)
{
    uint8_t req[4], *p = req;
    chgp_put32(&p, array);
    rpc_call_noreply(CHGP_OP_GL_BIND_VERTEX_ARRAY, req, 4);
}
GLboolean glIsVertexArrayOES(GLuint array)
{
    uint8_t req[4], *rsp = NULL, *p = req;
    uint32_t len = 0, result = 0;
    chgp_put32(&p, array);
    if (!simple_rpc(CHGP_OP_GL_IS_VERTEX_ARRAY, req, 4, &rsp, &len) && len >= 4) {
        const uint8_t *in = rsp;
        result = chgp_get32(&in);
    }
    free(rsp);
    return result ? 1 : 0;
}
void glGenVertexArrays(GLsizei n, GLuint *arrays) { glGenVertexArraysOES(n, arrays); }
void glDeleteVertexArrays(GLsizei n, const GLuint *arrays) { glDeleteVertexArraysOES(n, arrays); }
void glBindVertexArray(GLuint array) { glBindVertexArrayOES(array); }
GLboolean glIsVertexArray(GLuint array) { return glIsVertexArrayOES(array); }

/* Discard and invalidate entry points are pure performance hints: contents
   become undefined, so a conformant implementation may keep them unchanged.
   They are intentionally local no-ops and generate no wire traffic. */
void glDiscardFramebufferEXT(GLenum target, GLsizei numAttachments, const GLenum *attachments)
{
    (void)target; (void)numAttachments; (void)attachments;
}
void glInvalidateFramebuffer(GLenum target, GLsizei numAttachments, const GLenum *attachments)
{
    (void)target; (void)numAttachments; (void)attachments;
}
void glInvalidateSubFramebuffer(GLenum target, GLsizei numAttachments, const GLenum *attachments,
                                GLint x, GLint y, GLsizei width, GLsizei height)
{
    (void)target; (void)numAttachments; (void)attachments;
    (void)x; (void)y; (void)width; (void)height;
}
void glInvalidateTexImage(GLuint texture, GLint level)
{
    (void)texture; (void)level;
}
void glInvalidateTexSubImage(GLuint texture, GLint level, GLint xoffset, GLint yoffset,
                             GLint zoffset, GLsizei width, GLsizei height, GLsizei depth)
{
    (void)texture; (void)level; (void)xoffset; (void)yoffset; (void)zoffset;
    (void)width; (void)height; (void)depth;
}
void glInvalidateBufferData(GLuint buffer)
{
    (void)buffer;
}
void glInvalidateBufferSubData(GLuint buffer, GLintptr offset, GLsizeiptr length)
{
    (void)buffer; (void)offset; (void)length;
}

void glBufferData(GLenum target, GLsizeiptr size, const void *data, GLenum usage)
{
    uint32_t bytes = size > 0 ? (uint32_t)size : 0;
    uint8_t *req, *p;
    if (bytes > CHGP_MAX_PAYLOAD - 20) return;
    buffer_shadow_note_data(target, size, data, usage);
    req = malloc(20 + bytes);
    if (!req) return;
    p = req;
    chgp_put32(&p, target);
    chgp_put32(&p, bytes);
    chgp_put32(&p, usage);
    chgp_put32(&p, data ? bytes : 0);
    if (data && bytes) memcpy(p, data, bytes);
    p += bytes;
    rpc_call_noreply(CHGP_OP_GL_BUFFER_DATA, req, (uint32_t)(p - req));
    free(req);
}

void glBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const void *data)
{
    buffer_shadow_note_subdata(target, offset, size, data);
    forward_buffer_subdata(target, offset, size, data);
}

void glShaderSource(GLuint shader, GLsizei count, const char * const *strings, const GLint *lengths)
{
    uint32_t total = 8;
    uint8_t *req, *p;
    if (!strings || count <= 0 || count > 1024) return;
    for (GLsizei i = 0; i < count; i++) {
        uint32_t slen;
        if (!strings[i]) continue;
        slen = lengths && lengths[i] >= 0 ? (uint32_t)lengths[i] : (uint32_t)strlen(strings[i]);
        total += 4 + slen;
    }
    if (total > CHGP_MAX_PAYLOAD) return;
    req = malloc(total);
    if (!req) return;
    p = req;
    chgp_put32(&p, shader);
    chgp_put32(&p, (uint32_t)count);
    for (GLsizei i = 0; i < count; i++) {
        uint32_t slen = 0;
        if (strings[i]) {
            slen = lengths && lengths[i] >= 0 ? (uint32_t)lengths[i] : (uint32_t)strlen(strings[i]);
        }
        chgp_put32(&p, slen);
        if (slen) {
            memcpy(p, strings[i], slen);
            p += slen;
        }
    }
    rpc_call_noreply(CHGP_OP_GL_SHADER_SOURCE, req, (uint32_t)(p - req));
    free(req);
}

static void get_object_iv(uint32_t opcode, GLuint object, GLenum pname, GLint *params)
{
    uint8_t req[8], *rsp = NULL, *p = req;
    const uint8_t *in;
    uint32_t len = 0;
    chgp_put32(&p, object);
    chgp_put32(&p, pname);
    if (simple_rpc(opcode, req, 8, &rsp, &len) || len < 4) {
        free(rsp);
        return;
    }
    in = rsp;
    if (params) *params = (GLint)chgp_get32(&in);
    free(rsp);
}

void glGetShaderiv(GLuint shader, GLenum pname, GLint *params)
{
    get_object_iv(CHGP_OP_GL_GET_SHADERIV, shader, pname, params);
}

void glGetProgramiv(GLuint program, GLenum pname, GLint *params)
{
    get_object_iv(CHGP_OP_GL_GET_PROGRAMIV, program, pname, params);
}

static void get_info_log(uint32_t opcode, GLuint object, GLsizei bufsize,
                         GLsizei *length, char *infolog)
{
    uint8_t req[8], *rsp = NULL, *p = req;
    const uint8_t *in;
    uint32_t len = 0, outlen;
    chgp_put32(&p, object);
    chgp_put32(&p, (uint32_t)bufsize);
    if (length) *length = 0;
    if (simple_rpc(opcode, req, 8, &rsp, &len) || len < 4) {
        free(rsp);
        return;
    }
    in = rsp;
    outlen = chgp_get32(&in);
    if (length) *length = (GLsizei)outlen;
    if (infolog && bufsize > 0) {
        uint32_t copy = outlen < (uint32_t)bufsize ? outlen : (uint32_t)bufsize;
        if (len - 4 < copy) copy = len - 4;
        memcpy(infolog, in, copy);
        infolog[(uint32_t)bufsize - 1u] = 0;
    }
    free(rsp);
}

void glGetShaderInfoLog(GLuint shader, GLsizei bufsize, GLsizei *length, char *infolog)
{
    get_info_log(CHGP_OP_GL_GET_SHADER_INFO_LOG, shader, bufsize, length, infolog);
}

void glGetProgramInfoLog(GLuint program, GLsizei bufsize, GLsizei *length, char *infolog)
{
    get_info_log(CHGP_OP_GL_GET_PROGRAM_INFO_LOG, program, bufsize, length, infolog);
}

static uint32_t name_lookup(uint32_t opcode, GLuint program, const char *name)
{
    uint32_t slen, total, len = 0, result = 0xffffffffu;
    uint8_t *req, *rsp = NULL, *p;
    const uint8_t *in;
    if (!name) return opcode == CHGP_OP_GL_GET_UNIFORM_LOCATION ? 0xffffffffu : 0;
    slen = (uint32_t)strlen(name) + 1;
    total = 8 + slen;
    req = malloc(total);
    if (!req) return 0;
    p = req;
    chgp_put32(&p, program);
    chgp_put32(&p, slen);
    memcpy(p, name, slen);
    if (!simple_rpc(opcode, req, total, &rsp, &len) && len >= 4) {
        in = rsp;
        result = chgp_get32(&in);
    }
    free(req);
    free(rsp);
    return result;
}

GLint glGetAttribLocation(GLuint program, const char *name)
{
    return (GLint)name_lookup(CHGP_OP_GL_GET_ATTRIB_LOCATION, program, name);
}

GLint glGetUniformLocation(GLuint program, const char *name)
{
    return (GLint)name_lookup(CHGP_OP_GL_GET_UNIFORM_LOCATION, program, name);
}

void glBindAttribLocation(GLuint program, GLuint index, const char *name)
{
    uint32_t slen;
    uint8_t *req, *p;
    if (!name) return;
    slen = (uint32_t)strlen(name) + 1;
    req = malloc(12 + slen);
    if (!req) return;
    p = req;
    chgp_put32(&p, program);
    chgp_put32(&p, index);
    chgp_put32(&p, slen);
    memcpy(p, name, slen);
    rpc_call_noreply(CHGP_OP_GL_BIND_ATTRIB_LOCATION, req, 12 + slen);
    free(req);
}

static void uniform_vector(GLint location, GLsizei count, const void *values,
                           uint32_t width, uint32_t is_float)
{
    uint32_t elems;
    uint8_t *req, *p;
    if (!values || count <= 0) return;
    elems = (uint32_t)count * width;
    if (elems > (CHGP_MAX_PAYLOAD - 16) / 4) return;
    req = malloc(16 + elems * 4);
    if (!req) return;
    p = req;
    chgp_put32(&p, width);
    chgp_put32(&p, is_float);
    chgp_put32(&p, (uint32_t)location);
    chgp_put32(&p, (uint32_t)count);
    memcpy(p, values, elems * 4);
    p += elems * 4;
    rpc_call_noreply(is_float ? CHGP_OP_GL_UNIFORM_FV : CHGP_OP_GL_UNIFORM_IV,
                     req, (uint32_t)(p - req));
    free(req);
}

void glUniform1fv(GLint location, GLsizei count, const GLfloat *v) { uniform_vector(location, count, v, 1, 1); }
void glUniform2fv(GLint location, GLsizei count, const GLfloat *v) { uniform_vector(location, count, v, 2, 1); }
void glUniform3fv(GLint location, GLsizei count, const GLfloat *v) { uniform_vector(location, count, v, 3, 1); }
void glUniform4fv(GLint location, GLsizei count, const GLfloat *v) { uniform_vector(location, count, v, 4, 1); }
void glUniform1iv(GLint location, GLsizei count, const GLint *v) { uniform_vector(location, count, v, 1, 0); }
void glUniform2iv(GLint location, GLsizei count, const GLint *v) { uniform_vector(location, count, v, 2, 0); }
void glUniform3iv(GLint location, GLsizei count, const GLint *v) { uniform_vector(location, count, v, 3, 0); }
void glUniform4iv(GLint location, GLsizei count, const GLint *v) { uniform_vector(location, count, v, 4, 0); }

static void uniform_matrix(GLint location, GLsizei count, GLboolean transpose,
                           const GLfloat *value, uint32_t dimension)
{
    uint32_t elems;
    uint8_t *req, *p;
    if (!value || count <= 0) return;
    elems = (uint32_t)count * dimension * dimension;
    if (elems > (CHGP_MAX_PAYLOAD - 16) / 4) return;
    req = malloc(16 + elems * 4);
    if (!req) return;
    p = req;
    chgp_put32(&p, dimension);
    chgp_put32(&p, (uint32_t)location);
    chgp_put32(&p, (uint32_t)count);
    chgp_put32(&p, transpose);
    memcpy(p, value, elems * 4);
    p += elems * 4;
    rpc_call_noreply(CHGP_OP_GL_UNIFORM_MATRIX_FV, req, (uint32_t)(p - req));
    free(req);
}

void glUniformMatrix2fv(GLint location, GLsizei count, GLboolean transpose, const GLfloat *value) { uniform_matrix(location, count, transpose, value, 2); }
void glUniformMatrix3fv(GLint location, GLsizei count, GLboolean transpose, const GLfloat *value) { uniform_matrix(location, count, transpose, value, 3); }
void glUniformMatrix4fv(GLint location, GLsizei count, GLboolean transpose, const GLfloat *value) { uniform_matrix(location, count, transpose, value, 4); }

static uint32_t texture_channels(GLenum format)
{
    switch (format) {
    case 0x1906: return 1; /* ALPHA */
    case 0x1909: return 1; /* LUMINANCE */
    case 0x190A: return 2; /* LUMINANCE_ALPHA */
    case 0x1907: return 3; /* RGB */
    case 0x1908: return 4; /* RGBA */
    default: return 4;
    }
}

static uint32_t texture_row_bytes(GLsizei width, GLenum format, GLenum type)
{
    uint32_t channels = texture_channels(format);
    uint32_t bytes;
    switch (type) {
    case 0x1401: bytes = channels; break; /* UNSIGNED_BYTE */
    case 0x8363: case 0x8365: case 0x8366:
    case 0x8033: case 0x8034: bytes = 2; break; /* packed 16-bit */
    case 0x8d61: bytes = channels * 2; break; /* HALF_FLOAT_OES */
    case 0x1406: bytes = channels * 4; break; /* FLOAT */
    default: bytes = channels; break;
    }
    return bytes * (uint32_t)(width > 0 ? width : 0);
}

static __thread uint32_t pack_alignment = 4;
static __thread uint32_t unpack_alignment = 4;

static uint32_t align_value(uint32_t value, uint32_t alignment)
{
    if (alignment != 1 && alignment != 2 && alignment != 4 && alignment != 8)
        alignment = 4;
    return (value + alignment - 1u) & ~(alignment - 1u);
}

static uint32_t texture_data_bytes_aligned(GLsizei width, GLsizei height,
                                           GLenum format, GLenum type,
                                           uint32_t alignment)
{
    uint32_t row = texture_row_bytes(width, format, type);
    uint32_t aligned = align_value(row, alignment);
    return aligned * (uint32_t)(height > 0 ? height : 0);
}

void glPixelStorei(GLenum pname, GLint param)
{
    uint8_t req[8], *p = req;
    chgp_put32(&p, pname);
    chgp_put32(&p, (uint32_t)param);
    rpc_call_noreply(CHGP_OP_GL_PIXEL_STOREI, req, 8);
    if (param == 1 || param == 2 || param == 4 || param == 8) {
        if (pname == 0x0d05) pack_alignment = (uint32_t)param;
        else if (pname == 0x0cf5) unpack_alignment = (uint32_t)param;
    }
}

void glTexImage2D(GLenum target, GLint level, GLint internalformat, GLsizei width,
                  GLsizei height, GLint border, GLenum format, GLenum type, const void *pixels)
{
    uint32_t bytes = texture_data_bytes_aligned(width, height, format, type, unpack_alignment);
    uint8_t *req, *p;
    if (bytes > CHGP_MAX_PAYLOAD - 36) return;
    req = malloc(36 + (pixels ? bytes : 0));
    if (!req) return;
    p = req;
    chgp_put32(&p, target); chgp_put32(&p, (uint32_t)level);
    chgp_put32(&p, (uint32_t)internalformat); chgp_put32(&p, (uint32_t)width);
    chgp_put32(&p, (uint32_t)height); chgp_put32(&p, (uint32_t)border);
    chgp_put32(&p, format); chgp_put32(&p, type); chgp_put32(&p, pixels ? bytes : 0);
    if (pixels && bytes) {
        memcpy(p, pixels, bytes);
        p += bytes;
    }
    rpc_call_noreply(CHGP_OP_GL_TEX_IMAGE_2D, req, (uint32_t)(p - req));
    free(req);
}

void glTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset,
                     GLsizei width, GLsizei height, GLenum format, GLenum type,
                     const void *pixels)
{
    uint32_t bytes = texture_data_bytes_aligned(width, height, format, type, unpack_alignment);
    uint8_t *req, *p;
    if (!pixels || bytes > CHGP_MAX_PAYLOAD - 36) return;
    req = malloc(36 + bytes);
    if (!req) return;
    p = req;
    chgp_put32(&p, target); chgp_put32(&p, (uint32_t)level);
    chgp_put32(&p, (uint32_t)xoffset); chgp_put32(&p, (uint32_t)yoffset);
    chgp_put32(&p, (uint32_t)width); chgp_put32(&p, (uint32_t)height);
    chgp_put32(&p, format); chgp_put32(&p, type); chgp_put32(&p, bytes);
    memcpy(p, pixels, bytes);
    p += bytes;
    rpc_call_noreply(CHGP_OP_GL_TEX_SUB_IMAGE_2D, req, (uint32_t)(p - req));
    free(req);
}

static void tex_parameter_values(GLenum target, GLenum pname, const void *params, int is_float)
{
    uint8_t req[16], *p = req;
    if (!params) return;
    chgp_put32(&p, target);
    chgp_put32(&p, pname);
    chgp_put32(&p, 1);
    memcpy(p, params, 4);
    rpc_call_noreply(is_float ? CHGP_OP_GL_TEX_PARAMETER_FV : CHGP_OP_GL_TEX_PARAMETER_IV,
                     req, 16);
}

void glTexParameterfv(GLenum target, GLenum pname, const GLfloat *params) { tex_parameter_values(target, pname, params, 1); }
void glTexParameteriv(GLenum target, GLenum pname, const GLint *params) { tex_parameter_values(target, pname, params, 0); }

static uint32_t query_count(GLenum pname)
{
    switch (pname) {
    case 0x0BA2: case 0x0C10: return 4; /* VIEWPORT, SCISSOR_BOX */
    case 0x0B10: case 0x0B11: return 2; /* line/point ranges */
    default: return 1;
    }
}

static void get_values(uint32_t opcode, GLenum pname, void *params, int bytes_each)
{
    uint8_t req[8], *rsp = NULL, *p = req;
    const uint8_t *in;
    uint32_t len = 0, count;
    chgp_put32(&p, pname);
    chgp_put32(&p, query_count(pname));
    if (simple_rpc(opcode, req, 8, &rsp, &len) || len < 4 || !params) {
        free(rsp);
        return;
    }
    in = rsp;
    count = chgp_get32(&in);
    if (count > 16) count = 16;
    if ((uint32_t)(len - 4) < count * 4) count = (len - 4) / 4;
    memcpy(params, in, count * (uint32_t)bytes_each);
    free(rsp);
}

void glGetIntegerv(GLenum pname, GLint *params) { get_values(CHGP_OP_GL_GET_INTEGERV, pname, params, 4); }
void glGetFloatv(GLenum pname, GLfloat *params) { get_values(CHGP_OP_GL_GET_FLOATV, pname, params, 4); }
void glGetBooleanv(GLenum pname, GLboolean *params) { get_values(CHGP_OP_GL_GET_BOOLEANV, pname, params, 1); }

void glGetShaderPrecisionFormat(GLenum shaderType, GLenum precisionType,
                                GLint *range, GLint *precision)
{
    uint8_t req[8], *rsp = NULL, *p = req;
    const uint8_t *in;
    uint32_t len = 0;
    chgp_put32(&p, shaderType);
    chgp_put32(&p, precisionType);
    if (simple_rpc(CHGP_OP_GL_SHADER_PRECISION_FORMAT, req, 8, &rsp, &len) || len < 12) {
        free(rsp);
        return;
    }
    in = rsp;
    if (range) { range[0] = (GLint)chgp_get32(&in); range[1] = (GLint)chgp_get32(&in); }
    else { chgp_get32(&in); chgp_get32(&in); }
    if (precision) *precision = (GLint)chgp_get32(&in);
    free(rsp);
}

static void vertex_attrib_fv(GLuint index, const GLfloat *values, uint32_t width)
{
    uint8_t req[28], *p = req;
    if (!values) return;
    chgp_put32(&p, width);
    chgp_put32(&p, index);
    memcpy(p, values, width * 4);
    rpc_call_noreply(CHGP_OP_GL_VERTEX_ATTRIB_FV, req, 8 + width * 4);
}

void glVertexAttrib1fv(GLuint index, const GLfloat *values) { vertex_attrib_fv(index, values, 1); }
void glVertexAttrib2fv(GLuint index, const GLfloat *values) { vertex_attrib_fv(index, values, 2); }
void glVertexAttrib3fv(GLuint index, const GLfloat *values) { vertex_attrib_fv(index, values, 3); }
void glVertexAttrib4fv(GLuint index, const GLfloat *values) { vertex_attrib_fv(index, values, 4); }

static void forward_attrib_pointer(GLuint index, GLint size, GLenum type,
                                   GLboolean normalized, GLsizei stride,
                                   const void *pointer)
{
    uint8_t req[24], *p = req;
    chgp_put32(&p, index); chgp_put32(&p, (uint32_t)size); chgp_put32(&p, type);
    chgp_put32(&p, normalized); chgp_put32(&p, (uint32_t)stride);
    chgp_put32(&p, (uint32_t)(uintptr_t)pointer);
    rpc_call_noreply(CHGP_OP_GL_VERTEX_ATTRIB_POINTER, req, 24);
}

/* Client-memory vertex arrays cannot cross the wire: a guest pointer is
   meaningless in the host process and letting Mesa dereference it crashes
   the renderer (observed as a SIGSEGV inside gallium memcpy during
   glDrawArrays, which took the whole emulator down once the server was
   embedded in QEMU). Track the attribute state and, at draw time, upload
   the exact guest memory range into a scratch VBO and re-point the
   attribute at it. The layout is copied verbatim, so the original stride
   stays valid and the draw call itself is forwarded unchanged. */

#define MAX_TRACKED_ATTRIBS 16
#define GL_STREAM_DRAW_VALUE 0x88e0u

struct client_attrib {
    int enabled;
    GLint size;
    GLenum type;
    GLboolean normalized;
    GLsizei stride;
    const void *pointer;
    GLuint vbo;     /* ARRAY_BUFFER binding captured at pointer-set time */
    GLuint scratch; /* lazily created upload VBO, host side */
};

static struct client_attrib client_attribs[MAX_TRACKED_ATTRIBS];
static GLuint scratch_element_buffer;

void chgp_generated_glEnableVertexAttribArray(GLuint index);
void chgp_generated_glDisableVertexAttribArray(GLuint index);
void chgp_generated_glDrawArrays(GLenum mode, GLint first, GLsizei count);
void chgp_generated_glDrawElements(GLenum mode, GLsizei count, GLenum type, const void *indices);

static unsigned gl_type_bytes(GLenum type)
{
    switch (type) {
    case 0x1400: case 0x1401: return 1; /* BYTE, UNSIGNED_BYTE */
    case 0x1402: case 0x1403: return 2; /* SHORT, UNSIGNED_SHORT */
    case 0x140b: return 2;              /* HALF_FLOAT */
    case 0x1404: case 0x1405: return 4; /* INT, UNSIGNED_INT */
    case 0x1406: case 0x140c: return 4; /* FLOAT, FIXED */
    default: return 0;
    }
}

void glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized,
                           GLsizei stride, const void *pointer)
{
    if (index < MAX_TRACKED_ATTRIBS) {
        struct client_attrib *a = &client_attribs[index];
        a->size = size;
        a->type = type;
        a->normalized = normalized;
        a->stride = stride;
        a->pointer = pointer;
        a->vbo = bound_array_buffer;
    }
    forward_attrib_pointer(index, size, type, normalized, stride, pointer);
}

void glEnableVertexAttribArray(GLuint index)
{
    chgp_generated_glEnableVertexAttribArray(index);
    if (index < MAX_TRACKED_ATTRIBS) client_attribs[index].enabled = 1;
}

void glDisableVertexAttribArray(GLuint index)
{
    chgp_generated_glDisableVertexAttribArray(index);
    if (index < MAX_TRACKED_ATTRIBS) client_attribs[index].enabled = 0;
}

/* Upload client-memory backing stores for the vertex range
   [base_vertex, base_vertex + count) into scratch VBOs. Returns nonzero if
   any client-memory attribute had to be fixed up. */
static int fixup_client_attribs(GLint first, GLsizei count)
{
    GLuint restore = bound_array_buffer;
    int touched = 0;
    if (count <= 0) return 0;
    for (GLuint i = 0; i < MAX_TRACKED_ATTRIBS; i++) {
        struct client_attrib *a = &client_attribs[i];
        unsigned tsz;
        size_t elem, stride, bytes;
        if (!a->enabled || a->vbo || !a->pointer) continue;
        tsz = gl_type_bytes(a->type);
        if (!tsz || a->size <= 0) continue;
        elem = (size_t)a->size * tsz;
        stride = a->stride > 0 ? (size_t)a->stride : elem;
        bytes = stride * (size_t)(first + count - 1) + elem;
        if (bytes > 64u * 1024u * 1024u) continue;
        if (!a->scratch) glGenBuffers(1, &a->scratch);
        if (!a->scratch) continue;
        glBindBuffer(GL_ARRAY_BUFFER_VALUE, a->scratch);
        glBufferData(GL_ARRAY_BUFFER_VALUE, (GLsizeiptr)bytes, a->pointer,
                     GL_STREAM_DRAW_VALUE);
        forward_attrib_pointer(i, a->size, a->type, a->normalized, a->stride, NULL);
        touched = 1;
    }
    if (touched) glBindBuffer(GL_ARRAY_BUFFER_VALUE, restore);
    return touched;
}

void glDrawArrays(GLenum mode, GLint first, GLsizei count)
{
    fixup_client_attribs(first, count);
    chgp_generated_glDrawArrays(mode, first, count);
}

void glDrawElements(GLenum mode, GLsizei count, GLenum type, const void *indices)
{
    GLsizei vertex_count = count;
    if (!bound_element_buffer && indices && count > 0) {
        /* Client-memory indices: scan for the highest referenced vertex so
           the attribute upload covers the real range, and upload the index
           list itself into a scratch element buffer. */
        GLuint max_index = 0;
        GLsizei i;
        for (i = 0; i < count; i++) {
            GLuint v = 0;
            if (type == 0x1401) v = ((const uint8_t *)indices)[i];
            else if (type == 0x1403) v = ((const uint16_t *)indices)[i];
            else if (type == 0x1405) v = ((const uint32_t *)indices)[i];
            if (v > max_index) max_index = v;
        }
        vertex_count = (GLsizei)max_index + 1;
        fixup_client_attribs(0, vertex_count);
        {
            unsigned isz = gl_type_bytes(type);
            size_t bytes = isz ? (size_t)count * isz : 0;
            if (bytes && bytes <= 64u * 1024u * 1024u) {
                GLuint restore = bound_element_buffer;
                if (!scratch_element_buffer) glGenBuffers(1, &scratch_element_buffer);
                if (scratch_element_buffer) {
                    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER_VALUE, scratch_element_buffer);
                    glBufferData(GL_ELEMENT_ARRAY_BUFFER_VALUE, (GLsizeiptr)bytes,
                                 indices, GL_STREAM_DRAW_VALUE);
                    chgp_generated_glDrawElements(mode, count, type, NULL);
                    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER_VALUE, restore);
                    return;
                }
            }
        }
    }
    fixup_client_attribs(0, vertex_count);
    chgp_generated_glDrawElements(mode, count, type, indices);
}

void glReadPixels(GLint x, GLint y, GLsizei width, GLsizei height,
                  GLenum format, GLenum type, void *pixels)
{
    uint32_t bytes = texture_data_bytes_aligned(width, height, format, type, pack_alignment);
    uint8_t req[28], *p = req;
    struct chgp_header hdr, rsp;
    uint32_t outlen, copylen, payload_len;
    int failed = 1;
    if (!pixels) return;
    chgp_put32(&p, (uint32_t)x); chgp_put32(&p, (uint32_t)y);
    chgp_put32(&p, (uint32_t)width); chgp_put32(&p, (uint32_t)height);
    chgp_put32(&p, format); chgp_put32(&p, type); chgp_put32(&p, bytes);

    pthread_mutex_lock(&rpc_lock);
    if (rpc_fd < 0) rpc_fd = connect_backend();
    if (rpc_fd >= 0) {
        hdr.magic = CHGP_MAGIC;
        hdr.opcode = CHGP_OP_GL_READ_PIXELS;
        hdr.length = sizeof(req);
        hdr.sequence = ++rpc_sequence;
        if (write_all(rpc_fd, &hdr, sizeof(hdr)) == 0 &&
            write_all(rpc_fd, req, sizeof(req)) == 0 &&
            read_all(rpc_fd, &rsp, sizeof(rsp)) == 0 &&
            rsp.magic == CHGP_MAGIC && rsp.opcode == hdr.opcode &&
            rsp.sequence == hdr.sequence && rsp.length >= 4 &&
            rsp.length <= CHGP_MAX_PAYLOAD &&
            read_all(rpc_fd, &outlen, sizeof(outlen)) == 0) {
            payload_len = rsp.length - 4;
            if (outlen > bytes) outlen = bytes;
            copylen = outlen < payload_len ? outlen : payload_len;
            if (copylen && read_all(rpc_fd, pixels, copylen) < 0)
                copylen = 0;
            payload_len -= copylen;
            while (payload_len) {
                uint8_t discard[4096];
                uint32_t chunk = payload_len < sizeof(discard) ? payload_len : sizeof(discard);
                if (read_all(rpc_fd, discard, chunk) < 0) break;
                payload_len -= chunk;
            }
            failed = payload_len != 0;
        }
    }
    if (failed && rpc_fd >= 0) {
        close(rpc_fd);
        rpc_fd = -1;
    }
    pthread_mutex_unlock(&rpc_lock);
}

static void get_active(uint32_t opcode, GLuint program, GLuint index, GLsizei bufsize,
                       GLsizei *length, GLint *size, GLenum *type, char *name)
{
    uint8_t req[12], *rsp = NULL, *p = req;
    const uint8_t *in;
    uint32_t len = 0, slen;
    chgp_put32(&p, program); chgp_put32(&p, index); chgp_put32(&p, (uint32_t)bufsize);
    if (simple_rpc(opcode, req, 12, &rsp, &len) || len < 12) {
        free(rsp);
        return;
    }
    in = rsp;
    slen = chgp_get32(&in);
    if (length) *length = (GLsizei)slen;
    if (size) *size = (GLint)chgp_get32(&in); else chgp_get32(&in);
    if (type) *type = (GLenum)chgp_get32(&in); else chgp_get32(&in);
    if (name && bufsize > 0) {
        uint32_t copy = slen + 1u < (uint32_t)bufsize ? slen + 1u : (uint32_t)bufsize;
        if (len - 12 < copy) copy = len - 12;
        memcpy(name, in, copy);
        name[(uint32_t)bufsize - 1u] = 0;
    }
    free(rsp);
}

void glGetActiveAttrib(GLuint program, GLuint index, GLsizei bufsize, GLsizei *length,
                       GLint *size, GLenum *type, char *name)
{
    get_active(CHGP_OP_GL_GET_ACTIVE_ATTRIB, program, index, bufsize, length, size, type, name);
}

void glGetActiveUniform(GLuint program, GLuint index, GLsizei bufsize, GLsizei *length,
                        GLint *size, GLenum *type, char *name)
{
    get_active(CHGP_OP_GL_GET_ACTIVE_UNIFORM, program, index, bufsize, length, size, type, name);
}

void glGetAttachedShaders(GLuint program, GLsizei maxCount, GLsizei *count, GLuint *shaders)
{
    uint8_t req[8], *rsp = NULL, *p = req;
    const uint8_t *in;
    uint32_t len = 0, n;
    chgp_put32(&p, program); chgp_put32(&p, (uint32_t)maxCount);
    if (count) *count = 0;
    if (simple_rpc(CHGP_OP_GL_GET_ATTACHED_SHADERS, req, 8, &rsp, &len) || len < 4) {
        free(rsp);
        return;
    }
    in = rsp;
    n = chgp_get32(&in);
    if (count) *count = (GLsizei)n;
    if (shaders && maxCount > 0) {
        uint32_t want = n < (uint32_t)maxCount ? n : (uint32_t)maxCount;
        for (uint32_t i = 0; i < want && len >= 8 + i * 4; i++) shaders[i] = chgp_get32(&in);
    }
    free(rsp);
}

void glGetBufferParameteriv(GLenum target, GLenum pname, GLint *params)
{
    GLuint id = buffer_binding(target);
    if (params && id && pname == GL_BUFFER_MAPPED_OES_VALUE) {
        pthread_mutex_lock(&buffer_shadow_lock);
        {
            struct buffer_shadow *shadow = buffer_shadow_find_locked(id);
            *params = shadow && shadow->mapped ? 1 : 0;
        }
        pthread_mutex_unlock(&buffer_shadow_lock);
        return;
    }
    if (params && pname == GL_BUFFER_ACCESS_OES_VALUE) {
        *params = (GLint)GL_WRITE_ONLY_OES_VALUE;
        return;
    }
    uint8_t req[8], *rsp = NULL, *p = req;
    const uint8_t *in;
    uint32_t len = 0;
    chgp_put32(&p, target); chgp_put32(&p, pname);
    if (simple_rpc(CHGP_OP_GL_GET_BUFFER_PARAMETERIV, req, 8, &rsp, &len) || len < 4) {
        free(rsp);
        return;
    }
    in = rsp;
    if (params) *params = (GLint)chgp_get32(&in);
    free(rsp);
}



void glGetShaderSource(GLuint shader, GLsizei bufsize, GLsizei *length, char *source)
{
    uint8_t req[8], *rsp = NULL, *p = req;
    const uint8_t *in;
    uint32_t len = 0, outlen;
    chgp_put32(&p, shader);
    chgp_put32(&p, (uint32_t)bufsize);
    if (length) *length = 0;
    if (simple_rpc(CHGP_OP_GL_GET_SHADER_SOURCE, req, 8, &rsp, &len) || len < 4) {
        free(rsp);
        return;
    }
    in = rsp;
    outlen = chgp_get32(&in);
    if (length) *length = (GLsizei)outlen;
    if (source && bufsize > 0) {
        uint32_t copy = outlen + 1 < (uint32_t)bufsize ? outlen + 1 : (uint32_t)bufsize;
        if (len - 4 < copy) copy = len - 4;
        memcpy(source, in, copy);
    }
    free(rsp);
}

const GLubyte *glGetStringi(GLenum name, GLuint index)
{
    static __thread char string[8192];
    uint8_t req[8], *rsp = NULL, *p = req;
    const uint8_t *in;
    uint32_t len = 0, slen;
    char *dst;
    chgp_put32(&p, name);
    chgp_put32(&p, index);
    if (simple_rpc(CHGP_OP_GL_GET_STRINGI, req, 8, &rsp, &len) || len < 4) return NULL;
    in = rsp;
    slen = chgp_get32(&in);
    if (!slen) {
        fprintf(stderr, "ch-gpu-shim: null glGetStringi %x[%u]\n", name, index);
        free(rsp);
        return (const GLubyte *)"";
    }
    if (slen > sizeof(string) || len < 4 + slen) {
        free(rsp);
        return NULL;
    }
    dst = string;
    memcpy(dst, in, slen);
    dst[slen - 1] = 0;
    free(rsp);
    return (const GLubyte *)dst;
}

static void get_tex_parameter(GLenum target, GLenum pname, void *params, int is_float)
{
    uint8_t req[8], *rsp = NULL, *p = req;
    const uint8_t *in;
    uint32_t len = 0;
    chgp_put32(&p, target);
    chgp_put32(&p, pname);
    if (simple_rpc(is_float ? CHGP_OP_GL_GET_TEX_PARAMETER_FV : CHGP_OP_GL_GET_TEX_PARAMETER_IV,
                   req, 8, &rsp, &len) || len < 4) {
        free(rsp);
        return;
    }
    in = rsp;
    if (params) memcpy(params, in, 4);
    free(rsp);
}

void glGetTexParameterfv(GLenum target, GLenum pname, GLfloat *params) { get_tex_parameter(target, pname, params, 1); }
void glGetTexParameteriv(GLenum target, GLenum pname, GLint *params) { get_tex_parameter(target, pname, params, 0); }

static void get_uniform_values(GLuint program, GLint location, void *params, int is_float)
{
    uint8_t req[8], *rsp = NULL, *p = req;
    const uint8_t *in;
    uint32_t len = 0, count;
    chgp_put32(&p, program);
    chgp_put32(&p, (uint32_t)location);
    if (simple_rpc(is_float ? CHGP_OP_GL_GET_UNIFORM_FV : CHGP_OP_GL_GET_UNIFORM_IV,
                   req, 8, &rsp, &len) || len < 4) {
        free(rsp);
        return;
    }
    in = rsp;
    count = chgp_get32(&in);
    if (count > 64) count = 64;
    if ((uint32_t)(len - 4) < count * 4) count = (len - 4) / 4;
    if (params) memcpy(params, in, count * 4);
    free(rsp);
}

void glGetUniformfv(GLuint program, GLint location, GLfloat *params) { get_uniform_values(program, location, params, 1); }
void glGetUniformiv(GLuint program, GLint location, GLint *params) { get_uniform_values(program, location, params, 0); }

static void get_vertex_attrib(GLuint index, GLenum pname, void *params, int is_float)
{
    uint8_t req[8], *rsp = NULL, *p = req;
    const uint8_t *in;
    uint32_t len = 0, count;
    chgp_put32(&p, index);
    chgp_put32(&p, pname);
    if (simple_rpc(is_float ? CHGP_OP_GL_GET_VERTEX_ATTRIB_FV : CHGP_OP_GL_GET_VERTEX_ATTRIB_IV,
                   req, 8, &rsp, &len) || len < 4) {
        free(rsp);
        return;
    }
    in = rsp;
    count = chgp_get32(&in);
    if (count > 4) count = 4;
    if ((uint32_t)(len - 4) < count * 4) count = (len - 4) / 4;
    if (params) memcpy(params, in, count * 4);
    free(rsp);
}

void glGetVertexAttribfv(GLuint index, GLenum pname, GLfloat *params) { get_vertex_attrib(index, pname, params, 1); }
void glGetVertexAttribiv(GLuint index, GLenum pname, GLint *params) { get_vertex_attrib(index, pname, params, 0); }

void glGetVertexAttribPointerv(GLuint index, GLenum pname, void **pointer)
{
    uint8_t req[8], *rsp = NULL, *p = req;
    const uint8_t *in;
    uint32_t len = 0;
    chgp_put32(&p, index);
    chgp_put32(&p, pname);
    if (pointer) *pointer = NULL;
    if (simple_rpc(CHGP_OP_GL_GET_VERTEX_ATTRIB_POINTERV, req, 8, &rsp, &len) || len < 4) {
        free(rsp);
        return;
    }
    in = rsp;
    if (pointer) *pointer = (void *)(uintptr_t)chgp_get32(&in);
    free(rsp);
}

void glCompressedTexImage2D(GLenum target, GLint level, GLenum internalformat,
                            GLsizei width, GLsizei height, GLint border,
                            GLsizei imageSize, const void *data)
{
    uint32_t bytes = imageSize > 0 ? (uint32_t)imageSize : 0;
    uint8_t *req, *p;
    if (bytes > CHGP_MAX_PAYLOAD - 32) return;
    req = malloc(32 + (data ? bytes : 0));
    if (!req) return;
    p = req;
    chgp_put32(&p, target); chgp_put32(&p, (uint32_t)level);
    chgp_put32(&p, internalformat); chgp_put32(&p, (uint32_t)width);
    chgp_put32(&p, (uint32_t)height); chgp_put32(&p, (uint32_t)border);
    chgp_put32(&p, bytes);
    if (data && bytes) {
        memcpy(p, data, bytes);
        p += bytes;
    }
    rpc_call_noreply(CHGP_OP_GL_COMPRESSED_TEX_IMAGE_2D, req, (uint32_t)(p - req));
    free(req);
}

void glCompressedTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset,
                               GLsizei width, GLsizei height, GLenum format,
                               GLsizei imageSize, const void *data)
{
    uint32_t bytes = imageSize > 0 ? (uint32_t)imageSize : 0;
    uint8_t *req, *p;
    if (!data || bytes > CHGP_MAX_PAYLOAD - 36) return;
    req = malloc(36 + bytes);
    if (!req) return;
    p = req;
    chgp_put32(&p, target); chgp_put32(&p, (uint32_t)level);
    chgp_put32(&p, (uint32_t)xoffset); chgp_put32(&p, (uint32_t)yoffset);
    chgp_put32(&p, (uint32_t)width); chgp_put32(&p, (uint32_t)height);
    chgp_put32(&p, format); chgp_put32(&p, bytes);
    memcpy(p, data, bytes);
    p += bytes;
    rpc_call_noreply(CHGP_OP_GL_COMPRESSED_TEX_SUB_IMAGE_2D, req, (uint32_t)(p - req));
    free(req);
}

/* Additional EGL 1.x entry points queried by Chromium. Object identifiers are
 * small host-side handles, so returning them verbatim preserves equality tests
 * in the guest without exposing host pointers. */
EGLBoolean eglGetConfigs(EGLDisplay display, EGLConfig *configs, EGLint config_size,
                         EGLint *num_config)
{
    uint8_t req[4], *rsp = NULL, *p = req;
    const uint8_t *in;
    uint32_t len = 0, result, count;
    (void)display;
    chgp_put32(&p, (uint32_t)config_size);
    if (simple_rpc(CHGP_OP_EGL_GET_CONFIGS, req, 4, &rsp, &len) || len < 12) return 0;
    in = rsp;
    result = chgp_get32(&in);
    egl_error_from(&in);
    count = chgp_get32(&in);
    if (configs) {
        uint32_t want = count < (uint32_t)config_size ? count : (uint32_t)config_size;
        for (uint32_t i = 0; i < want && len >= 12 + (i + 1) * 4; i++)
            configs[i] = (EGLConfig)(uintptr_t)chgp_get32(&in);
    }
    if (num_config) *num_config = (EGLint)count;
    free(rsp);
    return result ? 1 : 0;
}

static uint32_t egl_simple_handle_query(uint32_t opcode, uint32_t argument)
{
    uint8_t req[4], *rsp = NULL, *p = req;
    const uint8_t *in;
    uint32_t len = 0, result = 0;
    chgp_put32(&p, argument);
    if (!simple_rpc(opcode, req, 4, &rsp, &len) && len >= 4) {
        in = rsp;
        result = chgp_get32(&in);
    }
    free(rsp);
    return result;
}

EGLContext eglGetCurrentContext(void)
{
    return (EGLContext)(uintptr_t)egl_simple_handle_query(CHGP_OP_EGL_GET_CURRENT_CONTEXT, 0);
}

EGLDisplay eglGetCurrentDisplay(void)
{
    return (EGLDisplay)(uintptr_t)egl_simple_handle_query(CHGP_OP_EGL_GET_CURRENT_DISPLAY, 0);
}

EGLSurface eglGetCurrentSurface(EGLint readdraw)
{
    return (EGLSurface)(uintptr_t)egl_simple_handle_query(CHGP_OP_EGL_GET_CURRENT_SURFACE, (uint32_t)readdraw);
}

EGLenum eglQueryAPI(void)
{
    return (EGLenum)egl_simple_handle_query(CHGP_OP_EGL_QUERY_API, 0);
}

static EGLBoolean egl_query_object_value(uint32_t opcode, uint32_t object, EGLint attribute, EGLint *value)
{
    uint8_t req[8], *rsp = NULL, *p = req;
    const uint8_t *in;
    uint32_t len = 0, result = 0;
    chgp_put32(&p, object);
    chgp_put32(&p, (uint32_t)attribute);
    if (!simple_rpc(opcode, req, 8, &rsp, &len) && len >= 12) {
        in = rsp;
        result = chgp_get32(&in);
        egl_error_from(&in);
        if (value) *value = (EGLint)chgp_get32(&in);
    }
    free(rsp);
    return result ? 1 : 0;
}

EGLBoolean eglQueryContext(EGLDisplay display, EGLContext context, EGLint attribute, EGLint *value)
{
    (void)display;
    return egl_query_object_value(CHGP_OP_EGL_QUERY_CONTEXT, (uint32_t)(uintptr_t)context, attribute, value);
}

EGLBoolean eglQuerySurface(EGLDisplay display, EGLSurface surface, EGLint attribute, EGLint *value)
{
    (void)display;
    return egl_query_object_value(CHGP_OP_EGL_QUERY_SURFACE, (uint32_t)(uintptr_t)surface, attribute, value);
}

EGLBoolean eglSwapInterval(EGLDisplay display, EGLint interval)
{
    (void)display;
    return egl_simple_handle_query(CHGP_OP_EGL_SWAP_INTERVAL, (uint32_t)interval) ? 1 : 0;
}

EGLBoolean eglWaitClient(void)
{
    return egl_simple_handle_query(CHGP_OP_EGL_WAIT_CLIENT, 0) ? 1 : 0;
}

EGLBoolean eglWaitGL(void)
{
    return egl_simple_handle_query(CHGP_OP_EGL_WAIT_GL, 0) ? 1 : 0;
}

EGLBoolean eglWaitNative(EGLint engine)
{
    return egl_simple_handle_query(CHGP_OP_EGL_WAIT_NATIVE, (uint32_t)engine) ? 1 : 0;
}

EGLBoolean eglCopyBuffers(EGLDisplay display, EGLSurface surface, void *native_pixmap_target)
{
    uint8_t req[8], *rsp = NULL, *p = req;
    const uint8_t *in;
    uint32_t len = 0, result = 0;
    (void)display;
    chgp_put32(&p, (uint32_t)(uintptr_t)surface);
    chgp_put32(&p, (uint32_t)(uintptr_t)native_pixmap_target);
    if (!simple_rpc(CHGP_OP_EGL_COPY_BUFFERS, req, 8, &rsp, &len) && len >= 4) {
        in = rsp;
        result = chgp_get32(&in);
    }
    free(rsp);
    return result ? 1 : 0;
}

EGLBoolean eglSurfaceAttrib(EGLDisplay display, EGLSurface surface, EGLint attribute, EGLint value)
{
    uint8_t req[12], *rsp = NULL, *p = req;
    const uint8_t *in;
    uint32_t len = 0, result = 0;
    (void)display;
    chgp_put32(&p, (uint32_t)(uintptr_t)surface);
    chgp_put32(&p, (uint32_t)attribute);
    chgp_put32(&p, (uint32_t)value);
    if (!simple_rpc(CHGP_OP_EGL_SURFACE_ATTRIB, req, 12, &rsp, &len) && len >= 4) {
        in = rsp;
        result = chgp_get32(&in);
    }
    free(rsp);
    return result ? 1 : 0;
}

void *eglCreateSyncKHR(void *display, EGLenum type, const EGLint *attrib_list)
{
    uint8_t req[256], *rsp = NULL, *p = req;
    const uint8_t *in;
    uint32_t len = 0, result = 0;
    (void)display;
    chgp_put32(&p, type);
    append_attrib_list(&p, attrib_list);
    if (!simple_rpc(CHGP_OP_EGL_CREATE_SYNC_KHR, req, (uint32_t)(p - req), &rsp, &len) && len >= 4) {
        in = rsp;
        result = chgp_get32(&in);
    }
    free(rsp);
    return (void *)(uintptr_t)result;
}

EGLBoolean eglDestroySyncKHR(void *display, void *sync)
{
    (void)display;
    return egl_simple_handle_query(CHGP_OP_EGL_DESTROY_SYNC_KHR, (uint32_t)(uintptr_t)sync) ? 1 : 0;
}

EGLint eglClientWaitSyncKHR(void *display, void *sync, EGLint flags, unsigned long long timeout)
{
    uint8_t req[16], *rsp = NULL, *p = req;
    const uint8_t *in;
    uint32_t len = 0, result = 0;
    (void)display;
    chgp_put32(&p, (uint32_t)(uintptr_t)sync);
    chgp_put32(&p, (uint32_t)flags);
    chgp_put32(&p, (uint32_t)timeout);
    chgp_put32(&p, (uint32_t)(timeout >> 32));
    if (!simple_rpc(CHGP_OP_EGL_CLIENT_WAIT_SYNC_KHR, req, 16, &rsp, &len) && len >= 4) {
        in = rsp;
        result = chgp_get32(&in);
    }
    free(rsp);
    return (EGLint)result;
}

EGLBoolean eglGetSyncAttribKHR(void *display, void *sync, EGLint attribute, EGLint *value)
{
    (void)display;
    return egl_query_object_value(CHGP_OP_EGL_GET_SYNC_ATTRIB_KHR, (uint32_t)(uintptr_t)sync, attribute, value);
}



void *eglCreatePixmapSurface(void *display, void *config, void *native_pixmap, const EGLint *attrib_list)
{
    (void)display; (void)config; (void)native_pixmap; (void)attrib_list;
    thread_egl_error = EGL_BAD_PARAMETER;
    return NULL;
}

void *eglCreatePbufferFromClientBuffer(void *display, EGLenum buftype, void *buffer,
                                       void *config, const EGLint *attrib_list)
{
    (void)display; (void)buftype; (void)buffer; (void)config; (void)attrib_list;
    thread_egl_error = EGL_BAD_PARAMETER;
    return NULL;
}

EGLBoolean eglBindTexImage(void *display, void *surface, EGLint buffer)
{
    (void)display; (void)surface; (void)buffer;
    return 0;
}

EGLBoolean eglReleaseTexImage(void *display, void *surface, EGLint buffer)
{
    (void)display; (void)surface; (void)buffer;
    return 0;
}

void glShaderBinary(GLint n, const GLuint *shaders, GLenum binaryformat,
                    const void *binary, GLint length)
{
    uint8_t *req, *p;
    uint32_t bytes;
    if (n <= 0 || !shaders || length < 0 || (length && !binary)) return;
    bytes = 12u + (uint32_t)n * 4u + (uint32_t)length;
    if (bytes > CHGP_MAX_PAYLOAD) return;
    req = malloc(bytes);
    if (!req) return;
    p = req;
    chgp_put32(&p, (uint32_t)n);
    chgp_put32(&p, binaryformat);
    chgp_put32(&p, (uint32_t)length);
    for (GLint i = 0; i < n; i++) chgp_put32(&p, shaders[i]);
    if (length) memcpy(p, binary, (size_t)length);
    rpc_call_noreply(CHGP_OP_GL_SHADER_BINARY, req, bytes);
    free(req);
}

void glGetFramebufferAttachmentParameteriv(GLenum target, GLenum attachment,
                                           GLenum pname, GLint *params)
{
    uint8_t req[12], *rsp = NULL, *p = req;
    const uint8_t *in;
    uint32_t len = 0;
    chgp_put32(&p, target);
    chgp_put32(&p, attachment);
    chgp_put32(&p, pname);
    if (simple_rpc(CHGP_OP_GL_GET_FRAMEBUFFER_ATTACHMENT_PARAMETERIV, req, 12,
                   &rsp, &len) || len < 4) {
        free(rsp);
        return;
    }
    in = rsp;
    if (params) *params = (GLint)chgp_get32(&in);
    free(rsp);
}

void glGetRenderbufferParameteriv(GLenum target, GLenum pname, GLint *params)
{
    uint8_t req[8], *rsp = NULL, *p = req;
    const uint8_t *in;
    uint32_t len = 0;
    chgp_put32(&p, target);
    chgp_put32(&p, pname);
    if (simple_rpc(CHGP_OP_GL_GET_RENDERBUFFER_PARAMETERIV, req, 8,
                   &rsp, &len) || len < 4) {
        free(rsp);
        return;
    }
    in = rsp;
    if (params) *params = (GLint)chgp_get32(&in);
    free(rsp);
}

void glTexStorage2DEXT(GLenum target, GLsizei levels, GLenum internalformat,
                       GLsizei width, GLsizei height)
{
    uint8_t req[20], *p = req;
    chgp_put32(&p, target);
    chgp_put32(&p, (uint32_t)levels);
    chgp_put32(&p, internalformat);
    chgp_put32(&p, (uint32_t)width);
    chgp_put32(&p, (uint32_t)height);
    rpc_call_noreply(CHGP_OP_GL_TEX_STORAGE_2D_EXT, req, 20);
}

void *eglCreateImageKHR(void *display, void *context, EGLenum target,
                        void *buffer, const EGLint *attrib_list)
{
    uint8_t req[16 + 31 * 8], *rsp = NULL, *p = req;
    const uint8_t *in;
    uint32_t len = 0, id;
    (void)display;
    chgp_put32(&p, (uint32_t)(uintptr_t)context);
    chgp_put32(&p, target);
    chgp_put32(&p, (uint32_t)(uintptr_t)buffer);
    append_attrib_list(&p, attrib_list);
    if (simple_rpc(CHGP_OP_EGL_CREATE_IMAGE_KHR, req, (uint32_t)(p - req),
                   &rsp, &len) || len < 4) {
        free(rsp);
        return NULL;
    }
    in = rsp;
    id = chgp_get32(&in);
    free(rsp);
    return id ? (void *)(uintptr_t)id : NULL;
}

EGLBoolean eglDestroyImageKHR(void *display, void *image)
{
    uint8_t req[4], *rsp = NULL, *p = req;
    const uint8_t *in;
    uint32_t len = 0, result = 0;
    (void)display;
    chgp_put32(&p, (uint32_t)(uintptr_t)image);
    if (simple_rpc(CHGP_OP_EGL_DESTROY_IMAGE_KHR, req, 4, &rsp, &len) || len < 4) {
        free(rsp);
        return 0;
    }
    in = rsp;
    result = chgp_get32(&in);
    free(rsp);
    return (EGLBoolean)result;
}

EGLBoolean eglWaitSyncKHR(void *display, void *sync, EGLint flags)
{
    uint8_t req[8], *rsp = NULL, *p = req;
    const uint8_t *in;
    uint32_t len = 0, result = 0;
    (void)display;
    chgp_put32(&p, (uint32_t)(uintptr_t)sync);
    chgp_put32(&p, (uint32_t)flags);
    if (simple_rpc(CHGP_OP_EGL_WAIT_SYNC_KHR, req, 8, &rsp, &len) || len < 4) {
        free(rsp);
        return 0;
    }
    in = rsp;
    result = chgp_get32(&in);
    free(rsp);
    return (EGLBoolean)result;
}

EGLBoolean eglGetSyncValuesCHROMIUM(void *display, void *surface,
                                    unsigned long long *ust,
                                    unsigned long long *msc,
                                    unsigned long long *sbc)
{
    (void)display; (void)surface;
    if (ust) *ust = 0;
    if (msc) *msc = 0;
    if (sbc) *sbc = 0;
    return 0;
}

#include "generated_guest.inc"

typedef void (*chgp_proc)(void);

extern const GLubyte *glGetString(GLenum name);
extern void glClearColor(GLfloat red, GLfloat green, GLfloat blue, GLfloat alpha);
extern void glClear(GLbitfield mask);
extern void glFinish(void);

struct chgp_procmap {
    const char *name;
    chgp_proc fn;
};

void *eglGetProcAddress(const char *name)
{
    static const struct chgp_procmap map[] = {
        { "eglGetDisplay", (chgp_proc)eglGetDisplay },
        { "eglInitialize", (chgp_proc)eglInitialize },
        { "eglGetError", (chgp_proc)eglGetError },
        { "eglQueryString", (chgp_proc)eglQueryString },
        { "eglChooseConfig", (chgp_proc)eglChooseConfig },
        { "eglGetConfigAttrib", (chgp_proc)eglGetConfigAttrib },
        { "eglBindAPI", (chgp_proc)eglBindAPI },
        { "eglCreateContext", (chgp_proc)eglCreateContext },
        { "eglCreatePbufferSurface", (chgp_proc)eglCreatePbufferSurface },
        { "eglCreateWindowSurface", (chgp_proc)eglCreateWindowSurface },
        { "eglDestroySurface", (chgp_proc)eglDestroySurface },
        { "eglDestroyContext", (chgp_proc)eglDestroyContext },
        { "eglMakeCurrent", (chgp_proc)eglMakeCurrent },
        { "eglSwapBuffers", (chgp_proc)eglSwapBuffers },
        { "eglTerminate", (chgp_proc)eglTerminate },
        { "eglReleaseThread", (chgp_proc)eglReleaseThread },
        { "eglCreatePixmapSurface", (chgp_proc)eglCreatePixmapSurface },
        { "eglCreatePbufferFromClientBuffer", (chgp_proc)eglCreatePbufferFromClientBuffer },
        { "eglBindTexImage", (chgp_proc)eglBindTexImage },
        { "eglReleaseTexImage", (chgp_proc)eglReleaseTexImage },
        { "glGetString", (chgp_proc)glGetString },
        { "glClearColor", (chgp_proc)glClearColor },
        { "glClear", (chgp_proc)glClear },
        { "glFinish", (chgp_proc)glFinish },
        { "glPixelStorei", (chgp_proc)glPixelStorei },
#include "generated_procmap.inc"
        { "glGetShaderSource", (chgp_proc)glGetShaderSource },
        { "glGetStringi", (chgp_proc)glGetStringi },
        { "glGetTexParameterfv", (chgp_proc)glGetTexParameterfv },
        { "glGetTexParameteriv", (chgp_proc)glGetTexParameteriv },
        { "glGetUniformfv", (chgp_proc)glGetUniformfv },
        { "glGetUniformiv", (chgp_proc)glGetUniformiv },
        { "glGetVertexAttribfv", (chgp_proc)glGetVertexAttribfv },
        { "glGetVertexAttribiv", (chgp_proc)glGetVertexAttribiv },
        { "glGetVertexAttribPointerv", (chgp_proc)glGetVertexAttribPointerv },
        { "glShaderBinary", (chgp_proc)glShaderBinary },
        { "glGetFramebufferAttachmentParameteriv", (chgp_proc)glGetFramebufferAttachmentParameteriv },
        { "glGetRenderbufferParameteriv", (chgp_proc)glGetRenderbufferParameteriv },
        { "glTexStorage2DEXT", (chgp_proc)glTexStorage2DEXT },
        { "glCompressedTexImage2D", (chgp_proc)glCompressedTexImage2D },
        { "glCompressedTexSubImage2D", (chgp_proc)glCompressedTexSubImage2D },
        { "eglGetConfigs", (chgp_proc)eglGetConfigs },
        { "eglGetCurrentContext", (chgp_proc)eglGetCurrentContext },
        { "eglGetCurrentDisplay", (chgp_proc)eglGetCurrentDisplay },
        { "eglGetCurrentSurface", (chgp_proc)eglGetCurrentSurface },
        { "eglQueryAPI", (chgp_proc)eglQueryAPI },
        { "eglQueryContext", (chgp_proc)eglQueryContext },
        { "eglQuerySurface", (chgp_proc)eglQuerySurface },
        { "eglSwapInterval", (chgp_proc)eglSwapInterval },
        { "eglWaitClient", (chgp_proc)eglWaitClient },
        { "eglWaitGL", (chgp_proc)eglWaitGL },
        { "eglWaitNative", (chgp_proc)eglWaitNative },
        { "eglCopyBuffers", (chgp_proc)eglCopyBuffers },
        { "eglSurfaceAttrib", (chgp_proc)eglSurfaceAttrib },
        { "eglCreateSyncKHR", (chgp_proc)eglCreateSyncKHR },
        { "eglDestroySyncKHR", (chgp_proc)eglDestroySyncKHR },
        { "eglClientWaitSyncKHR", (chgp_proc)eglClientWaitSyncKHR },
        { "eglGetSyncAttribKHR", (chgp_proc)eglGetSyncAttribKHR },
        { "eglCreateImageKHR", (chgp_proc)eglCreateImageKHR },
        { "eglDestroyImageKHR", (chgp_proc)eglDestroyImageKHR },
        { "eglWaitSyncKHR", (chgp_proc)eglWaitSyncKHR },
        { "eglGetSyncValuesCHROMIUM", (chgp_proc)eglGetSyncValuesCHROMIUM },
        { "glClearDepth", (chgp_proc)glClearDepthf },
        { "glDepthRange", (chgp_proc)glDepthRangef },
        { "glGenBuffers", (chgp_proc)glGenBuffers },
        { "glGenTextures", (chgp_proc)glGenTextures },
        { "glGenFramebuffers", (chgp_proc)glGenFramebuffers },
        { "glGenRenderbuffers", (chgp_proc)glGenRenderbuffers },
        { "glDeleteBuffers", (chgp_proc)glDeleteBuffers },
        { "glDeleteTextures", (chgp_proc)glDeleteTextures },
        { "glDeleteFramebuffers", (chgp_proc)glDeleteFramebuffers },
        { "glDeleteRenderbuffers", (chgp_proc)glDeleteRenderbuffers },
        { "glBindBuffer", (chgp_proc)glBindBuffer },
        { "glBufferData", (chgp_proc)glBufferData },
        { "glBufferSubData", (chgp_proc)glBufferSubData },
        { "glMapBufferOES", (chgp_proc)glMapBufferOES },
        { "glUnmapBufferOES", (chgp_proc)glUnmapBufferOES },
        { "glGetBufferPointervOES", (chgp_proc)glGetBufferPointervOES },
        { "glMapBuffer", (chgp_proc)glMapBuffer },
        { "glUnmapBuffer", (chgp_proc)glUnmapBuffer },
        { "glMapBufferRangeEXT", (chgp_proc)glMapBufferRangeEXT },
        { "glFlushMappedBufferRangeEXT", (chgp_proc)glFlushMappedBufferRangeEXT },
        { "glMapBufferRange", (chgp_proc)glMapBufferRange },
        { "glFlushMappedBufferRange", (chgp_proc)glFlushMappedBufferRange },
        { "glGetBufferPointerv", (chgp_proc)glGetBufferPointerv },
        { "glGenVertexArraysOES", (chgp_proc)glGenVertexArraysOES },
        { "glDeleteVertexArraysOES", (chgp_proc)glDeleteVertexArraysOES },
        { "glBindVertexArrayOES", (chgp_proc)glBindVertexArrayOES },
        { "glIsVertexArrayOES", (chgp_proc)glIsVertexArrayOES },
        { "glGenVertexArrays", (chgp_proc)glGenVertexArrays },
        { "glDeleteVertexArrays", (chgp_proc)glDeleteVertexArrays },
        { "glBindVertexArray", (chgp_proc)glBindVertexArray },
        { "glIsVertexArray", (chgp_proc)glIsVertexArray },
        { "glDiscardFramebufferEXT", (chgp_proc)glDiscardFramebufferEXT },
        { "glInvalidateFramebuffer", (chgp_proc)glInvalidateFramebuffer },
        { "glInvalidateSubFramebuffer", (chgp_proc)glInvalidateSubFramebuffer },
        { "glInvalidateTexImage", (chgp_proc)glInvalidateTexImage },
        { "glInvalidateTexSubImage", (chgp_proc)glInvalidateTexSubImage },
        { "glInvalidateBufferData", (chgp_proc)glInvalidateBufferData },
        { "glInvalidateBufferSubData", (chgp_proc)glInvalidateBufferSubData },
        { "glShaderSource", (chgp_proc)glShaderSource },
        { "glGetShaderiv", (chgp_proc)glGetShaderiv },
        { "glGetProgramiv", (chgp_proc)glGetProgramiv },
        { "glGetShaderInfoLog", (chgp_proc)glGetShaderInfoLog },
        { "glGetProgramInfoLog", (chgp_proc)glGetProgramInfoLog },
        { "glGetAttribLocation", (chgp_proc)glGetAttribLocation },
        { "glGetUniformLocation", (chgp_proc)glGetUniformLocation },
        { "glBindAttribLocation", (chgp_proc)glBindAttribLocation },
        { "glUniform1fv", (chgp_proc)glUniform1fv },
        { "glUniform2fv", (chgp_proc)glUniform2fv },
        { "glUniform3fv", (chgp_proc)glUniform3fv },
        { "glUniform4fv", (chgp_proc)glUniform4fv },
        { "glUniform1iv", (chgp_proc)glUniform1iv },
        { "glUniform2iv", (chgp_proc)glUniform2iv },
        { "glUniform3iv", (chgp_proc)glUniform3iv },
        { "glUniform4iv", (chgp_proc)glUniform4iv },
        { "glUniformMatrix2fv", (chgp_proc)glUniformMatrix2fv },
        { "glUniformMatrix3fv", (chgp_proc)glUniformMatrix3fv },
        { "glUniformMatrix4fv", (chgp_proc)glUniformMatrix4fv },
        { "glTexImage2D", (chgp_proc)glTexImage2D },
        { "glTexSubImage2D", (chgp_proc)glTexSubImage2D },
        { "glTexParameterfv", (chgp_proc)glTexParameterfv },
        { "glTexParameteriv", (chgp_proc)glTexParameteriv },
        { "glGetIntegerv", (chgp_proc)glGetIntegerv },
        { "glGetFloatv", (chgp_proc)glGetFloatv },
        { "glGetBooleanv", (chgp_proc)glGetBooleanv },
        { "glGetShaderPrecisionFormat", (chgp_proc)glGetShaderPrecisionFormat },
        { "glVertexAttrib1fv", (chgp_proc)glVertexAttrib1fv },
        { "glVertexAttrib2fv", (chgp_proc)glVertexAttrib2fv },
        { "glVertexAttrib3fv", (chgp_proc)glVertexAttrib3fv },
        { "glVertexAttrib4fv", (chgp_proc)glVertexAttrib4fv },
        { "glVertexAttribPointer", (chgp_proc)glVertexAttribPointer },
        { "glReadPixels", (chgp_proc)glReadPixels },
        { "glGetActiveAttrib", (chgp_proc)glGetActiveAttrib },
        { "glGetActiveUniform", (chgp_proc)glGetActiveUniform },
        { "glGetAttachedShaders", (chgp_proc)glGetAttachedShaders },
        { "glGetBufferParameteriv", (chgp_proc)glGetBufferParameteriv },
    };
    if (!name) return NULL;
    for (unsigned i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (!strcmp(map[i].name, name)) return (void *)map[i].fn;
    }
    fprintf(stderr, "ch-gpu-shim: missing proc %s\n", name);
    return NULL;
}
