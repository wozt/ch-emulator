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
static int rpc_fd = -1;
static uint32_t rpc_sequence;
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
        if (getenv("CHGP_DEBUG")) fprintf(stderr, "ch-gpu-shim: connect failed\n");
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
    if (debug_enabled < 0) debug_enabled = getenv("CHGP_DEBUG") != NULL;
    if (debug_enabled) fprintf(stderr, "ch-gpu-shim: %s\n", name);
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
    static char strings[4][1024];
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
    free(rsp);
    return result ? 1 : 0;
}

const GLubyte *glGetString(GLenum name)
{
    static char strings[4][1024];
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
    if (!slen || slen > sizeof(strings[0]) || len < 4 + slen) {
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
