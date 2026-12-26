import ctypes
import os
import re
import socket
import struct
import subprocess
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / 'gpu-bridge' / 'build'
HOST = BUILD / 'ch-gpu-host'
MAGIC = 0x43504742
PROTOCOL_VERSION = 3
SEQUENCE_NO_REPLY = 0x80000000

# Fixed protocol opcodes from gpu-bridge/protocol.h.
OP_PING = 1
OP_GET_DISPLAY = 2
OP_INITIALIZE = 3
OP_CHOOSE_CONFIG = 5
OP_BIND_API = 6
OP_CREATE_CONTEXT = 7
OP_CREATE_WINDOW_SURFACE = 11
OP_DESTROY_SURFACE = 12
OP_DESTROY_CONTEXT = 13
OP_MAKE_CURRENT = 9
OP_CLEAR_COLOR = 17
OP_CLEAR = 18
OP_FINISH = 19
OP_PIXEL_STOREI = 20
OP_SHADER_SOURCE = 2000
OP_GET_SHADERIV = 2001
OP_GET_SHADER_INFO_LOG = 2002
OP_GET_PROGRAMIV = 2003
OP_GET_PROGRAM_INFO_LOG = 2004
OP_GET_ATTRIB_LOCATION = 2005
OP_GEN_OBJECTS = 2011
OP_DELETE_OBJECTS = 2012
OP_BUFFER_DATA = 2013
OP_TEX_IMAGE_2D = 2015
OP_GET_INTEGERV = 2019
OP_VERTEX_ATTRIB_POINTER = 2024
OP_READ_PIXELS = 2025

EGL_SUCCESS = 0x3000
EGL_OPENGL_ES_API = 0x30A0
EGL_CONTEXT_CLIENT_VERSION = 0x3098
GL_COLOR_BUFFER_BIT = 0x4000
GL_COMPILE_STATUS = 0x8B81
GL_LINK_STATUS = 0x8B82
GL_ARRAY_BUFFER = 0x8892
GL_STATIC_DRAW = 0x88E4
GL_FLOAT = 0x1406
GL_TRIANGLES = 4
GL_RGBA = 0x1908
GL_UNSIGNED_BYTE = 0x1401
GL_TEXTURE_2D = 0x0DE1
GL_UNPACK_ALIGNMENT = 0x0CF5
GL_VERTEX_SHADER = 0x8B31
GL_FRAGMENT_SHADER = 0x8B30


def u32(value):
    return struct.pack('<I', value & 0xffffffff)


def f32(value):
    return struct.pack('<f', value)


def words(data):
    return struct.unpack('<' + 'I' * (len(data) // 4), data)


def load_generated_opcodes():
    out = {}
    path = BUILD / 'generated_ops.h'
    if not path.exists():
        return out
    for line in path.read_text().splitlines():
        match = re.match(r'#define (CHGP_OP_\w+) (\d+)u', line)
        if match:
            out[match.group(1)[8:]] = int(match.group(2))
    return out


class BridgeClient:
    def __init__(self, port):
        self.sock = socket.create_connection(('127.0.0.1', port), timeout=3)
        self.sock.settimeout(3)
        self.sequence = 0

    def close(self):
        self.sock.close()

    def _read_exact(self, size):
        data = b''
        while len(data) < size:
            chunk = self.sock.recv(size - len(data))
            if not chunk:
                raise EOFError('host server closed the connection')
            data += chunk
        return data

    def rpc(self, opcode, payload=b'', wait_reply=True):
        self.sequence += 1
        sequence = self.sequence
        wire_sequence = sequence if wait_reply else sequence | SEQUENCE_NO_REPLY
        self.sock.sendall(struct.pack('<IIII', MAGIC, opcode, len(payload), wire_sequence) + payload)
        if not wait_reply:
            return b''
        header = self._read_exact(16)
        magic, response_opcode, length, response_sequence = struct.unpack('<IIII', header)
        self.assertion = getattr(self, 'assertion', None)
        if magic != MAGIC:
            raise AssertionError(f'bad response magic {magic:#x}')
        if response_opcode != opcode:
            raise AssertionError(f'opcode mismatch: sent {opcode}, got {response_opcode}')
        if response_sequence != sequence:
            raise AssertionError(f'sequence mismatch: sent {sequence}, got {response_sequence}')
        return self._read_exact(length)

    def result_error(self, payload):
        result, error = struct.unpack('<II', payload[:8])
        return result, error


class GpuBridgeIntegrationTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if (not HOST.exists() or not (BUILD / 'generated_ops.h').exists()
                or not (BUILD / 'libMali-hosttest.so').exists()):
            build = subprocess.run(
                [str(ROOT / 'gpu-bridge' / 'build.sh')],
                cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                text=True, timeout=120)
            if build.returncode or not HOST.exists():
                raise unittest.SkipTest('gpu bridge host binary is unavailable:\n' + build.stdout[-2000:])
        cls.ops = load_generated_opcodes()
        required = {
            'GLCREATEPROGRAM', 'GLCREATESHADER', 'GLCOMPILESHADER', 'GLATTACHSHADER',
            'GLLINKPROGRAM', 'GLUSEPROGRAM', 'GLBINDBUFFER', 'GLENABLEVERTEXATTRIBARRAY',
            'GLDRAWARRAYS', 'GLGETERROR', 'GLVIEWPORT', 'GLBINDTEXTURE',
        }
        missing = sorted(required - set(cls.ops))
        if missing:
            raise unittest.SkipTest('generated GLES opcodes missing: ' + ', '.join(missing))

        probe = socket.socket()
        probe.bind(('127.0.0.1', 0))
        cls.port = probe.getsockname()[1]
        probe.close()
        env = os.environ.copy()
        # Mesa supports the surfaceless platform, making this integration test
        # independent from X11 while still executing real EGL/GLES rendering.
        env['EGL_PLATFORM'] = 'surfaceless'
        cls.log_path = Path('/tmp/chgp-test-host.log')
        cls.log_file = cls.log_path.open('wb')
        cls.proc = subprocess.Popen(
            [str(HOST), str(cls.port)], stdout=cls.log_file,
            stderr=subprocess.STDOUT, env=env)
        deadline = time.time() + 5
        while time.time() < deadline:
            if cls.proc.poll() is not None:
                break
            try:
                client = BridgeClient(cls.port)
                if words(client.rpc(OP_PING))[0] == PROTOCOL_VERSION:
                    client.close()
                    break
                client.close()
            except (OSError, EOFError, AssertionError):
                time.sleep(0.05)
        else:
            raise unittest.SkipTest('host server did not start')

    @classmethod
    def tearDownClass(cls):
        if hasattr(cls, 'proc'):
            cls.proc.terminate()
            try:
                cls.proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                cls.proc.kill()
                cls.proc.wait()
        if hasattr(cls, 'log_file'):
            cls.log_file.close()

    def setUp(self):
        self.client = BridgeClient(self.port)
        self.addCleanup(self.client.close)

    def egl_context(self, width=64, height=64):
        c = self.client
        self.assertEqual(words(c.rpc(OP_PING))[0], PROTOCOL_VERSION)
        self.assertEqual(c.result_error(c.rpc(OP_GET_DISPLAY, u32(0))), (1, EGL_SUCCESS))
        init = words(c.rpc(OP_INITIALIZE, u32(0)))
        if not init or init[0] != 1:
            self.skipTest('Mesa EGL surfaceless initialization is unavailable')
        self.assertEqual(c.result_error(c.rpc(OP_BIND_API, u32(EGL_OPENGL_ES_API))), (1, EGL_SUCCESS))
        attrs = [(0x3024, 8), (0x3023, 8), (0x3022, 8), (0x3021, 8),
                 (0x3033, 1), (0x3040, 4)]
        payload = u32(len(attrs)) + u32(1) + b''.join(u32(k) + u32(v) for k, v in attrs)
        chosen = words(c.rpc(OP_CHOOSE_CONFIG, payload))
        self.assertGreaterEqual(len(chosen), 4)
        self.assertEqual(chosen[:3], (1, EGL_SUCCESS, 1))
        config = chosen[3]
        ctx_payload = u32(config) + u32(0) + u32(1) + u32(EGL_CONTEXT_CLIENT_VERSION) + u32(2)
        ctx = words(c.rpc(OP_CREATE_CONTEXT, ctx_payload))[0]
        self.assertNotEqual(ctx, 0)
        surf = words(c.rpc(OP_CREATE_WINDOW_SURFACE, u32(config) + u32(width) + u32(height)))[0]
        self.assertNotEqual(surf, 0)
        self.assertEqual(
            c.result_error(c.rpc(OP_MAKE_CURRENT, u32(surf) + u32(surf) + u32(ctx))),
            (1, EGL_SUCCESS))
        self.assertEqual(words(c.rpc(self.ops['GLVIEWPORT'], u32(0) + u32(0) + u32(width) + u32(height)))[0], 1)
        self.addCleanup(c.rpc, OP_DESTROY_CONTEXT, u32(ctx))
        self.addCleanup(c.rpc, OP_DESTROY_SURFACE, u32(surf))
        return ctx, surf, width, height

    def read_pixels(self, width, height):
        payload = (u32(0) + u32(0) + u32(width) + u32(height) +
                   u32(GL_RGBA) + u32(GL_UNSIGNED_BYTE) + u32(width * height * 4))
        response = self.client.rpc(OP_READ_PIXELS, payload)
        size = words(response[:4])[0]
        self.assertEqual(size, width * height * 4)
        return response[4:4 + size]

    def test_protocol_ping_and_exact_response_framing(self):
        self.assertEqual(words(self.client.rpc(OP_PING)), (PROTOCOL_VERSION,))



    def test_noreply_command_is_ordered_without_stray_response(self):
        self.egl_context(8, 8)
        c = self.client
        red = f32(1.0) + f32(0.0) + f32(0.0) + f32(1.0)
        c.rpc(OP_CLEAR_COLOR, red, wait_reply=False)
        c.rpc(OP_CLEAR, u32(GL_COLOR_BUFFER_BIT), wait_reply=False)
        pixels = self.read_pixels(8, 8)
        self.assertEqual(pixels[:4], bytes((255, 0, 0, 255)))


    def test_desktop_point_sprite_caps_are_gles2_compatibility_noops(self):
        self.egl_context(8, 8)
        c = self.client
        for cap in (0x8642, 0x8861):
            c.rpc(self.ops['GLENABLE'], u32(cap), wait_reply=False)
            self.assertEqual(words(c.rpc(self.ops['GLGETERROR']))[0], 0)
            c.rpc(self.ops['GLDISABLE'], u32(cap), wait_reply=False)
            self.assertEqual(words(c.rpc(self.ops['GLGETERROR']))[0], 0)

    def test_bind_to_texture_config_constraint_is_relaxed_for_surfaceless_mesa(self):
        c = self.client
        self.assertEqual(words(c.rpc(OP_PING))[0], PROTOCOL_VERSION)
        self.assertEqual(c.result_error(c.rpc(OP_GET_DISPLAY, u32(0))), (1, EGL_SUCCESS))
        init = words(c.rpc(OP_INITIALIZE, u32(0)))
        if not init or init[0] != 1:
            self.skipTest('Mesa EGL surfaceless initialization is unavailable')
        self.assertEqual(c.result_error(c.rpc(OP_BIND_API, u32(EGL_OPENGL_ES_API))), (1, EGL_SUCCESS))
        attrs = [(0x3033, 5), (0x3024, 8), (0x3023, 8), (0x3022, 8),
                 (0x3021, 8), (0x303A, 1), (0x3040, 4)]
        payload = u32(len(attrs)) + u32(1) + b''.join(u32(k) + u32(v) for k, v in attrs)
        chosen = words(c.rpc(OP_CHOOSE_CONFIG, payload))
        self.assertGreaterEqual(len(chosen), 4)
        self.assertEqual(chosen[:3], (1, EGL_SUCCESS, 1))
        config = chosen[3]
        surf = words(c.rpc(OP_CREATE_WINDOW_SURFACE, u32(config) + u32(16) + u32(16)))[0]
        self.assertNotEqual(surf, 0)
        self.addCleanup(c.rpc, OP_DESTROY_SURFACE, u32(surf))
        ctx_payload = u32(config) + u32(0) + u32(1) + u32(EGL_CONTEXT_CLIENT_VERSION) + u32(2)
        ctx = words(c.rpc(OP_CREATE_CONTEXT, ctx_payload))[0]
        self.assertNotEqual(ctx, 0)
        self.addCleanup(c.rpc, OP_DESTROY_CONTEXT, u32(ctx))
        self.assertEqual(
            c.result_error(c.rpc(OP_MAKE_CURRENT, u32(surf) + u32(surf) + u32(ctx))),
            (1, EGL_SUCCESS))

    def test_extension_strings_are_filtered_to_forwarded_features(self):
        self.egl_context(16, 16)
        c = self.client
        egl_response = c.rpc(4, u32(0x3055))  # EGL_EXTENSIONS
        length, error = struct.unpack('<II', egl_response[:8])
        self.assertEqual(error, EGL_SUCCESS)
        egl_extensions = egl_response[8:8 + length].decode().rstrip("\x00").split()
        egl_allowed = {'EGL_KHR_fence_sync', 'EGL_KHR_wait_sync', 'EGL_KHR_surfaceless_context'}
        self.assertTrue(set(egl_extensions) <= egl_allowed)
        self.assertNotIn('EGL_ANDROID_blob_cache', egl_extensions)
        self.assertNotIn('EGL_KHR_image', egl_extensions)

        gl_response = c.rpc(16, u32(0x1F03))  # GL_EXTENSIONS
        length = words(gl_response[:4])[0]
        gl_extensions = gl_response[4:4 + length].decode().rstrip("\x00").split()
        gl_allowed = {
            'GL_EXT_blend_minmax', 'GL_OES_compressed_ETC1_RGB8_texture',
            'GL_EXT_texture_format_BGRA8888', 'GL_EXT_read_format_bgra',
            'GL_EXT_texture_storage', 'GL_OES_texture_float',
            'GL_OES_texture_half_float', 'GL_OES_texture_half_float_linear',
            'GL_OES_mapbuffer', 'GL_EXT_map_buffer_range',
            'GL_OES_vertex_array_object', 'GL_EXT_discard_framebuffer',
        }
        self.assertTrue(set(gl_extensions) <= gl_allowed)
        self.assertIn('GL_OES_mapbuffer', gl_extensions)
        self.assertIn('GL_EXT_map_buffer_range', gl_extensions)
        self.assertIn('GL_EXT_discard_framebuffer', gl_extensions)
        self.assertIn('GL_OES_vertex_array_object', gl_extensions)
        self.assertNotIn('GL_EXT_multi_draw_arrays', gl_extensions)
        self.assertNotIn('GL_OES_vertex_half_float', gl_extensions)
        self.assertNotIn('GL_OES_surfaceless_context', gl_extensions)


    def test_fence_sync_extension_round_trip_when_advertised(self):
        self.egl_context(16, 16)
        c = self.client
        egl_response = c.rpc(4, u32(0x3055))
        length = words(egl_response[:4])[0]
        extensions = egl_response[8:8 + length].decode().rstrip("\x00").split()
        if 'EGL_KHR_fence_sync' not in extensions:
            self.skipTest('host does not expose EGL_KHR_fence_sync')
        sync = words(c.rpc(2113, u32(0x30F9) + u32(0)))[0]
        self.assertNotEqual(sync, 0)
        self.assertEqual(words(c.rpc(OP_FINISH))[0], 1)
        timeout = 1000000000
        wait_payload = u32(sync) + u32(0) + u32(timeout & 0xffffffff) + u32(timeout >> 32)
        self.assertEqual(words(c.rpc(2115, wait_payload))[0], 0x30F6)
        self.assertEqual(words(c.rpc(2114, u32(sync)))[0], 1)

    def test_generated_handler_rejects_truncated_payload(self):
        response = self.client.rpc(self.ops['GLBINDTEXTURE'], u32(GL_TEXTURE_2D))
        self.assertEqual(words(response), (0,))


    def test_malformed_variable_packets_are_rejected_and_server_survives(self):
        choose_truncated = self.client.rpc(OP_CHOOSE_CONFIG, u32(1) + u32(1))
        self.assertEqual(words(choose_truncated)[:3], (0, EGL_SUCCESS, 0))

        huge_count = 0x40000000
        uniform_payload = (u32(1) + u32(1) + u32(0) + u32(huge_count))
        self.assertEqual(words(self.client.rpc(2008, uniform_payload)), (0,))
        shader_truncated = self.client.rpc(OP_SHADER_SOURCE, u32(1) + u32(1))
        self.assertEqual(words(shader_truncated), (0,))
        texture_truncated = (u32(GL_TEXTURE_2D) + u32(0) + u32(GL_RGBA) + u32(1) +
                             u32(1) + u32(0) + u32(GL_RGBA) + u32(GL_UNSIGNED_BYTE) + u32(4))
        self.assertEqual(words(self.client.rpc(OP_TEX_IMAGE_2D, texture_truncated)), (0,))
        self.assertEqual(words(self.client.rpc(OP_PING)), (PROTOCOL_VERSION,))

    def test_egl_initialize_and_context_recreation(self):
        ctx, surf, _, _ = self.egl_context(16, 16)
        self.assertNotEqual(ctx, 0)
        self.assertNotEqual(surf, 0)
        # Destroy and recreate while the server remains alive. This exercises
        # host object lifetime rather than merely the initial happy path.
        self.client.rpc(OP_DESTROY_CONTEXT, u32(ctx))
        ctx2, surf2, _, _ = self.egl_context(16, 16)
        self.assertNotEqual(ctx2, 0)
        self.assertNotEqual(surf2, 0)

    def compile_program(self, alpha=1.0):
        c = self.client
        vertex_source = (b'attribute vec3 a_pos;'
                         b'void main(){ gl_Position=vec4(a_pos,1.0); }\0')
        fragment_source = ('precision mediump float;'
                           'void main(){ gl_FragColor=vec4(0.0,1.0,0.0,%s); }' % alpha).encode() + b'\0'
        ids = []
        for shader_type, source in ((GL_VERTEX_SHADER, vertex_source),
                                    (GL_FRAGMENT_SHADER, fragment_source)):
            shader = words(c.rpc(self.ops['GLCREATESHADER'], u32(shader_type)))[0]
            self.assertNotEqual(shader, 0)
            payload = u32(shader) + u32(1) + u32(len(source)) + source
            self.assertEqual(words(c.rpc(OP_SHADER_SOURCE, payload))[0], 1)
            self.assertEqual(words(c.rpc(self.ops['GLCOMPILESHADER'], u32(shader)))[0], 1)
            status = words(c.rpc(OP_GET_SHADERIV, u32(shader) + u32(GL_COMPILE_STATUS)))[0]
            log_response = c.rpc(OP_GET_SHADER_INFO_LOG, u32(shader) + u32(4096))
            self.assertEqual(status, 1, log_response[4:].decode('utf-8', 'replace'))
            ids.append(shader)
        program = words(c.rpc(self.ops['GLCREATEPROGRAM']))[0]
        self.assertNotEqual(program, 0)
        for shader in ids:
            self.assertEqual(words(c.rpc(self.ops['GLATTACHSHADER'], u32(program) + u32(shader)))[0], 1)
        self.assertEqual(words(c.rpc(self.ops['GLLINKPROGRAM'], u32(program)))[0], 1)
        status = words(c.rpc(OP_GET_PROGRAMIV, u32(program) + u32(GL_LINK_STATUS)))[0]
        log_response = c.rpc(OP_GET_PROGRAM_INFO_LOG, u32(program) + u32(4096))
        self.assertEqual(status, 1, log_response[4:].decode('utf-8', 'replace'))
        self.assertEqual(words(c.rpc(self.ops['GLUSEPROGRAM'], u32(program)))[0], 1)
        return program

    def test_fragment_shader_without_precision_compiles_with_compat_default(self):
        self.egl_context(16, 16)
        c = self.client
        shader = words(c.rpc(self.ops['GLCREATESHADER'], u32(GL_FRAGMENT_SHADER)))[0]
        self.assertNotEqual(shader, 0)
        source = b'uniform vec4 color;\nvoid main(){ gl_FragColor=color; }\0'
        payload = u32(shader) + u32(1) + u32(len(source)) + source
        self.assertEqual(words(c.rpc(OP_SHADER_SOURCE, payload))[0], 1)
        self.assertEqual(words(c.rpc(self.ops['GLCOMPILESHADER'], u32(shader)))[0], 1)
        status = words(c.rpc(OP_GET_SHADERIV, u32(shader) + u32(GL_COMPILE_STATUS)))[0]
        log_response = c.rpc(OP_GET_SHADER_INFO_LOG, u32(shader) + u32(4096))
        self.assertEqual(status, 1, log_response[4:].decode('utf-8', 'replace'))

    def test_shader_triangle_reference_pixels(self):
        _, _, width, height = self.egl_context(64, 64)
        c = self.client
        self.assertEqual(words(c.rpc(OP_CLEAR_COLOR, f32(1) + f32(0) + f32(0) + f32(1)))[0], 1)
        self.assertEqual(words(c.rpc(OP_CLEAR, u32(GL_COLOR_BUFFER_BIT)))[0], 1)
        program = self.compile_program()
        location = struct.unpack('<i', c.rpc(
            OP_GET_ATTRIB_LOCATION, u32(program) + u32(len(b'a_pos\0')) + b'a_pos\0')[:4])[0]
        self.assertGreaterEqual(location, 0)
        generated = words(c.rpc(OP_GEN_OBJECTS, u32(0) + u32(1)))
        self.assertEqual(generated[0], 1)
        buffer = generated[1]
        self.assertEqual(words(c.rpc(self.ops['GLBINDBUFFER'], u32(GL_ARRAY_BUFFER) + u32(buffer)))[0], 1)
        vertices = struct.pack('<9f', -1, -1, 0, 1, -1, 0, 0, 1, 0)
        payload = u32(GL_ARRAY_BUFFER) + u32(len(vertices)) + u32(GL_STATIC_DRAW) + u32(len(vertices)) + vertices
        self.assertEqual(words(c.rpc(OP_BUFFER_DATA, payload))[0], 1)
        pointer = u32(location) + u32(3) + u32(GL_FLOAT) + u32(0) + u32(0) + u32(0)
        self.assertEqual(words(c.rpc(OP_VERTEX_ATTRIB_POINTER, pointer))[0], 1)
        self.assertEqual(words(c.rpc(self.ops['GLENABLEVERTEXATTRIBARRAY'], u32(location)))[0], 1)
        self.assertEqual(words(c.rpc(self.ops['GLDRAWARRAYS'], u32(GL_TRIANGLES) + u32(0) + u32(3)))[0], 1)
        self.assertEqual(words(c.rpc(OP_FINISH))[0], 1)
        pixels = self.read_pixels(width, height)

        def pixel(x, y):
            # glReadPixels row zero is the bottom row.
            offset = (y * width + x) * 4
            return tuple(pixels[offset:offset + 4])

        self.assertEqual(pixel(width // 2, height // 2), (0, 255, 0, 255))
        self.assertEqual(pixel(4, height - 4), (255, 0, 0, 255))
        self.assertEqual(words(c.rpc(self.ops['GLGETERROR']))[0], 0)
        c.rpc(OP_DELETE_OBJECTS, u32(0) + u32(1) + u32(buffer))


    def test_alpha_blending_reference_pixels(self):
        _, _, width, height = self.egl_context(64, 64)
        c = self.client
        self.assertEqual(words(c.rpc(OP_CLEAR_COLOR, f32(1) + f32(0) + f32(0) + f32(1)))[0], 1)
        self.assertEqual(words(c.rpc(OP_CLEAR, u32(GL_COLOR_BUFFER_BIT)))[0], 1)
        program = self.compile_program(alpha=0.5)
        location = struct.unpack('<i', c.rpc(
            OP_GET_ATTRIB_LOCATION, u32(program) + u32(len(b'a_pos\0')) + b'a_pos\0')[:4])[0]
        generated = words(c.rpc(OP_GEN_OBJECTS, u32(0) + u32(1)))
        buffer = generated[1]
        c.rpc(self.ops['GLBINDBUFFER'], u32(GL_ARRAY_BUFFER) + u32(buffer))
        vertices = struct.pack('<9f', -1, -1, 0, 1, -1, 0, 0, 1, 0)
        c.rpc(OP_BUFFER_DATA, u32(GL_ARRAY_BUFFER) + u32(len(vertices)) + u32(GL_STATIC_DRAW) + u32(len(vertices)) + vertices)
        c.rpc(OP_VERTEX_ATTRIB_POINTER, u32(location) + u32(3) + u32(GL_FLOAT) + u32(0) + u32(0) + u32(0))
        c.rpc(self.ops['GLENABLEVERTEXATTRIBARRAY'], u32(location))
        self.assertEqual(words(c.rpc(self.ops['GLENABLE'], u32(0x0BE2)))[0], 1)  # GL_BLEND
        self.assertEqual(words(c.rpc(self.ops['GLBLENDFUNCSEPARATE'], u32(0x0302) + u32(0x0303) + u32(0) + u32(1)))[0], 1)
        self.assertEqual(words(c.rpc(self.ops['GLDRAWARRAYS'], u32(GL_TRIANGLES) + u32(0) + u32(3)))[0], 1)
        c.rpc(OP_FINISH)
        pixels = self.read_pixels(width, height)
        offset = ((height // 2) * width + width // 2) * 4
        red, green, blue, alpha = pixels[offset:offset + 4]
        # 50% green over opaque red. Allow one least-significant bit for
        # implementation-specific rounding and fixed-point blending.
        self.assertLessEqual(abs(red - 128), 2)
        self.assertLessEqual(abs(green - 128), 2)
        self.assertEqual(blue, 0)
        self.assertEqual(alpha, 255)
        self.assertEqual(words(c.rpc(self.ops['GLGETERROR']))[0], 0)
        c.rpc(OP_DELETE_OBJECTS, u32(0) + u32(1) + u32(buffer))


    def test_scissor_clipping_reference_pixels(self):
        _, _, width, height = self.egl_context(64, 64)
        c = self.client
        c.rpc(OP_CLEAR_COLOR, f32(1) + f32(0) + f32(0) + f32(1))
        c.rpc(OP_CLEAR, u32(GL_COLOR_BUFFER_BIT))
        program = self.compile_program()
        location = struct.unpack('<i', c.rpc(
            OP_GET_ATTRIB_LOCATION, u32(program) + u32(len(b'a_pos\0')) + b'a_pos\0')[:4])[0]
        generated = words(c.rpc(OP_GEN_OBJECTS, u32(0) + u32(1)))
        buffer = generated[1]
        c.rpc(self.ops['GLBINDBUFFER'], u32(GL_ARRAY_BUFFER) + u32(buffer))
        vertices = struct.pack('<9f', -1, -1, 0, 1, -1, 0, 0, 1, 0)
        c.rpc(OP_BUFFER_DATA, u32(GL_ARRAY_BUFFER) + u32(len(vertices)) + u32(GL_STATIC_DRAW) + u32(len(vertices)) + vertices)
        c.rpc(OP_VERTEX_ATTRIB_POINTER, u32(location) + u32(3) + u32(GL_FLOAT) + u32(0) + u32(0) + u32(0))
        c.rpc(self.ops['GLENABLEVERTEXATTRIBARRAY'], u32(location))
        self.assertEqual(words(c.rpc(self.ops['GLENABLE'], u32(0x0C11)))[0], 1)  # GL_SCISSOR_TEST
        self.assertEqual(words(c.rpc(self.ops['GLSCISSOR'], u32(16) + u32(16) + u32(32) + u32(32)))[0], 1)
        c.rpc(self.ops['GLDRAWARRAYS'], u32(GL_TRIANGLES) + u32(0) + u32(3))
        c.rpc(OP_FINISH)
        pixels = self.read_pixels(width, height)

        def pixel(x, y):
            offset = (y * width + x) * 4
            return tuple(pixels[offset:offset + 4])

        self.assertEqual(pixel(32, 32), (0, 255, 0, 255))
        # This point is inside the unscissored triangle but outside the box.
        self.assertEqual(pixel(32, 4), (255, 0, 0, 255))
        self.assertEqual(words(c.rpc(self.ops['GLGETERROR']))[0], 0)
        c.rpc(OP_DELETE_OBJECTS, u32(0) + u32(1) + u32(buffer))



    def load_guest_shim(self):
        path = BUILD / 'libMali-hosttest.so'
        if not path.exists():
            build = subprocess.run(
                [str(ROOT / 'gpu-bridge' / 'build.sh')],
                cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                text=True, timeout=120)
            if build.returncode or not path.exists():
                self.skipTest('native-test guest shim is unavailable')
        os.environ['CHGP_HOST'] = '127.0.0.1'
        os.environ['CHGP_PORT'] = str(self.port)
        cls = type(self)
        if not hasattr(cls, 'guest_shim'):
            lib = ctypes.CDLL(str(path))
            for name in ('eglGetDisplay', 'eglCreateContext', 'eglCreatePbufferSurface'):
                getattr(lib, name).restype = ctypes.c_void_p
            for name in ('eglInitialize', 'eglChooseConfig', 'eglBindAPI', 'eglMakeCurrent',
                         'glUnmapBufferOES', 'glCreateShader', 'glCreateProgram', 'glGetError'):
                getattr(lib, name).restype = ctypes.c_uint
            lib.glMapBufferOES.restype = ctypes.c_void_p
            lib.glMapBufferRangeEXT.restype = ctypes.c_void_p
            lib.glGetAttribLocation.restype = ctypes.c_int
            cls.guest_shim = lib
        return cls.guest_shim

    def shim_rendering_context(self, width=64, height=64):
        lib = self.load_guest_shim()
        display = lib.eglGetDisplay(None)
        self.assertTrue(display)
        self.assertEqual(lib.eglInitialize(display, None, None), 1)
        self.assertEqual(lib.eglBindAPI(EGL_OPENGL_ES_API), 1)
        attrs = (ctypes.c_int * 13)(
            0x3024, 8, 0x3023, 8, 0x3022, 8, 0x3021, 8,
            0x3033, 1, 0x3040, 4, 0x3038)
        configs = (ctypes.c_void_p * 1)()
        count = ctypes.c_int()
        self.assertEqual(lib.eglChooseConfig(display, attrs, configs, 1, ctypes.byref(count)), 1)
        self.assertGreaterEqual(count.value, 1)
        ctx_attrs = (ctypes.c_int * 3)(EGL_CONTEXT_CLIENT_VERSION, 2, 0x3038)
        context = lib.eglCreateContext(display, configs[0], None, ctx_attrs)
        self.assertTrue(context)
        surf_attrs = (ctypes.c_int * 5)(0x3057, width, 0x3056, height, 0x3038)
        surface = lib.eglCreatePbufferSurface(display, configs[0], surf_attrs)
        self.assertTrue(surface)
        self.assertEqual(lib.eglMakeCurrent(display, surface, surface, context), 1)
        lib.glViewport(0, 0, width, height)
        self.addCleanup(lib.eglDestroyContext, display, context)
        self.addCleanup(lib.eglDestroySurface, display, surface)
        return lib, display, context, surface, width, height

    def shim_compile_program(self, lib):
        def compile_shader(shader_type, source):
            shader = lib.glCreateShader(shader_type)
            self.assertNotEqual(shader, 0)
            source += b'\0'
            strings = (ctypes.c_char_p * 1)(source)
            lengths = (ctypes.c_int * 1)(len(source))
            lib.glShaderSource(shader, 1, strings, lengths)
            lib.glCompileShader(shader)
            status = ctypes.c_int()
            lib.glGetShaderiv(shader, GL_COMPILE_STATUS, ctypes.byref(status))
            self.assertEqual(status.value, 1)
            return shader

        vertex = compile_shader(
            GL_VERTEX_SHADER,
            b'attribute vec3 a_pos;void main(){ gl_Position=vec4(a_pos,1.0); }')
        fragment = compile_shader(
            GL_FRAGMENT_SHADER,
            b'precision mediump float;void main(){ gl_FragColor=vec4(0.0,1.0,0.0,1.0); }')
        program = lib.glCreateProgram()
        self.assertNotEqual(program, 0)
        lib.glAttachShader(program, vertex)
        lib.glAttachShader(program, fragment)
        lib.glLinkProgram(program)
        status = ctypes.c_int()
        lib.glGetProgramiv(program, GL_LINK_STATUS, ctypes.byref(status))
        self.assertEqual(status.value, 1)
        lib.glUseProgram(program)
        return program

    def shim_triangle_pixels(self, lib, width, height):
        program = self.shim_compile_program(lib)
        location = lib.glGetAttribLocation(program, b'a_pos')
        self.assertGreaterEqual(location, 0)
        lib.glVertexAttribPointer(location, 3, GL_FLOAT, 0, 0, None)
        lib.glEnableVertexAttribArray(location)
        lib.glDrawArrays(GL_TRIANGLES, 0, 3)
        pixels = (ctypes.c_ubyte * (width * height * 4))()
        lib.glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels)
        return bytes(pixels)

    def test_client_memory_vertex_arrays_render_instead_of_crashing(self):
        # Regression test for the qemu SIGSEGV: pip's I420 renderer (and many
        # GLES2-era apps) pass client memory to glVertexAttribPointer with no
        # VBO bound. The shim must upload the vertex range into a scratch VBO
        # at draw time instead of letting Mesa dereference the foreign pointer.
        lib, _, _, _, width, height = self.shim_rendering_context()
        program = self.shim_compile_program(lib)
        location = lib.glGetAttribLocation(program, b'a_pos')
        self.assertGreaterEqual(location, 0)
        lib.glBindBuffer(GL_ARRAY_BUFFER, 0)
        vertices = (ctypes.c_float * 9)(-1, -1, 0, 1, -1, 0, 0, 1, 0)
        lib.glVertexAttribPointer(location, 3, GL_FLOAT, 0, 0,
                                  ctypes.cast(vertices, ctypes.c_void_p))
        lib.glEnableVertexAttribArray(location)
        lib.glDrawArrays(GL_TRIANGLES, 0, 3)
        pixels = (ctypes.c_ubyte * (width * height * 4))()
        lib.glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels)
        center = ((height // 2) * width + width // 2) * 4
        self.assertEqual(tuple(bytes(pixels)[center:center + 4]), (0, 255, 0, 255))
        self.assertEqual(lib.glGetError(), 0)
        # A second draw after mutating the client memory must pick up the new
        # data (the scratch VBO is refreshed per draw).
        vertices[4] = 2.0  # push the bottom-right vertex off-screen
        lib.glDrawArrays(GL_TRIANGLES, 0, 3)
        lib.glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels)
        right = ((height // 2) * width + (width - 2)) * 4
        self.assertEqual(tuple(bytes(pixels)[right:right + 4]), (0, 0, 0, 0))
        self.assertEqual(lib.glGetError(), 0)

    def test_guest_mapped_buffer_uploads_renderable_vertices(self):
        lib, _, _, _, width, height = self.shim_rendering_context()
        buffer = ctypes.c_uint()
        lib.glGenBuffers(1, ctypes.byref(buffer))
        self.assertNotEqual(buffer.value, 0)
        lib.glBindBuffer(GL_ARRAY_BUFFER, buffer.value)
        vertices = struct.pack('<9f', -1, -1, 0, 1, -1, 0, 0, 1, 0)
        lib.glBufferData(GL_ARRAY_BUFFER, len(vertices), None, GL_STATIC_DRAW)
        mapped = lib.glMapBufferOES(GL_ARRAY_BUFFER, 0x88B9)  # GL_WRITE_ONLY_OES
        self.assertTrue(mapped)
        ctypes.memmove(mapped, vertices, len(vertices))
        pointer = ctypes.c_void_p()
        lib.glGetBufferPointervOES(GL_ARRAY_BUFFER, 0x88BD, ctypes.byref(pointer))
        self.assertEqual(pointer.value, mapped)
        state = ctypes.c_int()
        lib.glGetBufferParameteriv(GL_ARRAY_BUFFER, 0x88BC, ctypes.byref(state))
        self.assertEqual(state.value, 1)
        self.assertEqual(lib.glUnmapBufferOES(GL_ARRAY_BUFFER), 1)
        lib.glGetBufferParameteriv(GL_ARRAY_BUFFER, 0x88BC, ctypes.byref(state))
        self.assertEqual(state.value, 0)

        pixels = self.shim_triangle_pixels(lib, width, height)
        center = ((height // 2) * width + width // 2) * 4
        self.assertEqual(tuple(pixels[center:center + 4]), (0, 255, 0, 255))
        self.assertEqual(lib.glGetError(), 0)
        lib.glDeleteBuffers(1, ctypes.byref(buffer))

    def test_guest_map_buffer_range_flush_and_readback_state(self):
        lib, _, _, _, width, height = self.shim_rendering_context()
        buffer = ctypes.c_uint()
        lib.glGenBuffers(1, ctypes.byref(buffer))
        self.assertNotEqual(buffer.value, 0)
        lib.glBindBuffer(GL_ARRAY_BUFFER, buffer.value)
        vertices = struct.pack('<9f', -1, -1, 0, 1, -1, 0, 0, 1, 0)
        lib.glBufferData(GL_ARRAY_BUFFER, len(vertices), None, GL_STATIC_DRAW)

        write_flush = lib.glMapBufferRangeEXT(GL_ARRAY_BUFFER, 0, len(vertices), 0x12)
        self.assertTrue(write_flush)
        self.assertFalse(lib.glMapBufferOES(GL_ARRAY_BUFFER, 0x88B9))
        ctypes.memmove(write_flush, vertices, len(vertices))
        lib.glFlushMappedBufferRangeEXT(GL_ARRAY_BUFFER, 0, len(vertices))
        self.assertEqual(lib.glUnmapBufferOES(GL_ARRAY_BUFFER), 1)

        read_only = lib.glMapBufferRangeEXT(GL_ARRAY_BUFFER, 0, len(vertices), 0x1)
        self.assertTrue(read_only)
        self.assertEqual(struct.unpack('<f', ctypes.string_at(read_only, 4))[0], -1.0)
        self.assertEqual(lib.glUnmapBufferOES(GL_ARRAY_BUFFER), 1)

        explicit = lib.glMapBufferRangeEXT(GL_ARRAY_BUFFER, 0, len(vertices), 0x12)
        self.assertTrue(explicit)
        ctypes.memmove(explicit, vertices, len(vertices))
        lib.glFlushMappedBufferRangeEXT(GL_ARRAY_BUFFER, 0, len(vertices))
        self.assertEqual(lib.glUnmapBufferOES(GL_ARRAY_BUFFER), 1)

        pixels = self.shim_triangle_pixels(lib, width, height)
        center = ((height // 2) * width + width // 2) * 4
        self.assertEqual(tuple(pixels[center:center + 4]), (0, 255, 0, 255))
        self.assertEqual(lib.glGetError(), 0)
        lib.glDeleteBuffers(1, ctypes.byref(buffer))

    def upload_triangle_vbo(self, lib, vertices):
        buffer = ctypes.c_uint()
        lib.glGenBuffers(1, ctypes.byref(buffer))
        self.assertNotEqual(buffer.value, 0)
        lib.glBindBuffer(GL_ARRAY_BUFFER, buffer.value)
        lib.glBufferData(GL_ARRAY_BUFFER, len(vertices), vertices, GL_STATIC_DRAW)
        return buffer

    def test_guest_vertex_array_objects_isolate_attrib_state(self):
        lib, _, _, _, width, height = self.shim_rendering_context()
        program = self.shim_compile_program(lib)
        location = lib.glGetAttribLocation(program, b'a_pos')
        self.assertGreaterEqual(location, 0)
        center_triangle = struct.pack('<9f', -1, -1, 0, 1, -1, 0, 0, 1, 0)
        corner_triangle = struct.pack('<9f', -1, -1, 0, -0.5, -1, 0, -1, -0.5, 0)

        arrays = (ctypes.c_uint * 2)()
        lib.glGenVertexArraysOES(2, arrays)
        self.assertNotEqual(arrays[0], 0)
        self.assertNotEqual(arrays[1], 0)
        self.assertNotEqual(arrays[0], arrays[1])
        # Generated names only become true vertex array objects at first bind.
        self.assertEqual(lib.glIsVertexArrayOES(arrays[0]), 0)
        self.assertEqual(lib.glIsVertexArrayOES(0), 0)

        center_vbo = self.upload_triangle_vbo(lib, center_triangle)
        lib.glBindVertexArrayOES(arrays[0])
        self.assertEqual(lib.glIsVertexArrayOES(arrays[0]), 1)
        lib.glVertexAttribPointer(location, 3, GL_FLOAT, 0, 0, None)
        lib.glEnableVertexAttribArray(location)

        corner_vbo = self.upload_triangle_vbo(lib, corner_triangle)
        lib.glBindVertexArrayOES(arrays[1])
        lib.glVertexAttribPointer(location, 3, GL_FLOAT, 0, 0, None)
        lib.glEnableVertexAttribArray(location)

        center = ((height // 2) * width + width // 2) * 4

        def render_center_pixel():
            lib.glClearColor(ctypes.c_float(0), ctypes.c_float(0),
                             ctypes.c_float(0), ctypes.c_float(1))
            lib.glClear(GL_COLOR_BUFFER_BIT)
            lib.glDrawArrays(GL_TRIANGLES, 0, 3)
            pixels = (ctypes.c_ubyte * (width * height * 4))()
            lib.glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels)
            return tuple(bytes(pixels)[center:center + 4])

        lib.glBindVertexArrayOES(arrays[0])
        self.assertEqual(render_center_pixel(), (0, 255, 0, 255))
        lib.glBindVertexArrayOES(arrays[1])
        self.assertEqual(render_center_pixel(), (0, 0, 0, 255))
        lib.glBindVertexArrayOES(arrays[0])
        self.assertEqual(render_center_pixel(), (0, 255, 0, 255))
        self.assertEqual(lib.glGetError(), 0)

        lib.glBindVertexArrayOES(0)
        lib.glDeleteVertexArraysOES(2, arrays)
        self.assertEqual(lib.glIsVertexArrayOES(arrays[0]), 0)
        lib.glDeleteBuffers(1, ctypes.byref(center_vbo))
        lib.glDeleteBuffers(1, ctypes.byref(corner_vbo))

    def test_guest_discard_and_invalidate_are_conformant_noops(self):
        lib, _, _, _, width, height = self.shim_rendering_context()
        color = ctypes.c_uint(0x8CE0)  # GL_COLOR_ATTACHMENT0
        lib.glDiscardFramebufferEXT(0x8D40, 1, ctypes.byref(color))  # GL_FRAMEBUFFER
        lib.glInvalidateFramebuffer(0x8D40, 1, ctypes.byref(color))
        lib.glInvalidateSubFramebuffer(0x8D40, 1, ctypes.byref(color), 0, 0, width, height)
        lib.glInvalidateTexImage(1, 0)
        lib.glInvalidateTexSubImage(1, 0, 0, 0, 0, 1, 1, 1)
        lib.glInvalidateBufferData(1)
        lib.glInvalidateBufferSubData(1, 0, 4)
        self.assertEqual(lib.glGetError(), 0)

    def test_guest_sampled_texture_renders_exact_texels(self):
        lib, _, _, _, width, height = self.shim_rendering_context()

        def compile_shader(shader_type, source):
            shader = lib.glCreateShader(shader_type)
            source += b'\0'
            strings = (ctypes.c_char_p * 1)(source)
            lib.glShaderSource(shader, 1, strings, None)
            lib.glCompileShader(shader)
            status = ctypes.c_int()
            lib.glGetShaderiv(shader, 0x8B81, ctypes.byref(status))  # GL_COMPILE_STATUS
            self.assertEqual(status.value, 1)
            return shader

        vertex = compile_shader(
            0x8B31,  # GL_VERTEX_SHADER
            b'attribute vec2 a_uv;varying vec2 v_uv;'
            b'void main(){v_uv=a_uv;gl_Position=vec4(a_uv*2.0-1.0,0.0,1.0);}')
        fragment = compile_shader(
            0x8B30,  # GL_FRAGMENT_SHADER
            b'precision mediump float;uniform sampler2D u_tex;varying vec2 v_uv;'
            b'void main(){gl_FragColor=texture2D(u_tex,v_uv);}')
        program = lib.glCreateProgram()
        lib.glAttachShader(program, vertex)
        lib.glAttachShader(program, fragment)
        lib.glLinkProgram(program)
        status = ctypes.c_int()
        lib.glGetProgramiv(program, GL_LINK_STATUS, ctypes.byref(status))
        self.assertEqual(status.value, 1)
        lib.glUseProgram(program)

        texture = ctypes.c_uint()
        lib.glGenTextures(1, ctypes.byref(texture))
        lib.glBindTexture(GL_TEXTURE_2D, texture.value)
        lib.glTexParameteri(GL_TEXTURE_2D, 0x2801, 0x2600)  # MIN_FILTER=NEAREST
        lib.glTexParameteri(GL_TEXTURE_2D, 0x2800, 0x2600)  # MAG_FILTER=NEAREST
        # texel(0,0)=red, texel(1,0)=green, texel(0,1)=blue, texel(1,1)=white
        texels = bytes([
            255, 0, 0, 255, 0, 255, 0, 255,
            0, 0, 255, 255, 255, 255, 255, 255,
        ])
        lib.glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA,
                         GL_UNSIGNED_BYTE, texels)

        uvs = struct.pack('<12f', 0, 0, 1, 0, 0, 1, 1, 0, 1, 1, 0, 1)
        buffer = ctypes.c_uint()
        lib.glGenBuffers(1, ctypes.byref(buffer))
        lib.glBindBuffer(GL_ARRAY_BUFFER, buffer.value)
        lib.glBufferData(GL_ARRAY_BUFFER, len(uvs), uvs, GL_STATIC_DRAW)
        location = lib.glGetAttribLocation(program, b'a_uv')
        self.assertGreaterEqual(location, 0)
        lib.glVertexAttribPointer(location, 2, GL_FLOAT, 0, 0, None)
        lib.glEnableVertexAttribArray(location)
        lib.glDrawArrays(GL_TRIANGLES, 0, 6)

        pixels = (ctypes.c_ubyte * (width * height * 4))()
        lib.glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels)
        pixels = bytes(pixels)

        def fb_pixel(fx, fy):
            x = int(width * fx)
            y = int(height * fy)
            off = (y * width + x) * 4
            return tuple(pixels[off:off + 4])

        self.assertEqual(fb_pixel(0.25, 0.25), (255, 0, 0, 255))
        self.assertEqual(fb_pixel(0.75, 0.25), (0, 255, 0, 255))
        self.assertEqual(fb_pixel(0.25, 0.75), (0, 0, 255, 255))
        self.assertEqual(fb_pixel(0.75, 0.75), (255, 255, 255, 255))
        self.assertEqual(lib.glGetError(), 0)
        lib.glDeleteTextures(1, ctypes.byref(texture))
        lib.glDeleteBuffers(1, ctypes.byref(buffer))

    def test_readpixels_with_pack_alignment_one(self):
        self.egl_context(16, 16)
        c = self.client
        # GLES2 guarantees GL_RGBA and one implementation-dependent colour
        # read format. Exercise the tightly packed RGB path only when this
        # host implementation actually advertises RGB as that format.
        fmt_response = c.rpc(OP_GET_INTEGERV, u32(0x8B9B) + u32(1))  # IMPLEMENTATION_COLOR_READ_FORMAT
        read_format = words(fmt_response)[1]
        if read_format != 0x1907:
            self.skipTest(f'host implementation read format is {read_format:#x}, not GL_RGB')
        self.assertEqual(words(c.rpc(OP_PIXEL_STOREI, u32(0x0D05) + u32(1)))[0], 1)
        c.rpc(OP_CLEAR_COLOR, f32(1) + f32(0) + f32(0) + f32(1))
        c.rpc(OP_CLEAR, u32(GL_COLOR_BUFFER_BIT))
        size = 3 * 3 * 3
        payload = (u32(0) + u32(0) + u32(3) + u32(3) +
                   u32(0x1907) + u32(GL_UNSIGNED_BYTE) + u32(size))
        response = c.rpc(OP_READ_PIXELS, payload)
        self.assertEqual(words(response[:4])[0], size)
        self.assertEqual(tuple(response[4:7]), (255, 0, 0))
        self.assertEqual(words(c.rpc(self.ops['GLGETERROR']))[0], 0)

    def test_texture_upload_with_unpack_alignment_one(self):
        self.egl_context(16, 16)
        c = self.client
        generated = words(c.rpc(OP_GEN_OBJECTS, u32(1) + u32(1)))
        self.assertEqual(generated[0], 1)
        texture = generated[1]
        self.assertEqual(words(c.rpc(self.ops['GLBINDTEXTURE'], u32(GL_TEXTURE_2D) + u32(texture)))[0], 1)
        self.assertEqual(words(c.rpc(OP_PIXEL_STOREI, u32(GL_UNPACK_ALIGNMENT) + u32(1)))[0], 1)
        # A 3x3 RGB image has nine-byte rows. With alignment one the tightly
        # packed upload is 27 bytes; the default alignment of four would use
        # padded twelve-byte rows. This is the case Chromium uses for tightly
        # packed data and must be accepted as a real GLES state change rather
        # than dropped by the shim.
        data = bytes((i * 7 + 31) & 0xff for i in range(27))
        payload = (u32(GL_TEXTURE_2D) + u32(0) + u32(0x1907) + u32(3) + u32(3) +
                   u32(0) + u32(0x1907) + u32(GL_UNSIGNED_BYTE) + u32(len(data)) + data)
        self.assertEqual(words(c.rpc(OP_TEX_IMAGE_2D, payload))[0], 1)
        self.assertEqual(words(c.rpc(self.ops['GLGETERROR']))[0], 0)
        c.rpc(OP_DELETE_OBJECTS, u32(1) + u32(1) + u32(texture))


if __name__ == '__main__':
    unittest.main()
