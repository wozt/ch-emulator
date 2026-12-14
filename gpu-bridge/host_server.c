#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <EGL/egl.h>
#include <GLES2/gl2.h>

#include "protocol.h"

#define MAX_OBJECTS 4096

static EGLDisplay host_display = EGL_NO_DISPLAY;
static EGLConfig configs[MAX_OBJECTS];
static EGLContext contexts[MAX_OBJECTS];
static EGLSurface surfaces[MAX_OBJECTS];
static uint32_t next_object = 1;
static pthread_mutex_t gl_lock = PTHREAD_MUTEX_INITIALIZER;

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

static uint32_t object_store(void **table, void *obj)
{
    if (!obj) return 0;
    for (uint32_t i = 1; i < MAX_OBJECTS; i++) {
        if (!table[i]) {
            table[i] = obj;
            if (i >= next_object) next_object = i + 1;
            return i;
        }
    }
    return 0;
}

static void *object_get(void **table, uint32_t id)
{
    return id && id < MAX_OBJECTS ? table[id] : NULL;
}

static int ensure_display(void)
{
    EGLint major = 0, minor = 0;
    if (host_display != EGL_NO_DISPLAY) return 1;
    host_display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (host_display == EGL_NO_DISPLAY) return 0;
    if (!eglInitialize(host_display, &major, &minor)) {
        host_display = EGL_NO_DISPLAY;
        return 0;
    }
    eglBindAPI(EGL_OPENGL_ES_API);
    fprintf(stderr, "ch-gpu-host: EGL %d.%d vendor %s\n", major, minor,
            eglQueryString(host_display, EGL_VENDOR));
    return 1;
}

static void append_u32(uint8_t **out, uint32_t v)
{
    chgp_put32(out, v);
}

static void append_error_result(uint8_t **out, uint32_t result)
{
    append_u32(out, result);
    append_u32(out, (uint32_t)eglGetError());
}

static size_t handle_request(uint32_t opcode, const uint8_t *req,
                             uint32_t req_len, uint8_t *rsp)
{
    const uint8_t *in = req;
    uint8_t *out = rsp;
    (void)req_len;

    pthread_mutex_lock(&gl_lock);
    switch (opcode) {
    case CHGP_OP_PING:
        append_u32(&out, CHGP_VERSION);
        break;
    case CHGP_OP_EGL_GET_DISPLAY:
        if (!ensure_display()) {
            append_error_result(&out, 0);
        } else {
            append_error_result(&out, 1);
        }
        break;
    case CHGP_OP_EGL_INITIALIZE: {
        EGLint major = 0, minor = 0;
        EGLBoolean ok = ensure_display() &&
                        eglInitialize(host_display, &major, &minor);
        append_error_result(&out, ok ? 1u : 0u);
        append_u32(&out, (uint32_t)major);
        append_u32(&out, (uint32_t)minor);
        break;
    }
    case CHGP_OP_EGL_QUERY_STRING: {
        uint32_t name = chgp_get32(&in);
        const char *s = ensure_display() ?
            eglQueryString(host_display, (EGLint)name) : NULL;
        uint32_t len = s ? (uint32_t)strlen(s) + 1u : 0u;
        append_error_result(&out, len);
        if (len) {
            memcpy(out, s, len);
            out += len;
        }
        break;
    }
    case CHGP_OP_EGL_CHOOSE_CONFIG: {
        uint32_t count = chgp_get32(&in);
        uint32_t max_configs = chgp_get32(&in);
        EGLint attrs[128];
        uint32_t n = count > 63 ? 63 : count;
        for (uint32_t i = 0; i < n * 2; i++) attrs[i] = (EGLint)chgp_get32(&in);
        attrs[n * 2] = EGL_NONE;
        if (!ensure_display()) {
            append_error_result(&out, 0);
            append_u32(&out, 0);
            break;
        }
        EGLConfig host_configs[64];
        EGLint num = 0;
        if (max_configs > 64) max_configs = 64;
        EGLBoolean ok = eglChooseConfig(host_display, attrs, host_configs,
                                        (EGLint)max_configs, &num);
        append_error_result(&out, ok ? 1u : 0u);
        append_u32(&out, (uint32_t)num);
        for (EGLint i = 0; ok && i < num; i++) {
            append_u32(&out, object_store((void **)configs, host_configs[i]));
        }
        break;
    }
    case CHGP_OP_EGL_BIND_API: {
        uint32_t api = chgp_get32(&in);
        EGLBoolean ok = eglBindAPI((EGLenum)api);
        append_error_result(&out, ok ? 1u : 0u);
        break;
    }
    case CHGP_OP_EGL_CREATE_CONTEXT: {
        uint32_t cfgid = chgp_get32(&in);
        uint32_t count = chgp_get32(&in);
        EGLint attrs[64];
        uint32_t n = count > 31 ? 31 : count;
        for (uint32_t i = 0; i < n * 2; i++) attrs[i] = (EGLint)chgp_get32(&in);
        attrs[n * 2] = EGL_NONE;
        EGLConfig cfg = (EGLConfig)object_get((void **)configs, cfgid);
        EGLContext ctx = ensure_display() && cfg ?
            eglCreateContext(host_display, cfg, EGL_NO_CONTEXT, attrs) : EGL_NO_CONTEXT;
        append_error_result(&out, object_store((void **)contexts, ctx));
        break;
    }
    case CHGP_OP_EGL_CREATE_PBUFFER_SURFACE: {
        uint32_t cfgid = chgp_get32(&in);
        uint32_t count = chgp_get32(&in);
        EGLint attrs[64];
        uint32_t n = count > 31 ? 31 : count;
        for (uint32_t i = 0; i < n * 2; i++) attrs[i] = (EGLint)chgp_get32(&in);
        attrs[n * 2] = EGL_NONE;
        EGLConfig cfg = (EGLConfig)object_get((void **)configs, cfgid);
        EGLSurface surf = ensure_display() && cfg ?
            eglCreatePbufferSurface(host_display, cfg, attrs) : EGL_NO_SURFACE;
        append_error_result(&out, object_store((void **)surfaces, surf));
        break;
    }
    case CHGP_OP_EGL_MAKE_CURRENT: {
        uint32_t drawid = chgp_get32(&in);
        uint32_t readid = chgp_get32(&in);
        uint32_t ctxid = chgp_get32(&in);
        EGLSurface draw = (EGLSurface)object_get((void **)surfaces, drawid);
        EGLSurface read = (EGLSurface)object_get((void **)surfaces, readid);
        EGLContext ctx = (EGLContext)object_get((void **)contexts, ctxid);
        EGLBoolean ok = ensure_display() &&
            eglMakeCurrent(host_display, draw, read, ctx);
        append_error_result(&out, ok ? 1u : 0u);
        break;
    }
    case CHGP_OP_GL_GET_STRING: {
        uint32_t name = chgp_get32(&in);
        const GLubyte *s = glGetString((GLenum)name);
        uint32_t len = s ? (uint32_t)strlen((const char *)s) + 1u : 0u;
        append_u32(&out, len);
        if (len) {
            memcpy(out, s, len);
            out += len;
        }
        break;
    }
    case CHGP_OP_GL_CLEAR_COLOR: {
        float r, g, b, a;
        memcpy(&r, in, 4); memcpy(&g, in + 4, 4);
        memcpy(&b, in + 8, 4); memcpy(&a, in + 12, 4);
        glClearColor(r, g, b, a);
        append_u32(&out, 1);
        break;
    }
    case CHGP_OP_GL_CLEAR: {
        glClear((GLbitfield)chgp_get32(&in));
        append_u32(&out, 1);
        break;
    }
    case CHGP_OP_GL_FINISH:
        glFinish();
        append_u32(&out, 1);
        break;
    default:
        append_u32(&out, 0);
        break;
    }
    pthread_mutex_unlock(&gl_lock);
    return (size_t)(out - rsp);
}

static void *client_thread(void *arg)
{
    int fd = (int)(intptr_t)arg;
    uint32_t sequence = 0;
    for (;;) {
        struct chgp_header hdr;
        if (read_all(fd, &hdr, sizeof(hdr)) < 0) break;
        if (hdr.magic != CHGP_MAGIC || hdr.length > CHGP_MAX_PAYLOAD) break;
        uint8_t *req = malloc(hdr.length ? hdr.length : 1);
        uint8_t *rsp = malloc(CHGP_MAX_PAYLOAD + sizeof(struct chgp_header));
        if (!req || !rsp) break;
        if (read_all(fd, req, hdr.length) < 0) break;
        size_t rsp_len = handle_request(hdr.opcode, req, hdr.length,
                                        rsp + sizeof(hdr));
        struct chgp_header out = {
            .magic = CHGP_MAGIC,
            .opcode = hdr.opcode,
            .length = (uint32_t)rsp_len,
            .sequence = hdr.sequence ? hdr.sequence : ++sequence,
        };
        memcpy(rsp, &out, sizeof(out));
        if (write_all(fd, rsp, sizeof(out) + rsp_len) < 0) break;
        free(req);
        free(rsp);
    }
    close(fd);
    return NULL;
}

int main(int argc, char **argv)
{
    int port = argc > 1 ? atoi(argv[1]) : CHGP_DEFAULT_PORT;
    int one = 1;
    signal(SIGPIPE, SIG_IGN);

    int server = socket(AF_INET, SOCK_STREAM, 0);
    if (server < 0) {
        perror("socket");
        return 1;
    }
    setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);
    if (bind(server, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        return 1;
    }
    if (listen(server, 8) < 0) {
        perror("listen");
        return 1;
    }
    fprintf(stderr, "ch-gpu-host: listening on port %d\n", port);
    for (;;) {
        int fd = accept(server, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR) continue;
            perror("accept");
            return 1;
        }
        pthread_t thread;
        if (pthread_create(&thread, NULL, client_thread,
                           (void *)(intptr_t)fd) == 0) {
            pthread_detach(thread);
        } else {
            close(fd);
        }
    }
}
