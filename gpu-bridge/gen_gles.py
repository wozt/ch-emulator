#!/usr/bin/env python3
"""Generate fixed-argument GLES forwarding code for the GPU bridge."""
from pathlib import Path

# ctype, wire kind, argument name. Only scalar fixed-size calls are generated;
# variable memory, arrays and strings are handwritten in guest_shim/host_server.
SPECS = [
    ('void','glActiveTexture',[('GLenum','u','texture')]),
    ('void','glBindBuffer',[('GLenum','u','target'),('GLuint','u','buffer')]),
    ('void','glBindFramebuffer',[('GLenum','u','target'),('GLuint','u','framebuffer')]),
    ('void','glBindRenderbuffer',[('GLenum','u','target'),('GLuint','u','renderbuffer')]),
    ('void','glAttachShader',[('GLuint','u','program'),('GLuint','u','shader')]),
    ('void','glBindTexture',[('GLenum','u','target'),('GLuint','u','texture')]),
    ('void','glBlendColor',[('GLfloat','f','red'),('GLfloat','f','green'),('GLfloat','f','blue'),('GLfloat','f','alpha')]),
    ('void','glBlendEquation',[('GLenum','u','mode')]),
    ('void','glBlendEquationSeparate',[('GLenum','u','modeRGB'),('GLenum','u','modeAlpha')]),
    ('void','glBlendFunc',[('GLenum','u','sfactor'),('GLenum','u','dfactor')]),
    ('void','glBlendFuncSeparate',[('GLenum','u','sfactorRGB'),('GLenum','u','dfactorRGB'),('GLenum','u','sfactorAlpha'),('GLenum','u','dfactorAlpha')]),
    ('void','glClearDepthf',[('GLfloat','f','depth')]),
    ('void','glClearStencil',[('GLint','i','s')]),
    ('void','glColorMask',[('GLboolean','u','red'),('GLboolean','u','green'),('GLboolean','u','blue'),('GLboolean','u','alpha')]),
    ('void','glCompileShader',[('GLuint','u','shader')]),
    ('GLuint','glCreateProgram',[]),
    ('GLuint','glCreateShader',[('GLenum','u','type')]),
    ('void','glCullFace',[('GLenum','u','mode')]),
    ('void','glDeleteProgram',[('GLuint','u','program')]),
    ('void','glDeleteShader',[('GLuint','u','shader')]),
    ('void','glDepthFunc',[('GLenum','u','func')]),
    ('void','glDepthMask',[('GLboolean','u','flag')]),
    ('void','glDepthRangef',[('GLfloat','f','n'),('GLfloat','f','f')]),
    ('void','glDetachShader',[('GLuint','u','program'),('GLuint','u','shader')]),
    ('void','glDisable',[('GLenum','u','cap')]),
    ('void','glDisableVertexAttribArray',[('GLuint','u','index')]),
    ('void','glDrawArrays',[('GLenum','u','mode'),('GLint','i','first'),('GLsizei','i','count')]),
    ('void','glDrawElements',[('GLenum','u','mode'),('GLsizei','i','count'),('GLenum','u','type'),('const void *','p','indices')]),
    ('void','glEnable',[('GLenum','u','cap')]),
    ('void','glEnableVertexAttribArray',[('GLuint','u','index')]),
    ('void','glFlush',[]),
    ('void','glFramebufferRenderbuffer',[('GLenum','u','target'),('GLenum','u','attachment'),('GLenum','u','renderbuffertarget'),('GLuint','u','renderbuffer')]),
    ('void','glFramebufferTexture2D',[('GLenum','u','target'),('GLenum','u','attachment'),('GLenum','u','textarget'),('GLuint','u','texture'),('GLint','i','level')]),
    ('void','glFrontFace',[('GLenum','u','mode')]),
    ('void','glGenerateMipmap',[('GLenum','u','target')]),
    ('GLenum','glGetError',[]),
    ('void','glHint',[('GLenum','u','target'),('GLenum','u','mode')]),
    ('GLboolean','glIsBuffer',[('GLuint','u','buffer')]),
    ('GLboolean','glIsEnabled',[('GLenum','u','cap')]),
    ('GLboolean','glIsFramebuffer',[('GLuint','u','framebuffer')]),
    ('GLboolean','glIsProgram',[('GLuint','u','program')]),
    ('GLboolean','glIsRenderbuffer',[('GLuint','u','renderbuffer')]),
    ('GLboolean','glIsShader',[('GLuint','u','shader')]),
    ('GLboolean','glIsTexture',[('GLuint','u','texture')]),
    ('void','glLineWidth',[('GLfloat','f','width')]),
    ('void','glLinkProgram',[('GLuint','u','program')]),
    ('void','glPolygonOffset',[('GLfloat','f','factor'),('GLfloat','f','units')]),
    ('void','glReleaseShaderCompiler',[]),
    ('void','glRenderbufferStorage',[('GLenum','u','target'),('GLenum','u','internalformat'),('GLsizei','i','width'),('GLsizei','i','height')]),
    ('void','glSampleCoverage',[('GLfloat','f','value'),('GLboolean','u','invert')]),
    ('void','glScissor',[('GLint','i','x'),('GLint','i','y'),('GLsizei','i','width'),('GLsizei','i','height')]),
    ('void','glStencilFunc',[('GLenum','u','func'),('GLint','i','ref'),('GLuint','u','mask')]),
    ('void','glStencilFuncSeparate',[('GLenum','u','face'),('GLenum','u','func'),('GLint','i','ref'),('GLuint','u','mask')]),
    ('void','glStencilMask',[('GLuint','u','mask')]),
    ('void','glStencilMaskSeparate',[('GLenum','u','face'),('GLuint','u','mask')]),
    ('void','glStencilOp',[('GLenum','u','fail'),('GLenum','u','zfail'),('GLenum','u','zpass')]),
    ('void','glStencilOpSeparate',[('GLenum','u','face'),('GLenum','u','sfail'),('GLenum','u','dpfail'),('GLenum','u','dppass')]),
    ('void','glTexParameterf',[('GLenum','u','target'),('GLenum','u','pname'),('GLfloat','f','param')]),
    ('void','glTexParameteri',[('GLenum','u','target'),('GLenum','u','pname'),('GLint','i','param')]),
    ('void','glUseProgram',[('GLuint','u','program')]),
    ('void','glValidateProgram',[('GLuint','u','program')]),
    ('void','glVertexAttrib1f',[('GLuint','u','index'),('GLfloat','f','x')]),
    ('void','glVertexAttrib2f',[('GLuint','u','index'),('GLfloat','f','x'),('GLfloat','f','y')]),
    ('void','glVertexAttrib3f',[('GLuint','u','index'),('GLfloat','f','x'),('GLfloat','f','y'),('GLfloat','f','z')]),
    ('void','glVertexAttrib4f',[('GLuint','u','index'),('GLfloat','f','x'),('GLfloat','f','y'),('GLfloat','f','z'),('GLfloat','f','w')]),
    ('GLenum','glCheckFramebufferStatus',[('GLenum','u','target')]),
    ('void','glCopyTexImage2D',[('GLenum','u','target'),('GLint','i','level'),('GLenum','u','internalformat'),('GLint','i','x'),('GLint','i','y'),('GLsizei','i','width'),('GLsizei','i','height'),('GLint','i','border')]),
    ('void','glCopyTexSubImage2D',[('GLenum','u','target'),('GLint','i','level'),('GLint','i','xoffset'),('GLint','i','yoffset'),('GLint','i','x'),('GLint','i','y'),('GLsizei','i','width'),('GLsizei','i','height')]),
    ('void','glUniform1f',[('GLint','i','location'),('GLfloat','f','x')]),
    ('void','glUniform1i',[('GLint','i','location'),('GLint','i','x')]),
    ('void','glUniform2f',[('GLint','i','location'),('GLfloat','f','x'),('GLfloat','f','y')]),
    ('void','glUniform2i',[('GLint','i','location'),('GLint','i','x'),('GLint','i','y')]),
    ('void','glUniform3f',[('GLint','i','location'),('GLfloat','f','x'),('GLfloat','f','y'),('GLfloat','f','z')]),
    ('void','glUniform3i',[('GLint','i','location'),('GLint','i','x'),('GLint','i','y'),('GLint','i','z')]),
    ('void','glUniform4f',[('GLint','i','location'),('GLfloat','f','x'),('GLfloat','f','y'),('GLfloat','f','z'),('GLfloat','f','w')]),
    ('void','glUniform4i',[('GLint','i','location'),('GLint','i','x'),('GLint','i','y'),('GLint','i','z'),('GLint','i','w')]),
    ('void','glViewport',[('GLint','i','x'),('GLint','i','y'),('GLsizei','i','width'),('GLsizei','i','height')]),
]

BASE = 1000

# These generated passthroughs are renamed because guest_shim.c provides
# hand-written wrappers with the public names (client-memory fixups).
WRAPPED_IN_SHIM = {'glBindBuffer', 'glEnableVertexAttribArray',
                   'glDisableVertexAttribArray', 'glDrawArrays', 'glDrawElements'}

def opname(name):
    return 'CHGP_OP_' + name.upper()

def write_ops(out):
    lines = []
    for n, (_, name, _) in enumerate(SPECS):
        lines.append(f'#define {opname(name)} {BASE + n}u')
    out.write_text('\n'.join(lines) + '\n')

def write_guest(out):
    parts = []
    for ret, name, args in SPECS:
        sig = ', '.join(f'{ct} {an}' for ct, _, an in args) or 'void'
        size = len(args) * 4
        guest_name = 'chgp_generated_' + name if name in WRAPPED_IN_SHIM else name
        parts.append(f'{ret} {guest_name}({sig})\n{{')
        if size:
            if ret == 'void':
                parts.append(f'    uint8_t req[{size}];\n    uint8_t *p = req;')
            else:
                parts.append(f'    uint8_t req[{size}], *rsp = NULL;\n    uint8_t *p = req;\n    uint32_t len;')
        elif ret != 'void':
            parts.append('    uint8_t *rsp = NULL;\n    uint32_t len;')
        for ct, kind, an in args:
            if kind == 'f':
                parts.append(f'    memcpy(p, &{an}, 4); p += 4;')
            else:
                parts.append(f'    chgp_put32(&p, (uint32_t)(uintptr_t){an});')
        if ret == 'void':
            if size:
                parts.append(f'    rpc_call_noreply({opname(name)}, req, {size});')
            else:
                parts.append(f'    rpc_call_noreply({opname(name)}, NULL, 0);')
        elif size:
            parts.append(f'    rpc_call({opname(name)}, req, {size}, &rsp, &len);')
        else:
            parts.append(f'    rpc_call({opname(name)}, NULL, 0, &rsp, &len);')
        if ret != 'void':
            parts.append(f'    {ret} result = ({ret})0;\n    if (rsp && len >= 4) {{\n        const uint8_t *in = rsp;\n        result = ({ret})(uintptr_t)chgp_get32(&in);\n    }}')
            parts.append('    free(rsp);')
        if ret != 'void':
            parts.append('    return result;')
        parts.append('}\n')
    out.write_text('\n'.join(parts))

def write_host(out):
    parts = ['static int chgp_handle_generated(uint32_t opcode, const uint8_t *req, uint32_t req_len, uint8_t **outp)\n{',
             '    const uint8_t *in = req;\n    uint8_t *out = *outp;\n    switch (opcode) {']
    for ret, name, args in SPECS:
        parts.append(f'    case {opname(name)}: {{')
        size = len(args) * 4
        parts.append(f'        if (req_len != {size}) {{ append_u32(&out, 0); break; }}')
        for idx, (ct, kind, an) in enumerate(args):
            if kind == 'f':
                parts.append(f'        uint32_t bits{idx} = chgp_get32(&in);\n        {ct} {an};\n        memcpy(&{an}, &bits{idx}, 4);')
            else:
                parts.append(f'        {ct} {an} = ({ct})(uintptr_t)chgp_get32(&in);')
        call = ', '.join(an for _, _, an in args)
        if name == 'glCreateShader':
            parts.append(f'        {ret} result = {name}({call});\n        if (result && result < MAX_SHADER_IDS) shader_types[result] = type;\n        append_u32(&out, (uint32_t)(uintptr_t)result);')
        elif ret != 'void':
            parts.append(f'        {ret} result = {name}({call});\n        append_u32(&out, (uint32_t)(uintptr_t)result);')
        elif name == 'glDeleteShader':
            parts.append(f'        {name}({call});\n        if ({call} < MAX_SHADER_IDS) shader_types[{call}] = 0;\n        append_u32(&out, 1);')
        elif name in ('glEnable', 'glDisable'):
            parts.append(f'        if ({call} != 0x8642 && {call} != 0x8861) {name}({call});\n        append_u32(&out, 1);')
        else:
            parts.append(f'        {name}({call});\n        append_u32(&out, 1);')
        parts.append('        break;\n    }')
    parts.append('    default:\n        return 0;\n    }\n    *outp = out;\n    return 1;\n}\n')
    out.write_text('\n'.join(parts))

def write_procmap(out):
    out.write_text(''.join(f'        {{ "{name}", (chgp_proc){name} }},\n' for _, name, _ in SPECS if name != 'glBindBuffer'))

def main():
    build = Path('build')
    build.mkdir(exist_ok=True)
    write_ops(build / 'generated_ops.h')
    write_guest(build / 'generated_guest.inc')
    write_host(build / 'generated_host.inc')
    write_procmap(build / 'generated_procmap.inc')

if __name__ == '__main__':
    main()
