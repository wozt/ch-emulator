#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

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

static int connect_backend(void)
{
    const char *host = getenv("CHGP_HOST");
    const char *port_text = getenv("CHGP_PORT");
    int port = parse_port(port_text);
    if (!port) port = CHGP_DEFAULT_PORT;
    struct sockaddr_in addr;
    int fd;

    if (!host || !*host) host = "10.0.2.2";
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = inet_addr(host);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int rpc_call(uint32_t opcode, const uint8_t *payload, uint32_t len,
                    uint8_t **out, uint32_t *out_len)
{
    struct chgp_header hdr;
    struct chgp_header rsp;
    uint8_t *buf;
    int rc = -1;

    pthread_mutex_lock(&rpc_lock);
    if (rpc_fd < 0) rpc_fd = connect_backend();
    if (rpc_fd < 0) {
        fprintf(stderr, "ch-gpu-shim: connect failed\n");
        goto done;
    }
    hdr.magic = CHGP_MAGIC;
    hdr.opcode = opcode;
    hdr.length = len;
    hdr.sequence = ++rpc_sequence;
    if (write_all(rpc_fd, &hdr, sizeof(hdr)) < 0 ||
        (len && write_all(rpc_fd, payload, len) < 0) ||
        read_all(rpc_fd, &rsp, sizeof(rsp)) < 0 ||
        rsp.magic != CHGP_MAGIC || rsp.length > CHGP_MAX_PAYLOAD) {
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
    fprintf(stderr, "ch-gpu-shim: %s\n", name);
}

extern void glReadPixels(GLint x, GLint y, GLsizei width, GLsizei height,
                         GLenum format, GLenum type, void *pixels);

#define DSPF_RGB32_VALUE 0x00400c03u
#define DSPF_ARGB_VALUE  0x00418c04u

struct guest_window_surface {
    void *native;
    uint32_t width;
    uint32_t height;
    uint32_t format;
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

static void present_to_dfb_surface(struct guest_window_surface *window)
{
    void **slots;
    dfb_lock_fn lock_fn;
    dfb_unlock_fn unlock_fn;
    dfb_flip_fn flip_fn;
    uint8_t *pixels = NULL, *dst = NULL;
    uint32_t width, height, bytes;
    int pitch = 0;
    int rc;

    if (!window || !window->native) return;
    width = window->width;
    height = window->height;
    if (!width || !height || width > 4096 || height > 4096) return;
    bytes = width * height * 4u;
    if (!bytes || bytes > CHGP_MAX_PAYLOAD) return;
    pixels = malloc(bytes);
    if (!pixels) return;

    /* Mesa exposes GL_BGRA_EXT readback, which is exactly the little-endian
       memory layout of DirectFB DSPF_ARGB. Keeping this as a row copy avoids
       a per-pixel swizzle on the emulated ARM CPU. */
    glReadPixels(0, 0, (GLint)width, (GLint)height, 0x80e1, 0x1401, pixels);

    slots = (void **)window->native;
    lock_fn = (dfb_lock_fn)slots[13];
    unlock_fn = (dfb_unlock_fn)slots[15];
    flip_fn = (dfb_flip_fn)slots[16];
    if (!lock_fn || !unlock_fn || !flip_fn) {
        free(pixels);
        return;
    }
    rc = lock_fn(window->native, 2, (void **)&dst, &pitch); /* DSLF_WRITE */
    {
        static unsigned lock_log_count;
        if (lock_log_count < 8) {
            lock_log_count++;
            fprintf(stderr, "ch-gpu-shim: dfb lock rc=%d dst=%p pitch=%d %ux%u native=%p\n",
                    rc, dst, pitch, width, height, window->native);
        }
    }
    if (!rc && dst && pitch) {
        for (uint32_t y = 0; y < height; y++) {
            const uint8_t *src = pixels + (height - 1u - y) * width * 4u;
            uint8_t *out = dst + y * (uint32_t)pitch;
            memcpy(out, src, width * 4u);
        }
        {
            static unsigned present_log_count;
            if (present_log_count < 4) {
                present_log_count++;
                fprintf(stderr,
                        "ch-gpu-shim: present %ux%u pitch=%d first=%02x%02x%02x%02x mid=%02x%02x%02x%02x\n",
                        width, height, pitch,
                        pixels[0], pixels[1], pixels[2], pixels[3],
                        pixels[(height / 2) * width * 4u + (width / 2) * 4u],
                        pixels[(height / 2) * width * 4u + (width / 2) * 4u + 1u],
                        pixels[(height / 2) * width * 4u + (width / 2) * 4u + 2u],
                        pixels[(height / 2) * width * 4u + (width / 2) * 4u + 3u]);
            }
        }
        unlock_fn(window->native);
        flip_fn(window->native, NULL, 0);
    }
    free(pixels);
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
    return result ? 1 : 0;
}

const char *eglQueryString(EGLDisplay display, EGLint name)
{
    static char strings[4][8192];
    static unsigned slot;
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
    if (!slen || slen > sizeof(strings[0]) || len < 8 + slen) {
        free(rsp);
        return NULL;
    }
    dst = strings[slot++ & 3];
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
            fprintf(stderr, "ch-gpu-shim: config attr %x=%x\n",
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
    (void)display; (void)share;
    debug("eglCreateContext");
    chgp_put32(&p, (uint32_t)(uintptr_t)config);
    append_attrib_list(&p, attrs);
    if (rpc_call(CHGP_OP_EGL_CREATE_CONTEXT, req, (uint32_t)(p - req), &rsp, &len) || len < 8) {
        thread_egl_error = EGL_BAD_ALLOC;
        return NULL;
    }
    in = rsp;
    result = chgp_get32(&in);
    egl_error_from(&in);
    fprintf(stderr, "ch-gpu-shim: context id=%x err=%x\n", result, thread_egl_error);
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
    fprintf(stderr, "ch-gpu-shim: eglMakeCurrent result=%u err=%x draw=%x read=%x ctx=%x\n",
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
            window_surfaces[id].native = NULL;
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
        if (count <= 2 || (count && !(count % 60))) {
            fprintf(stderr, "ch-gpu-shim: swap id=%u count=%u native=%p\n", id, count,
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
            present_to_dfb_surface(&window_surfaces[id]);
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
    return 1;
}

const GLubyte *glGetString(GLenum name)
{
    static char strings[4][8192];
    static unsigned slot;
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
    fprintf(stderr, "ch-gpu-shim: glGetString %x len=%u rpc_len=%u\n", name, slen, len);
    if (!slen) {
        fprintf(stderr, "ch-gpu-shim: null glGetString %x\n", name);
        free(rsp);
        return (const GLubyte *)"";
    }
    if (slen > sizeof(strings[0]) || len < 4 + slen) {
        free(rsp);
        return NULL;
    }
    dst = strings[slot++ & 3];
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
#define CHGP_KIND_BUFFER 0u
#define CHGP_KIND_TEXTURE 1u
#define CHGP_KIND_FRAMEBUFFER 2u
#define CHGP_KIND_RENDERBUFFER 3u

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
    uint8_t *req, *rsp = NULL, *p;
    uint32_t len = 0;
    if (!objects || n <= 0) return;
    req = malloc(8 + (size_t)n * 4);
    if (!req) return;
    p = req;
    chgp_put32(&p, kind);
    chgp_put32(&p, (uint32_t)n);
    for (GLsizei i = 0; i < n; i++) chgp_put32(&p, objects[i]);
    simple_rpc(CHGP_OP_GL_DELETE_OBJECTS, req, (uint32_t)(p - req), &rsp, &len);
    free(req);
    free(rsp);
}

void glGenBuffers(GLsizei n, GLuint *buffers) { gen_objects(CHGP_KIND_BUFFER, n, buffers); }
void glGenTextures(GLsizei n, GLuint *textures) { gen_objects(CHGP_KIND_TEXTURE, n, textures); }
void glGenFramebuffers(GLsizei n, GLuint *framebuffers) { gen_objects(CHGP_KIND_FRAMEBUFFER, n, framebuffers); }
void glGenRenderbuffers(GLsizei n, GLuint *renderbuffers) { gen_objects(CHGP_KIND_RENDERBUFFER, n, renderbuffers); }
void glDeleteBuffers(GLsizei n, const GLuint *buffers) { delete_objects(CHGP_KIND_BUFFER, n, buffers); }
void glDeleteTextures(GLsizei n, const GLuint *textures) { delete_objects(CHGP_KIND_TEXTURE, n, textures); }
void glDeleteFramebuffers(GLsizei n, const GLuint *framebuffers) { delete_objects(CHGP_KIND_FRAMEBUFFER, n, framebuffers); }
void glDeleteRenderbuffers(GLsizei n, const GLuint *renderbuffers) { delete_objects(CHGP_KIND_RENDERBUFFER, n, renderbuffers); }

void glBufferData(GLenum target, GLsizeiptr size, const void *data, GLenum usage)
{
    uint32_t bytes = size > 0 ? (uint32_t)size : 0;
    uint8_t *req, *rsp = NULL, *p;
    uint32_t len = 0;
    if (bytes > CHGP_MAX_PAYLOAD - 20) return;
    req = malloc(20 + bytes);
    if (!req) return;
    p = req;
    chgp_put32(&p, target);
    chgp_put32(&p, bytes);
    chgp_put32(&p, usage);
    chgp_put32(&p, data ? bytes : 0);
    if (data && bytes) memcpy(p, data, bytes);
    p += bytes;
    simple_rpc(CHGP_OP_GL_BUFFER_DATA, req, (uint32_t)(p - req), &rsp, &len);
    free(req);
    free(rsp);
}

void glBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const void *data)
{
    uint32_t bytes = size > 0 ? (uint32_t)size : 0;
    uint8_t *req, *rsp = NULL, *p;
    uint32_t len = 0;
    if (!data || !bytes || bytes > CHGP_MAX_PAYLOAD - 16) return;
    req = malloc(16 + bytes);
    if (!req) return;
    p = req;
    chgp_put32(&p, target);
    chgp_put32(&p, (uint32_t)offset);
    chgp_put32(&p, bytes);
    memcpy(p, data, bytes);
    p += bytes;
    simple_rpc(CHGP_OP_GL_BUFFER_SUB_DATA, req, (uint32_t)(p - req), &rsp, &len);
    free(req);
    free(rsp);
}

void glShaderSource(GLuint shader, GLsizei count, const char * const *strings, const GLint *lengths)
{
    uint32_t total = 8;
    uint8_t *req, *rsp = NULL, *p;
    uint32_t len = 0;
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
    simple_rpc(CHGP_OP_GL_SHADER_SOURCE, req, (uint32_t)(p - req), &rsp, &len);
    free(req);
    free(rsp);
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
    uint32_t slen, len = 0;
    uint8_t *req, *rsp = NULL, *p;
    if (!name) return;
    slen = (uint32_t)strlen(name) + 1;
    req = malloc(12 + slen);
    if (!req) return;
    p = req;
    chgp_put32(&p, program);
    chgp_put32(&p, index);
    chgp_put32(&p, slen);
    memcpy(p, name, slen);
    simple_rpc(CHGP_OP_GL_BIND_ATTRIB_LOCATION, req, 12 + slen, &rsp, &len);
    free(req);
    free(rsp);
}

static void uniform_vector(GLint location, GLsizei count, const void *values,
                           uint32_t width, uint32_t is_float)
{
    uint32_t elems, len = 0;
    uint8_t *req, *rsp = NULL, *p;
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
    simple_rpc(is_float ? CHGP_OP_GL_UNIFORM_FV : CHGP_OP_GL_UNIFORM_IV,
               req, (uint32_t)(p - req), &rsp, &len);
    free(req);
    free(rsp);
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
    uint32_t elems, len = 0;
    uint8_t *req, *rsp = NULL, *p;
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
    simple_rpc(CHGP_OP_GL_UNIFORM_MATRIX_FV, req, (uint32_t)(p - req), &rsp, &len);
    free(req);
    free(rsp);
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
    case 0x1406: bytes = channels * 4; break; /* FLOAT */
    default: bytes = channels; break;
    }
    return bytes * (uint32_t)(width > 0 ? width : 0);
}

static uint32_t texture_data_bytes(GLsizei width, GLsizei height, GLenum format, GLenum type)
{
    uint32_t row = texture_row_bytes(width, format, type);
    uint32_t aligned = (row + 3u) & ~3u;
    return aligned * (uint32_t)(height > 0 ? height : 0);
}

void glTexImage2D(GLenum target, GLint level, GLint internalformat, GLsizei width,
                  GLsizei height, GLint border, GLenum format, GLenum type, const void *pixels)
{
    uint32_t bytes = texture_data_bytes(width, height, format, type);
    uint8_t *req, *rsp = NULL, *p;
    uint32_t len = 0;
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
    simple_rpc(CHGP_OP_GL_TEX_IMAGE_2D, req, (uint32_t)(p - req), &rsp, &len);
    free(req);
    free(rsp);
}

void glTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset,
                     GLsizei width, GLsizei height, GLenum format, GLenum type,
                     const void *pixels)
{
    uint32_t bytes = texture_data_bytes(width, height, format, type);
    uint8_t *req, *rsp = NULL, *p;
    uint32_t len = 0;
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
    simple_rpc(CHGP_OP_GL_TEX_SUB_IMAGE_2D, req, (uint32_t)(p - req), &rsp, &len);
    free(req);
    free(rsp);
}

static void tex_parameter_values(GLenum target, GLenum pname, const void *params, int is_float)
{
    uint8_t req[16], *rsp = NULL, *p = req;
    uint32_t len = 0;
    if (!params) return;
    chgp_put32(&p, target);
    chgp_put32(&p, pname);
    chgp_put32(&p, 1);
    memcpy(p, params, 4);
    simple_rpc(is_float ? CHGP_OP_GL_TEX_PARAMETER_FV : CHGP_OP_GL_TEX_PARAMETER_IV,
               req, 16, &rsp, &len);
    free(rsp);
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
    uint8_t req[28], *rsp = NULL, *p = req;
    uint32_t len = 0;
    if (!values) return;
    chgp_put32(&p, width);
    chgp_put32(&p, index);
    memcpy(p, values, width * 4);
    simple_rpc(CHGP_OP_GL_VERTEX_ATTRIB_FV, req, 8 + width * 4, &rsp, &len);
    free(rsp);
}

void glVertexAttrib1fv(GLuint index, const GLfloat *values) { vertex_attrib_fv(index, values, 1); }
void glVertexAttrib2fv(GLuint index, const GLfloat *values) { vertex_attrib_fv(index, values, 2); }
void glVertexAttrib3fv(GLuint index, const GLfloat *values) { vertex_attrib_fv(index, values, 3); }
void glVertexAttrib4fv(GLuint index, const GLfloat *values) { vertex_attrib_fv(index, values, 4); }

void glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized,
                           GLsizei stride, const void *pointer)
{
    uint8_t req[24], *rsp = NULL, *p = req;
    uint32_t len = 0;
    chgp_put32(&p, index); chgp_put32(&p, (uint32_t)size); chgp_put32(&p, type);
    chgp_put32(&p, normalized); chgp_put32(&p, (uint32_t)stride);
    chgp_put32(&p, (uint32_t)(uintptr_t)pointer);
    simple_rpc(CHGP_OP_GL_VERTEX_ATTRIB_POINTER, req, 24, &rsp, &len);
    free(rsp);
}

void glReadPixels(GLint x, GLint y, GLsizei width, GLsizei height,
                  GLenum format, GLenum type, void *pixels)
{
    uint32_t bytes = texture_data_bytes(width, height, format, type);
    uint8_t req[28], *rsp = NULL, *p = req;
    const uint8_t *in;
    uint32_t len = 0, outlen;
    if (!pixels) return;
    chgp_put32(&p, (uint32_t)x); chgp_put32(&p, (uint32_t)y);
    chgp_put32(&p, (uint32_t)width); chgp_put32(&p, (uint32_t)height);
    chgp_put32(&p, format); chgp_put32(&p, type); chgp_put32(&p, bytes);
    if (simple_rpc(CHGP_OP_GL_READ_PIXELS, req, 28, &rsp, &len) || len < 4) {
        free(rsp);
        return;
    }
    in = rsp;
    outlen = chgp_get32(&in);
    if (outlen > bytes) outlen = bytes;
    if (outlen > len - 4) outlen = len - 4;
    memcpy(pixels, in, outlen);
    free(rsp);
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
        uint32_t copy = slen < (uint32_t)bufsize ? slen : (uint32_t)bufsize;
        if (len - 12 < copy) copy = len - 12;
        memcpy(name, in, copy);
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
    static char strings[4][8192];
    static unsigned slot;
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
    if (slen > sizeof(strings[0]) || len < 4 + slen) {
        free(rsp);
        return NULL;
    }
    dst = strings[slot++ & 3];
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

static uint32_t vertex_attrib_query_count(GLenum pname)
{
    return pname == 0x8626 ? 4 : 1; /* GL_CURRENT_VERTEX_ATTRIB */
}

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
    uint8_t *req, *rsp = NULL, *p;
    uint32_t len = 0;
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
    simple_rpc(CHGP_OP_GL_COMPRESSED_TEX_IMAGE_2D, req, (uint32_t)(p - req), &rsp, &len);
    free(req);
    free(rsp);
}

void glCompressedTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset,
                               GLsizei width, GLsizei height, GLenum format,
                               GLsizei imageSize, const void *data)
{
    uint32_t bytes = imageSize > 0 ? (uint32_t)imageSize : 0;
    uint8_t *req, *rsp = NULL, *p;
    uint32_t len = 0;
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
    simple_rpc(CHGP_OP_GL_COMPRESSED_TEX_SUB_IMAGE_2D, req, (uint32_t)(p - req), &rsp, &len);
    free(req);
    free(rsp);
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
    uint8_t *req, *rsp = NULL, *p;
    uint32_t len = 0, bytes;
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
    simple_rpc(CHGP_OP_GL_SHADER_BINARY, req, bytes, &rsp, &len);
    free(req);
    free(rsp);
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
    uint8_t req[20], *rsp = NULL, *p = req;
    uint32_t len = 0;
    chgp_put32(&p, target);
    chgp_put32(&p, (uint32_t)levels);
    chgp_put32(&p, internalformat);
    chgp_put32(&p, (uint32_t)width);
    chgp_put32(&p, (uint32_t)height);
    simple_rpc(CHGP_OP_GL_TEX_STORAGE_2D_EXT, req, 20, &rsp, &len);
    free(rsp);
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
        { "glBufferData", (chgp_proc)glBufferData },
        { "glBufferSubData", (chgp_proc)glBufferSubData },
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
