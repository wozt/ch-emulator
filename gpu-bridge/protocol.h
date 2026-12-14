#ifndef CH_GPU_BRIDGE_PROTOCOL_H
#define CH_GPU_BRIDGE_PROTOCOL_H

#include <stdint.h>

#define CHGP_MAGIC 0x43504742u /* "CPGB" little endian */
#define CHGP_VERSION 1u
#define CHGP_DEFAULT_PORT 18347
#define CHGP_MAX_PAYLOAD (16u * 1024u * 1024u)

enum chgp_opcode {
    CHGP_OP_PING = 1,
    CHGP_OP_EGL_GET_DISPLAY,
    CHGP_OP_EGL_INITIALIZE,
    CHGP_OP_EGL_QUERY_STRING,
    CHGP_OP_EGL_CHOOSE_CONFIG,
    CHGP_OP_EGL_BIND_API,
    CHGP_OP_EGL_CREATE_CONTEXT,
    CHGP_OP_EGL_CREATE_PBUFFER_SURFACE,
    CHGP_OP_EGL_MAKE_CURRENT,
    CHGP_OP_GL_GET_STRING,
    CHGP_OP_GL_CLEAR_COLOR,
    CHGP_OP_GL_CLEAR,
    CHGP_OP_GL_FINISH,
};

struct chgp_header {
    uint32_t magic;
    uint32_t opcode;
    uint32_t length;
    uint32_t sequence;
};

static inline void chgp_put32(uint8_t **p, uint32_t v)
{
    uint8_t *q = *p;
    q[0] = (uint8_t)v;
    q[1] = (uint8_t)(v >> 8);
    q[2] = (uint8_t)(v >> 16);
    q[3] = (uint8_t)(v >> 24);
    *p += 4;
}

static inline uint32_t chgp_get32(const uint8_t **p)
{
    const uint8_t *q = *p;
    uint32_t v = (uint32_t)q[0] | ((uint32_t)q[1] << 8) |
                 ((uint32_t)q[2] << 16) | ((uint32_t)q[3] << 24);
    *p += 4;
    return v;
}

#endif
