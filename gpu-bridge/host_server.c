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
#include <time.h>
#include <unistd.h>

#include <EGL/egl.h>
#include <GLES2/gl2.h>

extern const GLubyte *glGetStringi(GLenum name, GLuint index);
extern void glTexStorage2D(GLenum target, GLsizei levels, GLenum internalformat,
                           GLsizei width, GLsizei height);

#include "protocol.h"
#include "generated_ops.h"

#define MAX_OBJECTS 4096

static EGLDisplay host_display = EGL_NO_DISPLAY;
static EGLConfig configs[MAX_OBJECTS];
static EGLContext contexts[MAX_OBJECTS];
static EGLSurface surfaces[MAX_OBJECTS];
static EGLSync syncs[MAX_OBJECTS];
static EGLImage images[MAX_OBJECTS];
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

static void object_clear(void **table, uint32_t id)
{
    if (id && id < MAX_OBJECTS) table[id] = NULL;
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

#include "generated_host.inc"


static uint32_t object_find(void **table, void *obj)
{
    if (!obj) return 0;
    for (uint32_t i = 1; i < MAX_OBJECTS; i++) {
        if (table[i] == obj) return i;
    }
    return 0;
}

static int uniform_value_components(GLuint program, GLint location)
{
    GLint uniform_count = 0;
    glGetProgramiv(program, GL_ACTIVE_UNIFORMS, &uniform_count);
    for (GLint i = 0; i < uniform_count && i < 512; i++) {
        char name[256] = {0};
        GLsizei length = 0;
        GLint size = 0;
        GLenum type = 0;
        glGetActiveUniform(program, (GLuint)i, (GLsizei)sizeof(name) - 1,
                           &length, &size, &type, name);
        GLint loc = glGetUniformLocation(program, name);
        if (loc != location && length > 3) {
            char *bracket = strchr(name, '[');
            if (bracket) {
                *bracket = 0;
                loc = glGetUniformLocation(program, name);
            }
        }
        if (loc == location) {
            int components = 1;
            switch (type) {
            case GL_FLOAT_VEC2: case GL_INT_VEC2: case GL_BOOL_VEC2: components = 2; break;
            case GL_FLOAT_VEC3: case GL_INT_VEC3: case GL_BOOL_VEC3: components = 3; break;
            case GL_FLOAT_VEC4: case GL_INT_VEC4: case GL_BOOL_VEC4: components = 4; break;
            case GL_FLOAT_MAT2: components = 4; break;
            case GL_FLOAT_MAT3: components = 9; break;
            case GL_FLOAT_MAT4: components = 16; break;
            default: components = 1; break;
            }
            if (size < 1) size = 1;
            return components * size;
        }
    }
    return 1;
}

static size_t handle_request(uint32_t opcode, const uint8_t *req,
                             uint32_t req_len, uint8_t *rsp)
{
    const uint8_t *in = req;
    uint8_t *out = rsp;
    static uint8_t seen[4096];
    static uint64_t op_counts[4096];
    static uint64_t op_req_bytes[4096];
    static uint64_t readpixel_bytes;
    static time_t last_stats;
    (void)req_len;

    pthread_mutex_lock(&gl_lock);
    if (opcode < sizeof(seen)) {
        op_counts[opcode]++;
        op_req_bytes[opcode] += req_len;
        if (!seen[opcode]) {
            seen[opcode] = 1;
            fprintf(stderr, "ch-gpu-host: first opcode %u len=%u\n", opcode, req_len);
        }
        if (opcode == CHGP_OP_GL_READ_PIXELS && req_len >= 28) {
            uint32_t pixbytes = (uint32_t)req[24] | ((uint32_t)req[25] << 8) |
                                ((uint32_t)req[26] << 16) | ((uint32_t)req[27] << 24);
            uint32_t w = (uint32_t)req[8] | ((uint32_t)req[9] << 8) |
                         ((uint32_t)req[10] << 16) | ((uint32_t)req[11] << 24);
            uint32_t h = (uint32_t)req[12] | ((uint32_t)req[13] << 8) |
                         ((uint32_t)req[14] << 16) | ((uint32_t)req[15] << 24);
            readpixel_bytes += pixbytes;
            if (op_counts[opcode] <= 8 || !(op_counts[opcode] % 60))
                fprintf(stderr, "ch-gpu-host: readpix count=%llu %ux%u bytes=%u\n",
                        (unsigned long long)op_counts[opcode], w, h, pixbytes);
        }
        time_t now = time(NULL);
        if (now - last_stats >= 5) {
            last_stats = now;
            fprintf(stderr,
                    "ch-gpu-host: stats eglswap=%llu drawA=%llu drawE=%llu readpix=%llu bufdata=%llu teximg=%llu texsub=%llu compile=%llu link=%llu useprog=%llu rpbytes=%llu\n",
                    (unsigned long long)op_counts[CHGP_OP_EGL_SWAP_BUFFERS],
                    (unsigned long long)op_counts[CHGP_OP_GLDRAWARRAYS],
                    (unsigned long long)op_counts[CHGP_OP_GLDRAWELEMENTS],
                    (unsigned long long)op_counts[CHGP_OP_GL_READ_PIXELS],
                    (unsigned long long)op_counts[CHGP_OP_GL_BUFFER_DATA],
                    (unsigned long long)op_counts[CHGP_OP_GL_TEX_IMAGE_2D],
                    (unsigned long long)op_counts[CHGP_OP_GL_TEX_SUB_IMAGE_2D],
                    (unsigned long long)op_counts[CHGP_OP_GLCOMPILESHADER],
                    (unsigned long long)op_counts[CHGP_OP_GLLINKPROGRAM],
                    (unsigned long long)op_counts[CHGP_OP_GLUSEPROGRAM],
                    (unsigned long long)readpixel_bytes);
        }
    }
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
        EGLint query_size = max_configs ? (EGLint)max_configs : 64;
        EGLBoolean ok = eglChooseConfig(host_display, attrs, host_configs,
                                        query_size, &num);
        fprintf(stderr, "ch-gpu-host: choose count=%u max=%u ok=%d num=%d err=%x attrs=",
                count, max_configs, (int)ok, (int)num, (unsigned)eglGetError());
        for (uint32_t i = 0; i < n; i++)
            fprintf(stderr, "[%x=%x]", (unsigned)attrs[i * 2], (unsigned)attrs[i * 2 + 1]);
        fprintf(stderr, "\n");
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
        fprintf(stderr, "ch-gpu-host: makecurrent ok=%d err=%x surf=%u/%u ctx=%u host=%p/%p\n",
                (int)ok, (unsigned)eglGetError(), drawid, readid, ctxid,
                (void *)draw, (void *)ctx);
        append_error_result(&out, ok ? 1u : 0u);
        break;
    }
    case CHGP_OP_EGL_GET_CONFIG_ATTRIB: {
        uint32_t cfgid = chgp_get32(&in);
        uint32_t name = chgp_get32(&in);
        EGLint value = 0;
        EGLConfig cfg = (EGLConfig)object_get((void **)configs, cfgid);
        EGLBoolean ok = ensure_display() && cfg &&
            eglGetConfigAttrib(host_display, cfg, (EGLint)name, &value);
        append_error_result(&out, ok ? 1u : 0u);
        append_u32(&out, (uint32_t)value);
        break;
    }
    case CHGP_OP_EGL_CREATE_WINDOW_SURFACE: {
        uint32_t cfgid = chgp_get32(&in);
        uint32_t width = chgp_get32(&in);
        uint32_t height = chgp_get32(&in);
        EGLint attrs[] = {
            EGL_WIDTH, (EGLint)width,
            EGL_HEIGHT, (EGLint)height,
            EGL_NONE
        };
        EGLConfig cfg = (EGLConfig)object_get((void **)configs, cfgid);
        /* Presentation is not wired to DirectFB yet. Use a host pbuffer with
         * the same dimensions so command execution and readback can already
         * be developed against the real renderer. */
        EGLSurface surf = ensure_display() && cfg ?
            eglCreatePbufferSurface(host_display, cfg, attrs) : EGL_NO_SURFACE;
        append_error_result(&out, object_store((void **)surfaces, surf));
        break;
    }
    case CHGP_OP_EGL_DESTROY_SURFACE: {
        uint32_t id = chgp_get32(&in);
        EGLSurface surf = (EGLSurface)object_get((void **)surfaces, id);
        EGLBoolean ok = ensure_display() && surf &&
            eglDestroySurface(host_display, surf);
        if (ok) object_clear((void **)surfaces, id);
        append_error_result(&out, ok ? 1u : 0u);
        break;
    }
    case CHGP_OP_EGL_DESTROY_CONTEXT: {
        uint32_t id = chgp_get32(&in);
        EGLContext ctx = (EGLContext)object_get((void **)contexts, id);
        EGLBoolean ok = ensure_display() && ctx &&
            eglDestroyContext(host_display, ctx);
        if (ok) object_clear((void **)contexts, id);
        append_error_result(&out, ok ? 1u : 0u);
        break;
    }
    case CHGP_OP_EGL_SWAP_BUFFERS: {
        uint32_t id = chgp_get32(&in);
        EGLSurface surf = (EGLSurface)object_get((void **)surfaces, id);
        EGLBoolean ok = ensure_display() && surf &&
            eglSwapBuffers(host_display, surf);
        append_error_result(&out, ok ? 1u : 0u);
        break;
    }
    case CHGP_OP_EGL_TERMINATE:
        /* Keep the process-global host display alive for subsequent clients. */
        append_error_result(&out, 1u);
        break;
    case CHGP_OP_GL_GET_STRING: {
        uint32_t name = chgp_get32(&in);
        const GLubyte *s = glGetString((GLenum)name);
        if ((GLenum)name == GL_VERSION)
            s = (const GLubyte *)"OpenGL ES 2.0 (ch-gpu-bridge)";
        else if ((GLenum)name == GL_SHADING_LANGUAGE_VERSION)
            s = (const GLubyte *)"OpenGL ES GLSL ES 1.00";
        else if ((GLenum)name == GL_EXTENSIONS)
            s = (const GLubyte *)"GL_EXT_blend_minmax GL_EXT_multi_draw_arrays GL_OES_compressed_ETC1_RGB8_texture GL_OES_depth24 GL_OES_element_index_uint GL_OES_fbo_render_mipmap GL_OES_rgb8_rgba8 GL_OES_standard_derivatives GL_OES_stencil8 GL_OES_texture_npot GL_OES_vertex_half_float GL_EXT_texture_format_BGRA8888 GL_EXT_read_format_bgra GL_OES_texture_float GL_OES_texture_half_float GL_OES_texture_half_float_linear GL_EXT_texture_storage GL_OES_surfaceless_context";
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

    case CHGP_OP_GL_SHADER_SOURCE: {
        GLuint shader = chgp_get32(&in);
        uint32_t count = chgp_get32(&in);
        if (count > 1024) {
            append_u32(&out, 0);
            break;
        }
        const char **strings = calloc(count, sizeof(*strings));
        GLint *lengths = calloc(count, sizeof(*lengths));
        char **copies = calloc(count, sizeof(*copies));
        int valid = strings && lengths && copies;
        for (uint32_t i = 0; valid && i < count; i++) {
            uint32_t slen = chgp_get32(&in);
            if (slen > CHGP_MAX_PAYLOAD || (uint32_t)(req + req_len - in) < slen) {
                valid = 0;
                break;
            }
            copies[i] = malloc(slen + 1);
            if (!copies[i]) {
                valid = 0;
                break;
            }
            memcpy(copies[i], in, slen);
            copies[i][slen] = 0;
            in += slen;
            strings[i] = copies[i];
            lengths[i] = (GLint)slen;
        }
        if (valid) glShaderSource(shader, (GLsizei)count, strings, lengths);
        for (uint32_t i = 0; i < count; i++) free(copies ? copies[i] : NULL);
        free(strings); free(lengths); free(copies);
        append_u32(&out, valid ? 1u : 0u);
        break;
    }
    case CHGP_OP_GL_GET_SHADERIV:
    case CHGP_OP_GL_GET_PROGRAMIV: {
        GLuint object = chgp_get32(&in);
        GLenum pname = chgp_get32(&in);
        GLint value = 0;
        if (opcode == CHGP_OP_GL_GET_SHADERIV) glGetShaderiv(object, pname, &value);
        else glGetProgramiv(object, pname, &value);
        append_u32(&out, (uint32_t)value);
        break;
    }
    case CHGP_OP_GL_GET_SHADER_INFO_LOG:
    case CHGP_OP_GL_GET_PROGRAM_INFO_LOG: {
        GLuint object = chgp_get32(&in);
        uint32_t bufsize = chgp_get32(&in);
        char *log;
        GLsizei actual = 0;
        if (!bufsize) bufsize = 4096;
        if (bufsize > 65536) bufsize = 65536;
        log = calloc(bufsize + 1, 1);
        if (!log) {
            append_u32(&out, 0);
            break;
        }
        if (opcode == CHGP_OP_GL_GET_SHADER_INFO_LOG)
            glGetShaderInfoLog(object, (GLsizei)bufsize, &actual, log);
        else
            glGetProgramInfoLog(object, (GLsizei)bufsize, &actual, log);
        uint32_t slen = actual > 0 ? (uint32_t)actual : 0;
        append_u32(&out, slen);
        if (slen) {
            memcpy(out, log, slen);
            out += slen;
        }
        free(log);
        break;
    }
    case CHGP_OP_GL_GET_ATTRIB_LOCATION:
    case CHGP_OP_GL_GET_UNIFORM_LOCATION: {
        GLuint program = chgp_get32(&in);
        uint32_t slen = chgp_get32(&in);
        GLint result = -1;
        if (slen && slen < 4096 && (uint32_t)(req + req_len - in) >= slen) {
            char *name = malloc(slen + 1);
            if (name) {
                memcpy(name, in, slen);
                name[slen] = 0;
                if (opcode == CHGP_OP_GL_GET_ATTRIB_LOCATION)
                    result = glGetAttribLocation(program, name);
                else
                    result = glGetUniformLocation(program, name);
                free(name);
            }
        }
        append_u32(&out, (uint32_t)result);
        break;
    }
    case CHGP_OP_GL_BIND_ATTRIB_LOCATION: {
        GLuint program = chgp_get32(&in);
        GLuint index = chgp_get32(&in);
        uint32_t slen = chgp_get32(&in);
        if (slen && slen < 4096 && (uint32_t)(req + req_len - in) >= slen) {
            char *name = malloc(slen + 1);
            if (name) {
                memcpy(name, in, slen);
                name[slen] = 0;
                glBindAttribLocation(program, index, name);
                free(name);
            }
        }
        append_u32(&out, 1);
        break;
    }
    case CHGP_OP_GL_UNIFORM_FV:
    case CHGP_OP_GL_UNIFORM_IV: {
        uint32_t width = chgp_get32(&in);
        uint32_t is_float = chgp_get32(&in);
        GLint location = (GLint)chgp_get32(&in);
        GLsizei count = (GLsizei)chgp_get32(&in);
        uint32_t elems = (uint32_t)count * width;
        if (width < 1 || width > 4 || count < 0 ||
            (uint32_t)(req + req_len - in) < elems * 4) {
            append_u32(&out, 0);
            break;
        }
        if (opcode == CHGP_OP_GL_UNIFORM_FV) {
            const GLfloat *v = (const GLfloat *)in;
            if (width == 1) glUniform1fv(location, count, v);
            else if (width == 2) glUniform2fv(location, count, v);
            else if (width == 3) glUniform3fv(location, count, v);
            else glUniform4fv(location, count, v);
        } else {
            const GLint *v = (const GLint *)in;
            if (width == 1) glUniform1iv(location, count, v);
            else if (width == 2) glUniform2iv(location, count, v);
            else if (width == 3) glUniform3iv(location, count, v);
            else glUniform4iv(location, count, v);
        }
        append_u32(&out, 1);
        break;
    }
    case CHGP_OP_GL_UNIFORM_MATRIX_FV: {
        uint32_t dimension = chgp_get32(&in);
        GLint location = (GLint)chgp_get32(&in);
        GLsizei count = (GLsizei)chgp_get32(&in);
        GLboolean transpose = (GLboolean)chgp_get32(&in);
        uint32_t elems = (uint32_t)count * dimension * dimension;
        if (dimension < 2 || dimension > 4 || count < 0 ||
            (uint32_t)(req + req_len - in) < elems * 4) {
            append_u32(&out, 0);
            break;
        }
        const GLfloat *v = (const GLfloat *)in;
        if (dimension == 2) glUniformMatrix2fv(location, count, transpose, v);
        else if (dimension == 3) glUniformMatrix3fv(location, count, transpose, v);
        else glUniformMatrix4fv(location, count, transpose, v);
        append_u32(&out, 1);
        break;
    }
    case CHGP_OP_GL_GEN_OBJECTS: {
        uint32_t kind = chgp_get32(&in);
        GLsizei n = (GLsizei)chgp_get32(&in);
        if (n < 0 || n > 4096) n = 0;
        GLuint *objects = calloc((size_t)n + 1, sizeof(*objects));
        if (objects && n) {
            if (kind == 0) glGenBuffers(n, objects);
            else if (kind == 1) glGenTextures(n, objects);
            else if (kind == 2) glGenFramebuffers(n, objects);
            else glGenRenderbuffers(n, objects);
        }
        append_u32(&out, (uint32_t)n);
        for (GLsizei i = 0; i < n; i++) append_u32(&out, objects[i]);
        free(objects);
        break;
    }
    case CHGP_OP_GL_DELETE_OBJECTS: {
        uint32_t kind = chgp_get32(&in);
        GLsizei n = (GLsizei)chgp_get32(&in);
        if (n >= 0 && n <= 4096 && (uint32_t)(req + req_len - in) >= (uint32_t)n * 4) {
            GLuint *objects = calloc((size_t)n + 1, sizeof(*objects));
            for (GLsizei i = 0; objects && i < n; i++) objects[i] = chgp_get32(&in);
            if (objects) {
                if (kind == 0) glDeleteBuffers(n, objects);
                else if (kind == 1) glDeleteTextures(n, objects);
                else if (kind == 2) glDeleteFramebuffers(n, objects);
                else glDeleteRenderbuffers(n, objects);
                free(objects);
            }
        }
        append_u32(&out, 1);
        break;
    }
    case CHGP_OP_GL_BUFFER_DATA: {
        GLenum target = chgp_get32(&in);
        uint32_t size = chgp_get32(&in);
        GLenum usage = chgp_get32(&in);
        uint32_t present = chgp_get32(&in);
        const void *data = NULL;
        if (present && (uint32_t)(req + req_len - in) >= present) {
            data = in;
        }
        glBufferData(target, (GLsizeiptr)size, data, usage);
        append_u32(&out, 1);
        break;
    }
    case CHGP_OP_GL_BUFFER_SUB_DATA: {
        GLenum target = chgp_get32(&in);
        uint32_t offset = chgp_get32(&in);
        uint32_t size = chgp_get32(&in);
        if ((uint32_t)(req + req_len - in) >= size)
            glBufferSubData(target, (GLintptr)offset, (GLsizeiptr)size, in);
        append_u32(&out, 1);
        break;
    }
    case CHGP_OP_GL_TEX_IMAGE_2D: {
        GLenum target = chgp_get32(&in);
        GLint level = (GLint)chgp_get32(&in);
        GLint internalformat = (GLint)chgp_get32(&in);
        GLsizei width = (GLsizei)chgp_get32(&in);
        GLsizei height = (GLsizei)chgp_get32(&in);
        GLint border = (GLint)chgp_get32(&in);
        GLenum format = chgp_get32(&in);
        GLenum type = chgp_get32(&in);
        uint32_t bytes = chgp_get32(&in);
        const void *pixels = NULL;
        if (bytes && (uint32_t)(req + req_len - in) >= bytes) pixels = in;
        glTexImage2D(target, level, internalformat, width, height, border,
                     format, type, pixels);
        append_u32(&out, 1);
        break;
    }
    case CHGP_OP_GL_TEX_SUB_IMAGE_2D: {
        GLenum target = chgp_get32(&in);
        GLint level = (GLint)chgp_get32(&in);
        GLint xoffset = (GLint)chgp_get32(&in);
        GLint yoffset = (GLint)chgp_get32(&in);
        GLsizei width = (GLsizei)chgp_get32(&in);
        GLsizei height = (GLsizei)chgp_get32(&in);
        GLenum format = chgp_get32(&in);
        GLenum type = chgp_get32(&in);
        uint32_t bytes = chgp_get32(&in);
        if ((uint32_t)(req + req_len - in) >= bytes)
            glTexSubImage2D(target, level, xoffset, yoffset, width, height,
                            format, type, in);
        append_u32(&out, 1);
        break;
    }
    case CHGP_OP_GL_TEX_PARAMETER_FV:
    case CHGP_OP_GL_TEX_PARAMETER_IV: {
        GLenum target = chgp_get32(&in);
        GLenum pname = chgp_get32(&in);
        uint32_t count = chgp_get32(&in);
        if (count && (uint32_t)(req + req_len - in) >= count * 4) {
            if (opcode == CHGP_OP_GL_TEX_PARAMETER_FV)
                glTexParameterfv(target, pname, (const GLfloat *)in);
            else
                glTexParameteriv(target, pname, (const GLint *)in);
        }
        append_u32(&out, 1);
        break;
    }
    case CHGP_OP_GL_GET_INTEGERV:
    case CHGP_OP_GL_GET_FLOATV:
    case CHGP_OP_GL_GET_BOOLEANV: {
        GLenum pname = chgp_get32(&in);
        uint32_t count = chgp_get32(&in);
        if (!count || count > 16) count = 1;
        append_u32(&out, count);
        if (opcode == CHGP_OP_GL_GET_INTEGERV) {
            GLint values[16] = {0};
            glGetIntegerv(pname, values);
            for (uint32_t i = 0; i < count; i++) append_u32(&out, (uint32_t)values[i]);
        } else if (opcode == CHGP_OP_GL_GET_FLOATV) {
            GLfloat values[16] = {0};
            glGetFloatv(pname, values);
            for (uint32_t i = 0; i < count; i++) {
                uint32_t bits;
                memcpy(&bits, &values[i], 4);
                append_u32(&out, bits);
            }
        } else {
            GLboolean values[16] = {0};
            glGetBooleanv(pname, values);
            for (uint32_t i = 0; i < count; i++) append_u32(&out, values[i]);
        }
        break;
    }
    case CHGP_OP_GL_SHADER_PRECISION_FORMAT: {
        GLenum shader_type = chgp_get32(&in);
        GLenum precision_type = chgp_get32(&in);
        GLint range[2] = {0, 0};
        GLint precision = 0;
        glGetShaderPrecisionFormat(shader_type, precision_type, range, &precision);
        append_u32(&out, (uint32_t)range[0]);
        append_u32(&out, (uint32_t)range[1]);
        append_u32(&out, (uint32_t)precision);
        break;
    }
    case CHGP_OP_GL_VERTEX_ATTRIB_FV: {
        uint32_t width = chgp_get32(&in);
        GLuint index = chgp_get32(&in);
        const GLfloat *v = (const GLfloat *)in;
        if ((uint32_t)(req + req_len - in) >= width * 4) {
            if (width == 1) glVertexAttrib1fv(index, v);
            else if (width == 2) glVertexAttrib2fv(index, v);
            else if (width == 3) glVertexAttrib3fv(index, v);
            else if (width == 4) glVertexAttrib4fv(index, v);
        }
        append_u32(&out, 1);
        break;
    }
    case CHGP_OP_GL_VERTEX_ATTRIB_POINTER: {
        GLuint index = chgp_get32(&in);
        GLint size = (GLint)chgp_get32(&in);
        GLenum type = chgp_get32(&in);
        GLboolean normalized = (GLboolean)chgp_get32(&in);
        GLsizei stride = (GLsizei)chgp_get32(&in);
        uintptr_t pointer = (uintptr_t)chgp_get32(&in);
        glVertexAttribPointer(index, size, type, normalized, stride, (const void *)pointer);
        append_u32(&out, 1);
        break;
    }
    case CHGP_OP_GL_READ_PIXELS: {
        GLint x = (GLint)chgp_get32(&in);
        GLint y = (GLint)chgp_get32(&in);
        GLsizei width = (GLsizei)chgp_get32(&in);
        GLsizei height = (GLsizei)chgp_get32(&in);
        GLenum format = chgp_get32(&in);
        GLenum type = chgp_get32(&in);
        uint32_t bytes = chgp_get32(&in);
        uint8_t *pixels;
        if (bytes > CHGP_MAX_PAYLOAD - 4) bytes = 0;
        pixels = calloc(bytes ? bytes : 1, 1);
        if (pixels && bytes) glReadPixels(x, y, width, height, format, type, pixels);
        append_u32(&out, bytes);
        if (bytes) {
            memcpy(out, pixels, bytes);
            out += bytes;
        }
        free(pixels);
        break;
    }
    case CHGP_OP_GL_GET_ACTIVE_ATTRIB:
    case CHGP_OP_GL_GET_ACTIVE_UNIFORM: {
        GLuint program = chgp_get32(&in);
        GLuint index = chgp_get32(&in);
        GLsizei bufsize = (GLsizei)chgp_get32(&in);
        GLsizei length = 0;
        GLint size = 0;
        GLenum type = 0;
        char *name;
        if (!bufsize) bufsize = 256;
        if (bufsize > 4096) bufsize = 4096;
        name = calloc((size_t)bufsize + 1, 1);
        if (!name) {
            append_u32(&out, 0); append_u32(&out, 0); append_u32(&out, 0);
            break;
        }
        if (opcode == CHGP_OP_GL_GET_ACTIVE_ATTRIB)
            glGetActiveAttrib(program, index, bufsize, &length, &size, &type, name);
        else
            glGetActiveUniform(program, index, bufsize, &length, &size, &type, name);
        uint32_t slen = length > 0 ? (uint32_t)length + 1u : 0u;
        append_u32(&out, length > 0 ? (uint32_t)length : 0u);
        append_u32(&out, (uint32_t)size);
        append_u32(&out, type);
        if (slen) {
            memcpy(out, name, slen);
            out += slen;
        }
        free(name);
        break;
    }
    case CHGP_OP_GL_GET_ATTACHED_SHADERS: {
        GLuint program = chgp_get32(&in);
        GLsizei max_count = (GLsizei)chgp_get32(&in);
        GLsizei count = 0;
        if (max_count < 0 || max_count > 1024) max_count = 0;
        GLuint *shaders = calloc((size_t)max_count + 1, sizeof(*shaders));
        if (shaders && max_count) glGetAttachedShaders(program, max_count, &count, shaders);
        append_u32(&out, (uint32_t)count);
        for (GLsizei i = 0; i < count && i < max_count; i++) append_u32(&out, shaders[i]);
        free(shaders);
        break;
    }
    case CHGP_OP_GL_GET_BUFFER_PARAMETERIV: {
        GLenum target = chgp_get32(&in);
        GLenum pname = chgp_get32(&in);
        GLint value = 0;
        glGetBufferParameteriv(target, pname, &value);
        append_u32(&out, (uint32_t)value);
        break;
    }

    case CHGP_OP_GL_GET_SHADER_SOURCE: {
        GLuint shader = chgp_get32(&in);
        uint32_t bufsize = chgp_get32(&in);
        GLsizei actual = 0;
        char *source;
        if (!bufsize) bufsize = 65536;
        if (bufsize > 1024 * 1024) bufsize = 1024 * 1024;
        source = calloc(bufsize + 1, 1);
        if (!source) {
            append_u32(&out, 0);
            break;
        }
        glGetShaderSource(shader, (GLsizei)bufsize, &actual, source);
        uint32_t slen = actual > 0 ? (uint32_t)actual + 1u : 0u;
        append_u32(&out, actual > 0 ? (uint32_t)actual : 0u);
        if (slen) {
            memcpy(out, source, slen);
            out += slen;
        }
        free(source);
        break;
    }
    case CHGP_OP_GL_GET_STRINGI: {
        GLenum name = chgp_get32(&in);
        GLuint index = chgp_get32(&in);
        const GLubyte *s = glGetStringi(name, index);
        uint32_t len = s ? (uint32_t)strlen((const char *)s) + 1u : 0u;
        append_u32(&out, len);
        if (len) {
            memcpy(out, s, len);
            out += len;
        }
        break;
    }
    case CHGP_OP_GL_GET_TEX_PARAMETER_FV:
    case CHGP_OP_GL_GET_TEX_PARAMETER_IV: {
        GLenum target = chgp_get32(&in);
        GLenum pname = chgp_get32(&in);
        if (opcode == CHGP_OP_GL_GET_TEX_PARAMETER_FV) {
            GLfloat value = 0.0f;
            uint32_t bits;
            glGetTexParameterfv(target, pname, &value);
            memcpy(&bits, &value, 4);
            append_u32(&out, bits);
        } else {
            GLint value = 0;
            glGetTexParameteriv(target, pname, &value);
            append_u32(&out, (uint32_t)value);
        }
        break;
    }
    case CHGP_OP_GL_GET_UNIFORM_FV:
    case CHGP_OP_GL_GET_UNIFORM_IV: {
        GLuint program = chgp_get32(&in);
        GLint location = (GLint)chgp_get32(&in);
        int count = uniform_value_components(program, location);
        if (count < 1) count = 1;
        if (count > 64) count = 64;
        append_u32(&out, (uint32_t)count);
        if (opcode == CHGP_OP_GL_GET_UNIFORM_FV) {
            GLfloat values[64] = {0};
            glGetUniformfv(program, location, values);
            for (int i = 0; i < count; i++) {
                uint32_t bits;
                memcpy(&bits, &values[i], 4);
                append_u32(&out, bits);
            }
        } else {
            GLint values[64] = {0};
            glGetUniformiv(program, location, values);
            for (int i = 0; i < count; i++) append_u32(&out, (uint32_t)values[i]);
        }
        break;
    }
    case CHGP_OP_GL_GET_VERTEX_ATTRIB_FV:
    case CHGP_OP_GL_GET_VERTEX_ATTRIB_IV: {
        GLuint index = chgp_get32(&in);
        GLenum pname = chgp_get32(&in);
        uint32_t count = pname == GL_CURRENT_VERTEX_ATTRIB ? 4 : 1;
        append_u32(&out, count);
        if (opcode == CHGP_OP_GL_GET_VERTEX_ATTRIB_FV) {
            GLfloat values[4] = {0, 0, 0, 0};
            glGetVertexAttribfv(index, pname, values);
            for (uint32_t i = 0; i < count; i++) {
                uint32_t bits;
                memcpy(&bits, &values[i], 4);
                append_u32(&out, bits);
            }
        } else {
            GLint values[4] = {0, 0, 0, 0};
            glGetVertexAttribiv(index, pname, values);
            for (uint32_t i = 0; i < count; i++) append_u32(&out, (uint32_t)values[i]);
        }
        break;
    }
    case CHGP_OP_GL_GET_VERTEX_ATTRIB_POINTERV: {
        GLuint index = chgp_get32(&in);
        GLenum pname = chgp_get32(&in);
        void *pointer = NULL;
        glGetVertexAttribPointerv(index, pname, &pointer);
        append_u32(&out, (uint32_t)(uintptr_t)pointer);
        break;
    }
    case CHGP_OP_GL_SHADER_BINARY: {
        GLint n = (GLint)chgp_get32(&in);
        GLenum binaryformat = chgp_get32(&in);
        GLint length = (GLint)chgp_get32(&in);
        if (n < 0 || n > 256 || length < 0) break;
        GLuint *shaders = calloc((size_t)n + 1, sizeof(*shaders));
        for (GLint i = 0; shaders && i < n; i++) shaders[i] = chgp_get32(&in);
        const void *binary = NULL;
        if (length && (uint32_t)(req + req_len - in) >= (uint32_t)length) binary = in;
        if (shaders && n) glShaderBinary(n, shaders, binaryformat, binary, length);
        free(shaders);
        append_u32(&out, 1);
        break;
    }
    case CHGP_OP_GL_GET_FRAMEBUFFER_ATTACHMENT_PARAMETERIV: {
        GLenum target = chgp_get32(&in);
        GLenum attachment = chgp_get32(&in);
        GLenum pname = chgp_get32(&in);
        GLint value = 0;
        glGetFramebufferAttachmentParameteriv(target, attachment, pname, &value);
        append_u32(&out, (uint32_t)value);
        break;
    }
    case CHGP_OP_GL_GET_RENDERBUFFER_PARAMETERIV: {
        GLenum target = chgp_get32(&in);
        GLenum pname = chgp_get32(&in);
        GLint value = 0;
        glGetRenderbufferParameteriv(target, pname, &value);
        append_u32(&out, (uint32_t)value);
        break;
    }
    case CHGP_OP_GL_TEX_STORAGE_2D_EXT: {
        GLenum target = chgp_get32(&in);
        GLsizei levels = (GLsizei)chgp_get32(&in);
        GLenum internalformat = chgp_get32(&in);
        GLsizei width = (GLsizei)chgp_get32(&in);
        GLsizei height = (GLsizei)chgp_get32(&in);
        glTexStorage2D(target, levels, internalformat, width, height);
        append_u32(&out, 1);
        break;
    }
    case CHGP_OP_GL_COMPRESSED_TEX_IMAGE_2D: {
        GLenum target = chgp_get32(&in);
        GLint level = (GLint)chgp_get32(&in);
        GLenum internalformat = chgp_get32(&in);
        GLsizei width = (GLsizei)chgp_get32(&in);
        GLsizei height = (GLsizei)chgp_get32(&in);
        GLint border = (GLint)chgp_get32(&in);
        uint32_t bytes = chgp_get32(&in);
        const void *data = NULL;
        if (bytes && (uint32_t)(req + req_len - in) >= bytes) data = in;
        glCompressedTexImage2D(target, level, internalformat, width, height,
                               border, (GLsizei)bytes, data);
        append_u32(&out, 1);
        break;
    }
    case CHGP_OP_GL_COMPRESSED_TEX_SUB_IMAGE_2D: {
        GLenum target = chgp_get32(&in);
        GLint level = (GLint)chgp_get32(&in);
        GLint xoffset = (GLint)chgp_get32(&in);
        GLint yoffset = (GLint)chgp_get32(&in);
        GLsizei width = (GLsizei)chgp_get32(&in);
        GLsizei height = (GLsizei)chgp_get32(&in);
        GLenum format = chgp_get32(&in);
        uint32_t bytes = chgp_get32(&in);
        if ((uint32_t)(req + req_len - in) >= bytes)
            glCompressedTexSubImage2D(target, level, xoffset, yoffset, width,
                                      height, format, (GLsizei)bytes, in);
        append_u32(&out, 1);
        break;
    }
    case CHGP_OP_EGL_GET_CONFIGS: {
        uint32_t max_configs = chgp_get32(&in);
        EGLint num = 0;
        if (max_configs > 64) max_configs = 64;
        EGLConfig host_configs[64];
        EGLBoolean ok = ensure_display() &&
            eglGetConfigs(host_display, host_configs, (EGLint)max_configs, &num);
        if (!max_configs) {
            ok = ensure_display() && eglGetConfigs(host_display, NULL, 0, &num);
        }
        append_error_result(&out, ok ? 1u : 0u);
        append_u32(&out, (uint32_t)num);
        for (EGLint i = 0; ok && i < num && i < 64; i++)
            append_u32(&out, object_store((void **)configs, host_configs[i]));
        break;
    }
    case CHGP_OP_EGL_GET_CURRENT_CONTEXT: {
        append_u32(&out, object_find((void **)contexts, eglGetCurrentContext()));
        break;
    }
    case CHGP_OP_EGL_GET_CURRENT_DISPLAY: {
        append_u32(&out, eglGetCurrentDisplay() != EGL_NO_DISPLAY ? 1u : 0u);
        break;
    }
    case CHGP_OP_EGL_GET_CURRENT_SURFACE: {
        uint32_t readdraw = chgp_get32(&in);
        append_u32(&out, object_find((void **)surfaces, eglGetCurrentSurface((EGLint)readdraw)));
        break;
    }
    case CHGP_OP_EGL_QUERY_API: {
        append_u32(&out, (uint32_t)eglQueryAPI());
        break;
    }
    case CHGP_OP_EGL_QUERY_CONTEXT: {
        uint32_t id = chgp_get32(&in);
        EGLint attribute = (EGLint)chgp_get32(&in);
        EGLint value = 0;
        EGLContext ctx = (EGLContext)object_get((void **)contexts, id);
        EGLBoolean ok = ensure_display() && ctx &&
            eglQueryContext(host_display, ctx, attribute, &value);
        append_error_result(&out, ok ? 1u : 0u);
        append_u32(&out, (uint32_t)value);
        break;
    }
    case CHGP_OP_EGL_QUERY_SURFACE: {
        uint32_t id = chgp_get32(&in);
        EGLint attribute = (EGLint)chgp_get32(&in);
        EGLint value = 0;
        EGLSurface surf = (EGLSurface)object_get((void **)surfaces, id);
        EGLBoolean ok = ensure_display() && surf &&
            eglQuerySurface(host_display, surf, attribute, &value);
        append_error_result(&out, ok ? 1u : 0u);
        append_u32(&out, (uint32_t)value);
        break;
    }
    case CHGP_OP_EGL_SWAP_INTERVAL: {
        uint32_t interval = chgp_get32(&in);
        EGLBoolean ok = ensure_display() && eglSwapInterval(host_display, (EGLint)interval);
        append_u32(&out, ok ? 1u : 0u);
        break;
    }
    case CHGP_OP_EGL_WAIT_CLIENT: {
        append_u32(&out, eglWaitClient() ? 1u : 0u);
        break;
    }
    case CHGP_OP_EGL_WAIT_GL: {
        append_u32(&out, eglWaitGL() ? 1u : 0u);
        break;
    }
    case CHGP_OP_EGL_WAIT_NATIVE: {
        EGLint engine = (EGLint)chgp_get32(&in);
        append_u32(&out, eglWaitNative(engine) ? 1u : 0u);
        break;
    }
    case CHGP_OP_EGL_COPY_BUFFERS: {
        uint32_t id = chgp_get32(&in);
        chgp_get32(&in); /* Native pixmaps are not represented yet. */
        EGLSurface surf = (EGLSurface)object_get((void **)surfaces, id);
        (void)surf;
        append_u32(&out, 0);
        break;
    }
    case CHGP_OP_EGL_SURFACE_ATTRIB: {
        uint32_t id = chgp_get32(&in);
        EGLint attribute = (EGLint)chgp_get32(&in);
        EGLint value = (EGLint)chgp_get32(&in);
        EGLSurface surf = (EGLSurface)object_get((void **)surfaces, id);
        EGLBoolean ok = ensure_display() && surf &&
            eglSurfaceAttrib(host_display, surf, attribute, value);
        append_u32(&out, ok ? 1u : 0u);
        break;
    }
    case CHGP_OP_EGL_CREATE_SYNC_KHR: {
        EGLenum type = (EGLenum)chgp_get32(&in);
        uint32_t count = chgp_get32(&in);
        EGLint attrs[64];
        uint32_t n = count > 31 ? 31 : count;
        for (uint32_t i = 0; i < n * 2; i++) attrs[i] = (EGLint)chgp_get32(&in);
        attrs[n * 2] = EGL_NONE;
        EGLAttrib attrs64[64];
        for (uint32_t i = 0; i <= n * 2; i++) attrs64[i] = (EGLAttrib)attrs[i];
        EGLSync sync = ensure_display() ? eglCreateSync(host_display, type, attrs64) : EGL_NO_SYNC;
        append_u32(&out, object_store((void **)syncs, sync));
        break;
    }
    case CHGP_OP_EGL_DESTROY_SYNC_KHR: {
        uint32_t id = chgp_get32(&in);
        EGLSync sync = (EGLSync)object_get((void **)syncs, id);
        EGLBoolean ok = ensure_display() && sync && eglDestroySync(host_display, sync);
        if (ok) object_clear((void **)syncs, id);
        append_u32(&out, ok ? 1u : 0u);
        break;
    }
    case CHGP_OP_EGL_CLIENT_WAIT_SYNC_KHR: {
        uint32_t id = chgp_get32(&in);
        EGLint flags = (EGLint)chgp_get32(&in);
        uint64_t timeout = chgp_get32(&in) | ((uint64_t)chgp_get32(&in) << 32);
        EGLSync sync = (EGLSync)object_get((void **)syncs, id);
        EGLint result = 0x3000;
        if (ensure_display() && sync) result = eglClientWaitSync(host_display, sync, flags, timeout);
        append_u32(&out, (uint32_t)result);
        break;
    }
    case CHGP_OP_EGL_GET_SYNC_ATTRIB_KHR: {
        uint32_t id = chgp_get32(&in);
        EGLint attribute = (EGLint)chgp_get32(&in);
        EGLAttrib attr_value = 0;
        EGLSync sync = (EGLSync)object_get((void **)syncs, id);
        EGLBoolean ok = ensure_display() && sync &&
            eglGetSyncAttrib(host_display, sync, attribute, &attr_value);
        append_error_result(&out, ok ? 1u : 0u);
        append_u32(&out, (uint32_t)attr_value);
        break;
    }
    case CHGP_OP_EGL_CREATE_IMAGE_KHR: {
        uint32_t ctx_id = chgp_get32(&in);
        EGLenum target = (EGLenum)chgp_get32(&in);
        uint32_t buffer = chgp_get32(&in);
        uint32_t count = chgp_get32(&in);
        EGLint attrs[64];
        uint32_t n = count > 31 ? 31 : count;
        for (uint32_t i = 0; i < n * 2; i++) attrs[i] = (EGLint)chgp_get32(&in);
        EGLAttrib attrs64[64];
        for (uint32_t i = 0; i < n * 2; i++) attrs64[i] = (EGLAttrib)attrs[i];
        attrs64[n * 2] = EGL_NONE;
        EGLContext ctx = (EGLContext)object_get((void **)contexts, ctx_id);
        EGLImage image = ensure_display() ?
            eglCreateImage(host_display, ctx, target,
                           (EGLClientBuffer)(uintptr_t)buffer, attrs64) : EGL_NO_IMAGE;
        append_u32(&out, object_store((void **)images, image));
        break;
    }
    case CHGP_OP_EGL_DESTROY_IMAGE_KHR: {
        uint32_t id = chgp_get32(&in);
        EGLImage image = (EGLImage)object_get((void **)images, id);
        EGLBoolean ok = ensure_display() && image &&
            eglDestroyImage(host_display, image);
        if (ok) object_clear((void **)images, id);
        append_u32(&out, ok ? 1u : 0u);
        break;
    }
    case CHGP_OP_EGL_WAIT_SYNC_KHR: {
        uint32_t id = chgp_get32(&in);
        EGLint flags = (EGLint)chgp_get32(&in);
        EGLSync sync = (EGLSync)object_get((void **)syncs, id);
        EGLBoolean ok = ensure_display() && sync &&
            eglWaitSync(host_display, sync, flags);
        append_u32(&out, ok ? 1u : 0u);
        break;
    }
    default:
        if (!chgp_handle_generated(opcode, req, req_len, &out)) {
            append_u32(&out, 0);
        }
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
