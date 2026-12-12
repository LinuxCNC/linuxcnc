#    Copyright 2007 John Kasunich and Jeff Epler
#
#    This program is free software; you can redistribute it and/or modify
#    it under the terms of the GNU General Public License as published by
#    the Free Software Foundation; either version 2 of the License, or
#    (at your option) any later version.
#
#    This program is distributed in the hope that it will be useful,
#    but WITHOUT ANY WARRANTY; without even the implied warranty of
#    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
#    GNU General Public License for more details.
#
#    You should have received a copy of the GNU General Public License
#    along with this program; if not, write to the Free Software
#    Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

import ctypes.util
import hal
import inspect
import linuxcnc
from math import *
import operator
import os
import signal
import struct
import sys
import tkinter

from OpenGL.GL import *

_registered_stats = []
_stats_fresh = False
_render_pass = "opaque"
_has_transparent = False

# ---------------------------------------------------------------------------
# Pure-Python Column-Major 4x4 Matrix Stack & Camera Math (OpenGL 3.3 Core)
# ---------------------------------------------------------------------------
_IDENTITY_4X4 = (
    1.0, 0.0, 0.0, 0.0,
    0.0, 1.0, 0.0, 0.0,
    0.0, 0.0, 1.0, 0.0,
    0.0, 0.0, 0.0, 1.0,
)
_matrix_stack = [list(_IDENTITY_4X4)]
_proj_matrix = list(_IDENTITY_4X4)
_view_matrix = list(_IDENTITY_4X4)
_inv_view_matrix = list(_IDENTITY_4X4)


def _mat4_mul(a, b):
    """Multiplies two column-major 16-element 4x4 matrices (a * b)."""
    out = [0.0] * 16
    for col in range(4):
        c4 = col * 4
        b0, b1, b2, b3 = b[c4], b[c4 + 1], b[c4 + 2], b[c4 + 3]
        out[c4] = a[0] * b0 + a[4] * b1 + a[8] * b2 + a[12] * b3
        out[c4 + 1] = a[1] * b0 + a[5] * b1 + a[9] * b2 + a[13] * b3
        out[c4 + 2] = a[2] * b0 + a[6] * b1 + a[10] * b2 + a[14] * b3
        out[c4 + 3] = a[3] * b0 + a[7] * b1 + a[11] * b2 + a[15] * b3
    return out


def _mat4_invert(m):
    """Inverts an affine rigid/uniform-scale 4x4 column-major matrix."""
    r00, r01, r02 = m[0], m[1], m[2]
    r10, r11, r12 = m[4], m[5], m[6]
    r20, r21, r22 = m[8], m[9], m[10]
    tx, ty, tz = m[12], m[13], m[14]
    return [
        r00, r10, r20, 0.0,
        r01, r11, r21, 0.0,
        r02, r12, r22, 0.0,
        -(tx * r00 + ty * r01 + tz * r02),
        -(tx * r10 + ty * r11 + tz * r12),
        -(tx * r20 + ty * r21 + tz * r22),
        1.0,
    ]


def _mat4_to_rows(m):
    """Converts a column-major 16-element list into legacy 4x4 row-of-columns format."""
    return [
        [m[0], m[1], m[2], m[3]],
        [m[4], m[5], m[6], m[7]],
        [m[8], m[9], m[10], m[11]],
        [m[12], m[13], m[14], m[15]],
    ]


def _rows_to_mat4(rows):
    """Converts a legacy 4x4 row-of-columns matrix into a column-major 16-element list."""
    return [
        rows[0][0], rows[0][1], rows[0][2], rows[0][3],
        rows[1][0], rows[1][1], rows[1][2], rows[1][3],
        rows[2][0], rows[2][1], rows[2][2], rows[2][3],
        rows[3][0], rows[3][1], rows[3][2], rows[3][3],
    ]


def _mat4_perspective(fovy_deg, aspect, znear, zfar):
    f = 1.0 / tan(radians(fovy_deg) * 0.5)
    nf = 1.0 / (znear - zfar)
    return [
        f / aspect, 0.0, 0.0, 0.0,
        0.0, f, 0.0, 0.0,
        0.0, 0.0, (zfar + znear) * nf, -1.0,
        0.0, 0.0, 2.0 * zfar * znear * nf, 0.0,
    ]


def _mat4_ortho(left, right, bottom, top, znear, zfar):
    rl = 1.0 / (right - left)
    tb = 1.0 / (top - bottom)
    fn = 1.0 / (zfar - znear)
    return [
        2.0 * rl, 0.0, 0.0, 0.0,
        0.0, 2.0 * tb, 0.0, 0.0,
        0.0, 0.0, -2.0 * fn, 0.0,
        -(right + left) * rl, -(top + bottom) * tb, -(zfar + znear) * fn, 1.0,
    ]


def _mat4_normal_3x3(mv):
    """Computes the 9-element column-major inverse-transpose 3x3 normal matrix from MV."""
    a00, a01, a02 = mv[0], mv[1], mv[2]
    a10, a11, a12 = mv[4], mv[5], mv[6]
    a20, a21, a22 = mv[8], mv[9], mv[10]

    c00 = a11 * a22 - a12 * a21
    c01 = -(a10 * a22 - a12 * a20)
    c02 = a10 * a21 - a11 * a20

    c10 = -(a01 * a22 - a02 * a21)
    c11 = a00 * a22 - a02 * a20
    c12 = -(a00 * a21 - a01 * a20)

    c20 = a01 * a12 - a02 * a11
    c21 = -(a00 * a12 - a02 * a10)
    c22 = a00 * a11 - a01 * a10

    det = a00 * c00 + a01 * c01 + a02 * c02
    if abs(det) < 1e-12:
        return (1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0)
    inv_det = 1.0 / det
    return (
        c00 * inv_det, c01 * inv_det, c02 * inv_det,
        c10 * inv_det, c11 * inv_det, c12 * inv_det,
        c20 * inv_det, c21 * inv_det, c22 * inv_det,
    )


def _load_matrix(m):
    _matrix_stack[-1] = list(m)


def _push_matrix():
    _matrix_stack.append(list(_matrix_stack[-1]))


def _pop_matrix():
    if len(_matrix_stack) > 1:
        _matrix_stack.pop()


def _current_matrix():
    return _matrix_stack[-1]


def _translate(x, y, z):
    m = _matrix_stack[-1]
    fx, fy, fz = float(x), float(y), float(z)
    m[12] += m[0] * fx + m[4] * fy + m[8] * fz
    m[13] += m[1] * fx + m[5] * fy + m[9] * fz
    m[14] += m[2] * fx + m[6] * fy + m[10] * fz
    m[15] += m[3] * fx + m[7] * fy + m[11] * fz


def _scale(sx, sy, sz):
    m = _matrix_stack[-1]
    fx, fy, fz = float(sx), float(sy), float(sz)
    m[0] *= fx; m[1] *= fx; m[2] *= fx; m[3] *= fx
    m[4] *= fy; m[5] *= fy; m[6] *= fy; m[7] *= fy
    m[8] *= fz; m[9] *= fz; m[10] *= fz; m[11] *= fz


def _rotate(angle_deg, x, y, z):
    if angle_deg == 0.0:
        return
    m = _matrix_stack[-1]
    rad = radians(angle_deg)
    c = cos(rad)
    s = sin(rad)
    if x == 1.0 and y == 0.0 and z == 0.0:
        m4, m5, m6, m7 = m[4], m[5], m[6], m[7]
        m8, m9, m10, m11 = m[8], m[9], m[10], m[11]
        m[4] = m4 * c + m8 * s;   m[8] = m8 * c - m4 * s
        m[5] = m5 * c + m9 * s;   m[9] = m9 * c - m5 * s
        m[6] = m6 * c + m10 * s;  m[10] = m10 * c - m6 * s
        m[7] = m7 * c + m11 * s;  m[11] = m11 * c - m7 * s
        return
    if x == 0.0 and y == 1.0 and z == 0.0:
        m0, m1, m2, m3 = m[0], m[1], m[2], m[3]
        m8, m9, m10, m11 = m[8], m[9], m[10], m[11]
        m[0] = m0 * c - m8 * s;   m[8] = m0 * s + m8 * c
        m[1] = m1 * c - m9 * s;   m[9] = m1 * s + m9 * c
        m[2] = m2 * c - m10 * s;  m[10] = m2 * s + m10 * c
        m[3] = m3 * c - m11 * s;  m[11] = m3 * s + m11 * c
        return
    if x == 0.0 and y == 0.0 and z == 1.0:
        m0, m1, m2, m3 = m[0], m[1], m[2], m[3]
        m4, m5, m6, m7 = m[4], m[5], m[6], m[7]
        m[0] = m0 * c + m4 * s;   m[4] = m4 * c - m0 * s
        m[1] = m1 * c + m5 * s;   m[5] = m5 * c - m1 * s
        m[2] = m2 * c + m6 * s;   m[6] = m6 * c - m2 * s
        m[3] = m3 * c + m7 * s;   m[7] = m7 * c - m3 * s
        return

    length = sqrt(x * x + y * y + z * z)
    if length < 1e-12:
        return
    ux, uy, uz = x / length, y / length, z / length
    omc = 1.0 - c
    r = [
        ux * ux * omc + c,      uy * ux * omc + uz * s, uz * ux * omc - uy * s, 0.0,
        ux * uy * omc - uz * s, uy * uy * omc + c,      uz * uy * omc + ux * s, 0.0,
        ux * uz * omc + uy * s, uy * uz * omc - ux * s, uz * uz * omc + c,      0.0,
        0.0,                    0.0,                    0.0,                    1.0,
    ]
    _matrix_stack[-1] = _mat4_mul(m, r)


def _mult_matrix(m):
    _matrix_stack[-1] = _mat4_mul(_matrix_stack[-1], m)

# ---------------------------------------------------------------------------
# OpenGL 3.3 Core Profile Shaders & VBO/VAO Mesh Cache
# ---------------------------------------------------------------------------
_LIT_VERT_SRC = """#version 330 core
layout(location = 0) in vec3 a_pos;
layout(location = 1) in vec3 a_normal;

uniform mat4 u_mvp;
uniform mat4 u_mv;
uniform mat3 u_normal_mat;

out vec3 v_normal_eye;

void main() {
    v_normal_eye = normalize(u_normal_mat * a_normal);
    gl_Position = u_mvp * vec4(a_pos, 1.0);
}
"""

_LIT_FRAG_SRC = """#version 330 core
in vec3 v_normal_eye;

uniform vec4 u_color;
uniform vec3 u_emission;

out vec4 frag_color;

void main() {
    vec3 n = normalize(v_normal_eye);
    if (!gl_FrontFacing) {
        n = -n;
    }

    // Two directional lights tuned halfway between legacy and bright shader
    vec3 l0_dir = normalize(vec3(1.0, 0.0, 0.8));
    vec3 l1_dir = normalize(vec3(-1.0, -1.0, 0.3));

    float diff0 = max(dot(n, l0_dir), 0.0);
    float diff1 = max(dot(n, l1_dir), 0.0);

    vec3 ambient = vec3(0.24) * u_color.rgb;
    vec3 diffuse = (diff0 * vec3(0.68, 0.68, 0.58) + diff1 * vec3(0.22, 0.22, 0.42)) * u_color.rgb;
    vec3 rgb = min(ambient + diffuse + u_emission, vec3(1.0));

    frag_color = vec4(rgb, u_color.a);
}
"""

_FLAT_VERT_SRC = """#version 330 core
layout(location = 0) in vec3 a_pos;

uniform mat4 u_mvp;

void main() {
    gl_Position = u_mvp * vec4(a_pos, 1.0);
}
"""

_FLAT_FRAG_SRC = """#version 330 core
uniform vec4 u_color;
out vec4 frag_color;

void main() {
    frag_color = u_color;
}
"""

_HUD_VERT_SRC = """#version 330 core
layout(location = 0) in vec2 a_pos;
layout(location = 1) in vec2 a_uv;

uniform mat4 u_proj;
out vec2 v_uv;

void main() {
    v_uv = a_uv;
    gl_Position = u_proj * vec4(a_pos, 0.0, 1.0);
}
"""

_HUD_FRAG_SRC = """#version 330 core
in vec2 v_uv;

uniform vec4 u_color;
uniform sampler2D u_tex;
uniform int u_use_tex;

out vec4 frag_color;

void main() {
    if (u_use_tex != 0) {
        float a = texture(u_tex, v_uv).r;
        if (a < 0.01) {
            discard;
        }
        a = smoothstep(0.02, 0.95, a);
        frag_color = vec4(u_color.rgb, u_color.a * a);
    } else {
        frag_color = u_color;
    }
}
"""

_BG_VERT_SRC = """#version 330 core
out vec2 v_uv;
void main() {
    vec2 pos = vec2((gl_VertexID == 1) ? 3.0 : -1.0,
                    (gl_VertexID == 2) ? 3.0 : -1.0);
    v_uv = pos * 0.5 + 0.5;
    gl_Position = vec4(pos, 0.9999, 1.0);
}
"""

_BG_FRAG_SRC = """#version 330 core
in vec2 v_uv;
uniform vec3 u_top_color;
uniform vec3 u_bottom_color;
out vec4 frag_color;
void main() {
    float t = clamp(v_uv.y, 0.0, 1.0);
    frag_color = vec4(mix(u_bottom_color, u_top_color, t), 1.0);
}
"""

_SHADOW_VERT_SRC = """#version 330 core
layout(location = 0) in vec3 a_pos;
uniform mat4 u_mvp;
out vec2 v_uv;
void main() {
    v_uv = a_pos.xy * 2.0;  // maps [-0.5, 0.5]^2 to [-1, 1]^2
    gl_Position = u_mvp * vec4(a_pos, 1.0);
}
"""

_SHADOW_FRAG_SRC = """#version 330 core
in vec2 v_uv;
uniform float u_opacity;
out vec4 frag_color;
void main() {
    float r = length(v_uv);
    if (r > 1.0) {
        discard;
    }
    float falloff = 1.0 - smoothstep(0.15, 1.0, r);
    frag_color = vec4(0.0, 0.0, 0.0, u_opacity * falloff * falloff);
}
"""

_active_prog = 0

class _ShaderProgram:
    """Compiles and caches an OpenGL 3.3 Core GLSL shader program and uniform locations."""
    def __init__(self, vert_src, frag_src):
        vs = self._compile(GL_VERTEX_SHADER, vert_src)
        fs = self._compile(GL_FRAGMENT_SHADER, frag_src)
        prog = glCreateProgram()
        glAttachShader(prog, vs)
        glAttachShader(prog, fs)
        glLinkProgram(prog)
        glDeleteShader(vs)
        glDeleteShader(fs)
        if not glGetProgramiv(prog, GL_LINK_STATUS):
            log = glGetProgramInfoLog(prog).decode("utf-8", errors="replace")
            glDeleteProgram(prog)
            raise RuntimeError("Vismach Shader Link Error:\n%s" % log)
        self.prog = prog
        self._uniforms = {}
        self._m16 = (GLfloat * 16)()
        self._m9 = (GLfloat * 9)()

    @staticmethod
    def _compile(shader_type, src):
        sh = glCreateShader(shader_type)
        glShaderSource(sh, src)
        glCompileShader(sh)
        if not glGetShaderiv(sh, GL_COMPILE_STATUS):
            log = glGetShaderInfoLog(sh).decode("utf-8", errors="replace")
            glDeleteShader(sh)
            raise RuntimeError("Vismach Shader Compile Error:\n%s" % log)
        return sh

    def use(self):
        global _active_prog
        if _active_prog != self.prog:
            _active_prog = self.prog
            glUseProgram(self.prog)

    def loc(self, name):
        u = self._uniforms.get(name)
        if u is None:
            u = glGetUniformLocation(self.prog, name)
            self._uniforms[name] = u
        return u

    def set_mat4(self, name, m16):
        buf = self._m16
        buf[:] = m16
        glUniformMatrix4fv(self.loc(name), 1, GL_FALSE, buf)

    def set_mat3(self, name, m9):
        buf = self._m9
        buf[:] = m9
        glUniformMatrix3fv(self.loc(name), 1, GL_FALSE, buf)

    def set_vec4(self, name, x, y, z, w):
        glUniform4f(self.loc(name), float(x), float(y), float(z), float(w))

    def set_vec3(self, name, x, y, z):
        glUniform3f(self.loc(name), float(x), float(y), float(z))

    def set_int(self, name, val):
        glUniform1i(self.loc(name), int(val))

    def set_float(self, name, val):
        glUniform1f(self.loc(name), float(val))


class _VBOMesh:
    """Holds an OpenGL 3.3 Core VAO + VBO for interleaved (pos, normal) or pos-only geometry."""
    def __init__(self, floats, stride_floats=6, mode=GL_TRIANGLES):
        self.mode = mode
        self.stride_floats = stride_floats
        self.vertex_count = len(floats) // stride_floats
        self.vao = None
        self.vbo = None
        self.aabb = None
        if self.vertex_count == 0:
            return
        if self.vertex_count > 0:
            xs = floats[0::stride_floats]
            ys = floats[1::stride_floats]
            zs = floats[2::stride_floats]
            self.aabb = ((min(xs), max(xs)), (min(ys), max(ys)), (min(zs), max(zs)))
        self.vao = glGenVertexArrays(1)
        self.vbo = glGenBuffers(1)
        glBindVertexArray(self.vao)
        glBindBuffer(GL_ARRAY_BUFFER, self.vbo)
        raw = struct.pack("<%df" % len(floats), *floats)
        glBufferData(GL_ARRAY_BUFFER, len(raw), raw, GL_STATIC_DRAW)

        stride_bytes = stride_floats * 4
        glEnableVertexAttribArray(0)
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride_bytes, ctypes.c_void_p(0))
        if stride_floats >= 6:
            glEnableVertexAttribArray(1)
            glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, stride_bytes, ctypes.c_void_p(12))

        glBindBuffer(GL_ARRAY_BUFFER, 0)
        glBindVertexArray(0)

    def draw(self):
        if self.vao is None or self.vertex_count == 0:
            return
        glBindVertexArray(self.vao)
        glDrawArrays(self.mode, 0, self.vertex_count)
        glBindVertexArray(0)

    def delete(self):
        if self.vbo is not None:
            glDeleteBuffers(1, [self.vbo])
            self.vbo = None
        if self.vao is not None:
            glDeleteVertexArrays(1, [self.vao])
            self.vao = None


class _GL33Renderer:
    """Central Core Profile shader & cached unit-primitive state."""
    def __init__(self):
        self.lit = None
        self.flat = None
        self.hud = None
        self.color = [1.0, 1.0, 1.0, 1.0]
        self.emission = [0.0, 0.0, 0.0]
        self._last_lit_color = None
        self._last_lit_emission = None
        self._last_flat_color = None
        self.unit_meshes = {}
        self.bg_grad = None
        self._empty_vao = None
        self.shadow = None
        self._bounds = None

    def init(self):
        self._last_lit_color = None
        self._last_lit_emission = None
        self._last_flat_color = None
        if self.lit is not None:
            return
        self.lit = _ShaderProgram(_LIT_VERT_SRC, _LIT_FRAG_SRC)
        self.flat = _ShaderProgram(_FLAT_VERT_SRC, _FLAT_FRAG_SRC)
        self.hud = _ShaderProgram(_HUD_VERT_SRC, _HUD_FRAG_SRC)
        self.bg_grad = _ShaderProgram(_BG_VERT_SRC, _BG_FRAG_SRC)
        if self._empty_vao is None:
            self._empty_vao = glGenVertexArrays(1)
        self.shadow = _ShaderProgram(_SHADOW_VERT_SRC, _SHADOW_FRAG_SRC)

    def draw_gradient(self, top_rgb, bottom_rgb):
        if self.bg_grad is None or self._empty_vao is None:
            return
        glDepthMask(GL_FALSE)
        glDisable(GL_DEPTH_TEST)
        self.bg_grad.use()
        self.bg_grad.set_vec3("u_top_color", *top_rgb)
        self.bg_grad.set_vec3("u_bottom_color", *bottom_rgb)
        glBindVertexArray(self._empty_vao)
        glDrawArrays(GL_TRIANGLES, 0, 3)
        glBindVertexArray(0)
        glEnable(GL_DEPTH_TEST)
        glDepthMask(GL_TRUE)

    def draw_lit(self, mesh):
        global _has_transparent
        if self.lit is None or mesh is None:
            return
        if self.color[3] < 1.0:
            _has_transparent = True
            if _render_pass == "opaque":
                return
        elif _render_pass == "transparent":
            return
        mv = _current_matrix()
        mvp = _mat4_mul(_proj_matrix, mv)
        nmat = _mat4_normal_3x3(mv)
        self.lit.use()
        self.lit.set_mat4("u_mvp", mvp)
        self.lit.set_mat4("u_mv", mv)
        self.lit.set_mat3("u_normal_mat", nmat)
        col = tuple(self.color)
        if col != self._last_lit_color:
            self._last_lit_color = col
            self.lit.set_vec4("u_color", *col)
        em = tuple(self.emission)
        if em != self._last_lit_emission:
            self._last_lit_emission = em
            self.lit.set_vec3("u_emission", *em)
        if self._bounds is not None and mesh.aabb is not None:
            wm = _mat4_mul(_inv_view_matrix, mv)
            (x0, x1), (y0, y1), (z0, z1) = mesh.aabb
            b = self._bounds
            for px in (x0, x1):
                for py in (y0, y1):
                    for pz in (z0, z1):
                        wx = wm[0] * px + wm[4] * py + wm[8] * pz + wm[12]
                        wy = wm[1] * px + wm[5] * py + wm[9] * pz + wm[13]
                        wz = wm[2] * px + wm[6] * py + wm[10] * pz + wm[14]
                        if b[0] is None or wz < b[0]:
                            b[0] = wz
                        r = hypot(wx, wy)
                        if r > b[1]:
                            b[1] = r
        mesh.draw()

    def draw_flat(self, mesh):
        global _has_transparent
        if self.flat is None or mesh is None:
            return
        if self.color[3] < 1.0:
            _has_transparent = True
            if _render_pass == "opaque":
                return
        elif _render_pass == "transparent":
            return
        mvp = _mat4_mul(_proj_matrix, _current_matrix())
        self.flat.use()
        self.flat.set_mat4("u_mvp", mvp)
        col = tuple(self.color)
        if col != self._last_flat_color:
            self._last_flat_color = col
            self.flat.set_vec4("u_color", *col)
        mesh.draw()

    def get_unit_arc_ring(self, r_in=0.75, r_out=1.0, span_deg=27.0, segs=12):
        key = ("ring", r_in, r_out, span_deg, segs)
        m = self.unit_meshes.get(key)
        if m is None:
            floats = []
            a0 = radians(-span_deg * 0.5)
            da = radians(span_deg) / segs
            for i in range(segs):
                t0, t1 = a0 + i * da, a0 + (i + 1) * da
                c0, s0, c1, s1 = cos(t0), sin(t0), cos(t1), sin(t1)
                floats.extend([
                    r_in * c0, r_in * s0, 0.0,  r_out * c0, r_out * s0, 0.0,  r_out * c1, r_out * s1, 0.0,
                    r_in * c0, r_in * s0, 0.0,  r_out * c1, r_out * s1, 0.0,  r_in * c1, r_in * s1, 0.0,
                ])
            m = _VBOMesh(floats, stride_floats=3, mode=GL_TRIANGLES)
            self.unit_meshes[key] = m
        return m

    def get_unit_pill(self, aspect=2.1, segs=12):
        """Cached 2D rounded capsule in [-0.5*aspect..0.5*aspect] x [-0.5..0.5]."""
        key = ("pill", aspect, segs)
        m = self.unit_meshes.get(key)
        if m is None:
            r = 0.5
            cx_off = max(0.0, aspect * 0.5 - r)
            pts = []
            for i in range(segs + 1):
                a = radians(-90.0 + 180.0 * i / segs)
                pts.append((cx_off + r * cos(a), r * sin(a)))
            for i in range(segs + 1):
                a = radians(90.0 + 180.0 * i / segs)
                pts.append((-cx_off + r * cos(a), r * sin(a)))
            floats = []
            for i in range(len(pts)):
                p0, p1 = pts[i], pts[(i + 1) % len(pts)]
                floats.extend([0.0, 0.0, 0.0, p0[0], p0[1], 0.0, p1[0], p1[1], 0.0])
            m = _VBOMesh(floats, stride_floats=3, mode=GL_TRIANGLES)
            self.unit_meshes[key] = m
        return m

    def get_unit_cylinder(self, slices=32):
        key = ("cyl", slices)
        m = self.unit_meshes.get(key)
        if m is None:
            floats = []
            for i in range(slices):
                a0 = (2.0 * pi * i) / slices
                a1 = (2.0 * pi * (i + 1)) / slices
                c0, s0 = cos(a0), sin(a0)
                c1, s1 = cos(a1), sin(a1)
                # Side quad (2 triangles), Z in, radius 1
                floats.extend([
                    c0, s0, 0.0, c0, s0, 0.0,
                    c1, s1, 0.0, c1, s1, 0.0,
                    c1, s1, 1.0, c1, s1, 0.0,
                    c0, s0, 0.0, c0, s0, 0.0,
                    c1, s1, 1.0, c1, s1, 0.0,
                    c0, s0, 1.0, c0, s0, 0.0,
                ])
            m = _VBOMesh(floats, stride_floats=6, mode=GL_TRIANGLES)
            self.unit_meshes[key] = m
        return m

    def get_unit_disk(self, slices=32):
        key = ("disk", slices)
        m = self.unit_meshes.get(key)
        if m is None:
            floats = []
            for i in range(slices):
                a0 = (2.0 * pi * i) / slices
                a1 = (2.0 * pi * (i + 1)) / slices
                floats.extend([
                    0.0, 0.0, 0.0, 0.0, 0.0, 1.0,
                    cos(a0), sin(a0), 0.0, 0.0, 0.0, 1.0,
                    cos(a1), sin(a1), 0.0, 0.0, 0.0, 1.0,
                ])
            m = _VBOMesh(floats, stride_floats=6, mode=GL_TRIANGLES)
            self.unit_meshes[key] = m
        return m

    def get_unit_sphere(self, slices=32, stacks=16):
        key = ("sphere", slices, stacks)
        m = self.unit_meshes.get(key)
        if m is None:
            floats = []
            for st in range(stacks):
                phi0 = pi * st / stacks - pi * 0.5
                phi1 = pi * (st + 1) / stacks - pi * 0.5
                cp0, sp0 = cos(phi0), sin(phi0)
                cp1, sp1 = cos(phi1), sin(phi1)
                for sl in range(slices):
                    th0 = 2.0 * pi * sl / slices
                    th1 = 2.0 * pi * (sl + 1) / slices
                    ct0, st0 = cos(th0), sin(th0)
                    ct1, st1 = cos(th1), sin(th1)

                    p00 = (cp0 * ct0, cp0 * st0, sp0)
                    p10 = (cp0 * ct1, cp0 * st1, sp0)
                    p11 = (cp1 * ct1, cp1 * st1, sp1)
                    p01 = (cp1 * ct0, cp1 * st0, sp1)

                    for p in (p00, p10, p11, p00, p11, p01):
                        floats.extend([p[0], p[1], p[2], p[0], p[1], p[2]])
            m = _VBOMesh(floats, stride_floats=6, mode=GL_TRIANGLES)
            self.unit_meshes[key] = m
        return m

    def get_unit_box(self):
        key = ("box",)
        m = self.unit_meshes.get(key)
        if m is None:
            # Unit cube [0, 1]^3 with outward face normals
            faces = [
                ((0, 0, -1), ((0, 0, 0), (0, 1, 0), (1, 1, 0), (1, 0, 0))),
                ((0, 0,  1), ((0, 0, 1), (1, 0, 1), (1, 1, 1), (0, 1, 1))),
                ((0, -1, 0), ((0, 0, 0), (1, 0, 0), (1, 0, 1), (0, 0, 1))),
                ((0,  1, 0), ((0, 1, 0), (0, 1, 1), (1, 1, 1), (1, 1, 0))),
                ((-1, 0, 0), ((0, 0, 0), (0, 0, 1), (0, 1, 1), (0, 1, 0))),
                (( 1, 0, 0), ((1, 0, 0), (1, 1, 0), (1, 1, 1), (1, 0, 1))),
            ]
            floats = []
            for n, (v0, v1, v2, v3) in faces:
                for v in (v0, v1, v2, v0, v2, v3):
                    floats.extend([v[0], v[1], v[2], n[0], n[1], n[2]])
            m = _VBOMesh(floats, stride_floats=6, mode=GL_TRIANGLES)
            self.unit_meshes[key] = m
        return m

    def get_unit_quad(self):
        key = ("quad",)
        m = self.unit_meshes.get(key)
        if m is None:
            # Unit XY quad [-0.5, 0.5]^2 at Z=0 with +Z normal
            floats = [
                -0.5, -0.5, 0.0, 0.0, 0.0, 1.0,
                 0.5, -0.5, 0.0, 0.0, 0.0, 1.0,
                 0.5,  0.5, 0.0, 0.0, 0.0, 1.0,
                -0.5, -0.5, 0.0, 0.0, 0.0, 1.0,
                 0.5,  0.5, 0.0, 0.0, 0.0, 1.0,
                -0.5,  0.5, 0.0, 0.0, 0.0, 1.0,
            ]
            m = _VBOMesh(floats, stride_floats=6, mode=GL_TRIANGLES)
            self.unit_meshes[key] = m
        return m

    def draw_floor_shadow(self, radius, z_offset=0.0, opacity=0.38):
        if self.shadow is None:
            return
        _push_matrix()
        _translate(0.0, 0.0, float(z_offset))
        _scale(float(radius) * 2.0, float(radius) * 2.0, 1.0)
        mvp = _mat4_mul(_proj_matrix, _current_matrix())
        _pop_matrix()

        glEnable(GL_BLEND)
        glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE)
        glDepthMask(GL_FALSE)
        glEnable(GL_POLYGON_OFFSET_FILL)
        glPolygonOffset(1.0, 1.0)

        self.shadow.use()
        self.shadow.set_mat4("u_mvp", mvp)
        self.shadow.set_float("u_opacity", float(opacity))
        self.get_unit_quad().draw()

        glDisable(GL_POLYGON_OFFSET_FILL)
        glDepthMask(GL_TRUE)
        glDisable(GL_BLEND)

_gl33 = _GL33Renderer()


_EXPR_MATH = {
    "sin": sin, "cos": cos, "tan": tan,
    "asin": asin, "acos": acos, "atan": atan, "atan2": atan2,
    "hypot": hypot, "sqrt": sqrt, "pi": pi, "tau": tau, "e": e,
    "abs": abs, "min": min, "max": max, "round": round,
    "floor": floor, "ceil": ceil, "fmod": fmod,
    "pow": pow, "exp": exp, "log": log, "log10": log10,
    "radians": radians, "degrees": degrees,
}

def _register_stat(st):
    """Registers a linuxcnc.stat instance for once-per-frame polling."""
    if isinstance(st, linuxcnc.stat) and st not in _registered_stats:
        _registered_stats.append(st)

def _check_stats_ready():
    """Verifies at startup that all registered linuxcnc.stat instances can poll."""
    # Objects used in parts or Hud are already registered during scene construction
    # (including local builder scopes and imported sub-assemblies). Scan main()'s
    # caller globals as well to catch instances used only in function=... callbacks.
    if not _registered_stats:
        try:
            caller_globals = sys._getframe(2).f_globals
            for val in caller_globals.values():
                if isinstance(val, linuxcnc.stat):
                    _register_stat(val)
        except ValueError:
            pass

    for st in _registered_stats:
        try:
            st.poll()
        except linuxcnc.error as exc:
            sys.stderr.write(
                "Vismach Error: Cannot poll linuxcnc.stat (%s). "
                "Is LinuxCNC running?\n" % exc
            )
            raise SystemExit(1)

def poll_all_stats():
    """Polls all registered linuxcnc.stat instances once per update/redraw cycle."""
    global _stats_fresh
    if _stats_fresh:
        return
    for st in _registered_stats:
        try:
            st.poll()
        except linuxcnc.error:
            pass
    _stats_fresh = True

def _is_valid_prefix_obj(obj):
    return isinstance(obj, (hal.component, linuxcnc.stat, dict)) or obj is hal

def _capture_caller_prefixes():
    """Snapshots valid prefix objects (hal.component, linuxcnc.stat, hal, dict) from caller scope."""
    prefixes = {"hal": hal}
    frame = inspect.currentframe()
    try:
        caller = frame.f_back
        while caller is not None and caller.f_globals.get("__name__") == __name__:
            caller = caller.f_back
        if caller is not None:
            for scope in (caller.f_globals, caller.f_locals):
                for k, v in scope.items():
                    if not k.startswith("_") and _is_valid_prefix_obj(v):
                        prefixes[k] = v
                        if isinstance(v, linuxcnc.stat):
                            _register_stat(v)
    finally:
        del frame
    return prefixes

def _split_comp(args):
    """Detects an optional leading prefix (None, hal.component, linuxcnc.stat, hal, dict) in *args."""
    if args and (args[0] is None or _is_valid_prefix_obj(args[0])):
        if isinstance(args[0], linuxcnc.stat):
            _register_stat(args[0])
        return args[0], args[1:]
    return None, args

def _make_hal_pin_getter(pin_name):
    last_val = 0.0
    ever_read = False
    warned = False
    def _get():
        nonlocal last_val, ever_read, warned
        try:
            last_val = hal.get_value(pin_name)
            ever_read = True
        except RuntimeError:
            if not ever_read and not warned:
                warned = True
                sys.stderr.write("Vismach warning: HAL pin %r not found\n" % pin_name)
        return last_val
    return _get

def _make_attr_getter(obj, attr_path):
    """Creates a fast getter for 'attr' or 'attr[idx]' on a prefix object."""
    if isinstance(obj, hal.component):
        def _get_comp_pin(c=obj, p=attr_path):
            try:
                return c[p]
            except KeyError as exc:
                raise KeyError("Pin %r not found in HAL component" % p) from exc
        return _get_comp_pin
    if obj is hal:
        return _make_hal_pin_getter(attr_path)
    if isinstance(obj, dict):
        if "[" not in attr_path:
            return lambda d=obj, k=attr_path: d[k]
        head, tail = attr_path.split("[", 1)
        code = compile("_d[%r][%s" % (head, tail), "<vismach-dict>", "eval")
        return lambda c=code, d=obj: eval(c, {"__builtins__": None}, {"_d": d})
    if isinstance(obj, linuxcnc.stat):
        _register_stat(obj)
    if "[" not in attr_path:
        getter = operator.attrgetter(attr_path)
        return lambda o=obj, g=getter: g(o)
    code = compile("_o." + attr_path, "<vismach-stat>", "eval")
    return lambda c=code, o=obj: eval(c, {"__builtins__": None}, {"_o": o})

def _resolve_token(token, explicit_prefix, prefix_cache):
    """Resolves a single 'prefix.attr' or bare 'attr' token into a zero-arg getter."""
    if explicit_prefix is not None:
        if "." in token:
            head, rest = token.split(".", 1)
            if head in prefix_cache and prefix_cache[head] is explicit_prefix:
                return _make_attr_getter(explicit_prefix, rest)
            if head in prefix_cache:
                return _make_attr_getter(prefix_cache[head], rest)
        return _make_attr_getter(explicit_prefix, token)

    if "." not in token:
        raise ValueError("No prefix passed: expected 'prefix.attribute', got %r" % token)

    head, rest = token.split(".", 1)
    if head not in prefix_cache:
        raise NameError("Prefix %r not found in caller scope" % head)
    return _make_attr_getter(prefix_cache[head], rest)

def _compile_arg(val, explicit_prefix, prefix_cache):
    """
    Compiles a static value, 'prefix.attr' string, or '{prefix.attr}' math/conditional
    expression into a zero-arg callable with {"__builtins__": None}.
    """
    if not isinstance(val, str):
        return lambda: val

    s = val.strip()

    if "{" in s or "}" in s:
        getters = []
        parts = []
        i = 0
        n = len(s)
        while i < n:
            open_idx = s.find("{", i)
            if open_idx == -1:
                parts.append(s[i:])
                break
            close_idx = s.find("}", open_idx + 1)
            if close_idx == -1:
                raise SyntaxError("Vismach Error: Unmatched '{' in expression %r" % val)
            parts.append(s[i:open_idx])
            token = s[open_idx + 1:close_idx].strip()
            slot = "__v%d" % len(getters)
            getters.append(_resolve_token(token, explicit_prefix, prefix_cache))
            parts.append(slot)
            i = close_idx + 1

        py_expr = "".join(parts)
        try:
            code = compile(py_expr, "<vismach-expr>", "eval")
        except SyntaxError as exc:
            raise SyntaxError("Vismach Error: Cannot compile expression %r: %s" % (val, exc)) from exc

        # Thread-local reusable env avoids both dict allocations and cross-thread races
        tls = threading.local()
        slots = [("__v%d" % idx, fn) for idx, fn in enumerate(getters)]

        def _eval_expr():
            env = getattr(tls, "env", None)
            if env is None:
                env = dict(_EXPR_MATH)
                tls.env = env
            for slot, fn in slots:
                env[slot] = fn()
            return eval(code, {"__builtins__": None}, env)

        return _eval_expr

    return _resolve_token(s, explicit_prefix, prefix_cache)


class Collection(object):
    def __init__(self, parts):
        self.parts = parts
        self.vol = 0

    def _build_steps(self):
        steps = []
        for p in self.parts:
            if isinstance(p, Color):
                steps.append(p.traverse)
                continue
            for name in ("apply", "capture", "draw", "traverse", "unapply"):
                fn = getattr(p, name, None)
                if fn is not None:
                    steps.append(fn)
        self._steps = steps
        self._steps_parts = list(self.parts)
        return steps

    def traverse(self):
        steps = getattr(self, "_steps", None)
        if steps is None or self._steps_parts != self.parts:
            steps = self._build_steps()
        for fn in steps:
            fn()

    def volume(self):
        if hasattr(self, "vol") and self.vol != 0:
            vol = self.vol
        else:
            vol = sum(part.volume() for part in self.parts if hasattr(part, "volume"))
        return vol

    # a collection consisting of overlapping parts will have an incorrect
    # volume, because overlapping volumes will be counted twice.  If the
    # correct volume is known, it can be set using this method
    def set_volume(self,vol):
        self.vol = vol;


def _cross3(a, b):
    return [a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]]

def _polar3(v, stretch=1.0):
    raw_len = sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2])
    length = raw_len * stretch
    axis = (1, 0, 0) if hypot(v[0], v[1]) <= 1e-9 * raw_len else _cross3(v, (0, 0, 1))
    angle = -atan2(hypot(v[0], v[1]), v[2]) * 180.0 / pi
    return (length, angle, axis)

class ArgsBase(object):
    """Resolves static values, 'prefix.attr' paths, and '{prefix.attr}' expressions."""
    def __init__(self, *args):
        if args and (args[0] is None or _is_valid_prefix_obj(args[0])):
            comp, rest = args[0], args[1:]
            if isinstance(comp, linuxcnc.stat):
                _register_stat(comp)
        else:
            comp, rest = _split_comp(args)

        self.comp = comp
        self._args = rest
        if not any(isinstance(v, str) for v in rest):
            self._static_vals = list(rest)
            self._resolvers = None
        else:
            self._static_vals = None
            prefix_cache = _capture_caller_prefixes()
            self._resolvers = [_compile_arg(v, comp, prefix_cache) for v in rest]

    def coords(self):
        if self._static_vals is not None:
            return self._static_vals
        return [fn() for fn in self._resolvers]

    def cross(self, a, b):
        return _cross3(a, b)

    def polar(self, v, stretch=1.0):
        return _polar3(v, stretch)

# legacy used in: /rotarydelta.py:61:class HexPrismZ(CoordsBase)
CoordsBase = ArgsBase


class Translate(Collection, ArgsBase):
    """
    Supports:
      - Translate(parts, [comp,] x, y, z)
      - Translate(parts, [comp,] var, x, y, z)
    """
    def __init__(self, parts, *args):
        self.parts = parts
        comp, rest = _split_comp(args)
        if len(rest) == 3:
            x, y, z = rest
            ArgsBase.__init__(self, comp, 1, x, y, z)
        elif len(rest) == 4:
            var, x, y, z = rest
            ArgsBase.__init__(self, comp, var, x, y, z)
        else:
            raise TypeError("Translate expects (parts, [comp,] [var,] x, y, z)")

    def apply(self):
        v, x, y, z = self.coords()
        _push_matrix()
        _translate(x * v, y * v, z * v)

    def unapply(self):
        _pop_matrix()


class VectorTranslate(Collection, ArgsBase):
    """
    Supports:
      - VectorTranslate(parts, [comp,] xvar, yvar, zvar, scale=1)
    """
    def __init__(self, parts, *args, **kwargs):
        self.parts = parts
        comp, rest = _split_comp(args)
        if len(rest) == 3:
            x, y, z = rest
            sc = kwargs.pop("scale", 1)
        elif len(rest) == 4:
            x, y, z, sc = rest
        else:
            raise TypeError("VectorTranslate expects (parts, [comp,] xvar, yvar, zvar[, scale])")
        if kwargs:
            raise TypeError("VectorTranslate got unexpected keyword argument(s): %s" % ", ".join(kwargs))
        ArgsBase.__init__(self, comp, x, y, z, sc)

    def apply(self):
        x, y, z, sc = self.coords()
        _push_matrix()
        _translate(sc * x, sc * y, sc * z)

    def unapply(self):
        _pop_matrix()


HalTranslate = Translate
HalVectorTranslate = VectorTranslate


class Scale(Collection, ArgsBase):
    """
    Unifies legacy classes:
      - Scale(parts, x, y, z)
      - HalScale(parts, comp, x, y, z, var)
    """
    def __init__(self, parts, *args):
        self.parts = parts
        comp, rest = _split_comp(args)
        if len(rest) == 3:
            x, y, z = rest
            factor = 1
        elif len(rest) == 4:
            x, y, z, factor = rest
        else:
            raise TypeError("Scale expects (parts, [comp,] x, y, z[, var])")
        ArgsBase.__init__(self, comp, x, y, z, factor)

    def apply(self):
        x, y, z, factor = self.coords()
        _push_matrix()
        _scale(x * factor, y * factor, z * factor)

    def unapply(self):
        _pop_matrix()

HalScale = Scale


class Rotate(Collection, ArgsBase):
    """
    Unifies legacy classes:
      - Rotate(parts, th, x, y, z)
      - HalRotate(parts, comp, var, th, x, y, z)
      - HalVectorRotate(parts, comp, var, th, x, y, z)
    """
    def __init__(self, parts, *args):
        self.parts = parts
        comp, rest = _split_comp(args)
        if comp is not None and len(rest) == 5:
            var, th, x, y, z = rest
            ArgsBase.__init__(self, comp, var, th, x, y, z)
        elif len(rest) == 4:
            th, x, y, z = rest
            ArgsBase.__init__(self, comp, 1, th, x, y, z)
        else:
            raise TypeError("Rotate expects (parts, [comp, var,] th, x, y, z)")

    def apply(self):
        if hasattr(self, "get_values"):
            # Legacy subclass pattern (e.g. HalRotateNutation) overriding get_values()
            c_vals = self.coords()
            var = c_vals[0] if isinstance(c_vals, (list, tuple)) else c_vals
            th, x, y, z = self.get_values()
        else:
            var, th, x, y, z = self.coords()
        _push_matrix()
        _rotate(th * var, x, y, z)

    def unapply(self):
        _pop_matrix()

HalRotate = Rotate
HalVectorRotate = Rotate


_EULER_AXES = {
    131: ((1, 0, 0), (0, 0, 1), (1, 0, 0)),
    121: ((1, 0, 0), (0, 1, 0), (1, 0, 0)),
    212: ((0, 1, 0), (1, 0, 0), (0, 1, 0)),
    232: ((0, 1, 0), (0, 0, 1), (0, 1, 0)),
    323: ((0, 0, 1), (0, 1, 0), (0, 0, 1)),
    313: ((0, 0, 1), (1, 0, 0), (0, 0, 1)),
    123: ((1, 0, 0), (0, 1, 0), (0, 0, 1)),
    132: ((1, 0, 0), (0, 0, 1), (0, 1, 0)),
    213: ((0, 1, 0), (1, 0, 0), (0, 0, 1)),
    231: ((0, 1, 0), (0, 0, 1), (1, 0, 0)),
    321: ((0, 0, 1), (0, 1, 0), (1, 0, 0)),
    312: ((0, 0, 1), (1, 0, 0), (0, 1, 0)),
}


class RotateEuler(Collection, ArgsBase):
    """Replaces legacy class HalRotateEuler(parts, [comp,] th1, th2, th3, order=123)."""
    def __init__(self, parts, *args, order=123):
        self.parts = parts
        comp, rest = _split_comp(args)
        if len(rest) == 4:
            th1, th2, th3, order = rest
        elif len(rest) == 3:
            th1, th2, th3 = rest
        else:
            raise TypeError("RotateEuler expects (parts, [comp,] th1, th2, th3[, order])")
        ArgsBase.__init__(self, comp, order, th1, th2, th3)

    def apply(self):
        order, th1, th2, th3 = self.coords()
        order = int(order)
        _push_matrix()
        axes = _EULER_AXES.get(order)
        if axes is not None:
            a1, a2, a3 = axes
            _rotate(th1, *a1)
            _rotate(th2, *a2)
            _rotate(th3, *a3)

    def unapply(self):
        _pop_matrix()

HalRotateEuler = RotateEuler


class Show(Collection, ArgsBase):
    """
    Replaces legacy class HalShow(parts, [comp,] const, var, scaleby_true=1, scaleby_false=0).
    """
    def __init__(self, parts, *args, scaleby_true=1, scaleby_false=0):
        self.parts = parts
        comp, rest = _split_comp(args)
        if len(rest) == 2:
            const, var = rest
        elif len(rest) == 3:
            const, var, scaleby_true = rest
        elif len(rest) == 4:
            const, var, scaleby_true, scaleby_false = rest
        else:
            raise TypeError(
                "Show expects (parts, [prefix,] const, var[, scaleby_true[, scaleby_false]])"
            )
        ArgsBase.__init__(self, comp, const, var, scaleby_true, scaleby_false)

    def apply(self):
        const, var, scaleby_true, scaleby_false = self.coords()
        _push_matrix()
        if const == var:
            _scale(scaleby_true, scaleby_true, scaleby_true)
        else:
            _scale(scaleby_false, scaleby_false, scaleby_false)

    def unapply(self):
        _pop_matrix()

HalShow = Show


def matmul(a, b):
    """Multiplies two 4x4 transformation matrices."""
    out = [[0.0] * 4 for _ in range(4)]
    for i in range(4):
        for j in range(4):
            out[i][j] = (
                a[i][0] * b[0][j]
                + a[i][1] * b[1][j]
                + a[i][2] * b[2][j]
                + a[i][3] * b[3][j]
            )
    return out

def invert(src):
    '''' function to invert a transform matrix based on
    http://steve.hollasch.net/cgindex/math/matrix/afforthinv.c with simplifications since
    we don't do scaling.
    This function inverts a 4x4 matrix that is affine and orthogonal. In other words,
    the perspective components are [0 0 0 1], and the basis vectors are orthogonal to
    each other. In addition, the matrix must not do scaling'''
    r00, r01, r02 = src[0][0], src[0][1], src[0][2]
    r10, r11, r12 = src[1][0], src[1][1], src[1][2]
    r20, r21, r22 = src[2][0], src[2][1], src[2][2]
    tx, ty, tz = src[3][0], src[3][1], src[3][2]
    return [
        [r00, r10, r20, 0.0],
        [r01, r11, r21, 0.0],
        [r02, r12, r22, 0.0],
        [
            -(tx * r00 + ty * r01 + tz * r02),
            -(tx * r10 + ty * r11 + tz * r12),
            -(tx * r20 + ty * r21 + tz * r22),
            1.0,
        ],
    ]


class Track(Collection):
    """
    Translates parts to point1 and aligns their +Z axis toward point2
    relative to the world Capture frame without camera-space jitter.
    Supports:
      - Track(parts, position, target, world)
      - Track(parts, prefix, position, target, world)
    """
    def __init__(self, parts, *args):
        self.parts = parts
        _, rest = _split_comp(args)
        if len(rest) != 3:
            raise TypeError("Track expects (parts, [prefix,] position, target, world)")
        self.point1, self.point2, self.world = rest

    def apply(self):
        # Compute point1 and point2 in pure world coordinates so camera pan/orbit
        # cannot introduce floating-point cancellation or jitter.
        w_inv = _mat4_invert(self.world.world_t)
        p1 = _mat4_mul(w_inv, self.point1.world_t)
        p2 = _mat4_mul(w_inv, self.point2.world_t)

        dx = p2[12] - p1[12]
        dy = p2[13] - p1[13]
        dz = p2[14] - p1[14]
        horiz = hypot(dx, dy)
        length = hypot(horiz, dz)

        _push_matrix()
        # Move into the world Capture frame, then to point1
        _mult_matrix(self.world.world_t)
        _translate(p1[12], p1[13], p1[14])

        if length > 1e-12:
            # Align +Z axis with (dx, dy, dz) using atan2 for full precision near 0 and 180 deg
            tilt_deg = degrees(atan2(horiz, dz))
            if horiz > 1e-12:
                _rotate(tilt_deg, -dy / horiz, dx / horiz, 0.0)
            elif dz < 0.0:
                _rotate(180.0, 1.0, 0.0, 0.0)

    def unapply(self):
        _pop_matrix()


def _is_parts_list(obj):
    if isinstance(obj, Collection):
        return True
    if isinstance(obj, (list, tuple)):
        if len(obj) == 0:
            return True
        if len(obj) not in (3, 4):
            return True
        return hasattr(obj[0], "traverse") or hasattr(obj[0], "draw")
    return False

class Color(Collection, ArgsBase):
    """Sets RGBA color and optional emissive glow on parts."""
    def __init__(self, *args, **kwargs):
        if len(args) == 2 and not _is_parts_list(args[0]) and _is_parts_list(args[1]):
            self._legacy_mode = True
            self._legacy_color = args[0]
            Collection.__init__(self, args[1])
            return

        self._legacy_mode = False
        parts = args[0]
        Collection.__init__(self, parts)
        prefix, rest = _split_comp(args[1:])
        if not rest:
            raise TypeError("Color expects (parts, [prefix,] color[, glow])")
        color = rest[0]
        glow = rest[1] if len(rest) > 1 else kwargs.get("glow", 0.0)

        c_vals = list(color)
        if len(c_vals) == 3:
            c_vals.append(1.0)
        elif len(c_vals) != 4:
            raise TypeError("Color expects [R, G, B] or [R, G, B, A]")

        ArgsBase.__init__(self, prefix, c_vals[0], c_vals[1], c_vals[2], c_vals[3], glow)

    def traverse(self):
        global _has_transparent
        self.apply()
        try:
            super().traverse()
        finally:
            self.unapply()

    def apply(self):
        global _has_transparent
        self._prev_color = list(_gl33.color)
        self._prev_emission = list(_gl33.emission)

        if self._legacy_mode:
            c = self._legacy_color
            r, g, b = float(c[0]), float(c[1]), float(c[2])
            _gl33.color = [r, g, b, 1.0]
            _gl33.emission = [0.0, 0.0, 0.0]
            return

        r, g, b, a, glow = self.coords()
        r, g, b = float(r), float(g), float(b)
        a = max(0.0, min(1.0, float(a)))
        glow = max(0.0, min(1.0, float(glow)))

        _gl33.color = [r, g, b, a * self._prev_color[3]]
        _gl33.emission = [r * glow, g * glow, b * glow]

    def unapply(self):
        _gl33.color = self._prev_color
        _gl33.emission = self._prev_emission


HalColor = Color


def _split_prefix_and_args(args, expected_counts):
    prefix, vals = _split_comp(args)
    if len(vals) <= 1 and len(vals) not in expected_counts:
        return prefix, vals
    if len(vals) not in expected_counts:
        raise TypeError("Expected %s arguments (plus optional prefix), got %d" % (expected_counts, len(vals)))
    return prefix, vals


def _apply_normal_or_basis(origin, vec_z, vec_x=None):
    """Pushes a matrix aligned to an origin + Z-normal (and optional X-direction)."""
    ox, oy, oz = origin
    if vec_x is None:
        _, angle, axis = _polar3(vec_z)
        _push_matrix()
        _translate(ox, oy, oz)
        _rotate(angle, *axis)
    else:
        xx, xy, xz = vec_x
        zx, zy, zz = vec_z
        yx, yy, yz = _cross3(vec_z, vec_x)
        m_col = [
            xx, xy, xz, 0.0,
            yx, yy, yz, 0.0,
            zx, zy, zz, 0.0,
            ox, oy, oz, 1.0,
        ]
        _push_matrix()
        _mult_matrix(m_col)


class Line(CoordsBase):
    """Cylinder connecting (x1, y1, z1) to (x2, y2, z2) with stretch and radius r."""
    def __init__(self, *args):
        prefix, vals = _split_prefix_and_args(args, (6, 7, 8))
        if len(vals) == 6:
            vals = tuple(vals) + (1.0, 1.0)
        elif len(vals) == 7:
            vals = tuple(vals) + (1.0,)
        self._origin = vals[:3]
        super().__init__(prefix, *vals)

    def polar(self, p2, stretch):
        x1, y1, z1 = self._origin
        dx = p2[0] - x1
        dy = p2[1] - y1
        dz = p2[2] - z1
        length = sqrt(dx * dx + dy * dy + dz * dz) * stretch
        if length == 0:
            return 0, 0, (1, 0, 0)
        axis = (1, 0, 0) if hypot(dx, dy) < 0.001 else self.cross((dx, dy, dz), (0, 0, 1))
        angle = -atan2(hypot(dx, dy), dz) * 180.0 / pi
        return length, angle, axis

    def draw(self):
        x1, y1, z1, x2, y2, z2, stretch, r = self.coords()
        length, angle, axis = self.polar([x2, y2, z2], stretch)
        _push_matrix()
        try:
            _translate(x1, y1, z1)
            _rotate(angle, *axis)
            _scale(r, r, length)
            _gl33.draw_lit(_gl33.get_unit_cylinder())
        finally:
            _pop_matrix()

HalLine = Line


_grid_mesh_cache = {}

def _get_grid_mesh(size):
    key = round(float(size), 5)
    mesh = _grid_mesh_cache.get(key)
    if mesh is None:
        s = abs(float(size))
        # Legacy Vismach drew grid lines every 10 units (capped at 200 divisions per side)
        d = max(10.0, s / 200.0) if s > 0 else 10.0
        n = int(round(s / d))
        verts = []
        for i in range(-n, n + 1):
            p = i * d
            verts.extend([p, -s, 0.0, p, s, 0.0])
            verts.extend([-s, p, 0.0, s, p, 0.0])
        mesh = _VBOMesh(verts, stride_floats=3, mode=GL_LINES)
        _grid_mesh_cache[key] = mesh
    return mesh

class Grid(CoordsBase):
    """Reference grid in XY, from normal, or from normal+X-direction."""
    def __init__(self, *args):
        prefix, vals = _split_prefix_and_args(args, (0, 1, 6, 7, 9, 10))
        if len(vals) in (0, 6, 9):
            vals = tuple(vals) + (500.0,)
        self._mode = {1: "xy", 7: "normal", 10: "basis"}[len(vals)]
        super().__init__(prefix, *vals)

    def draw(self):
        if self._mode == "xy":
            (s,) = self.coords()
            _push_matrix()
        elif self._mode == "normal":
            ox, oy, oz, nx, ny, nz, s = self.coords()
            _apply_normal_or_basis((ox, oy, oz), (nx, ny, nz))
        else:
            ox, oy, oz, xx, xy, xz, zx, zy, zz, s = self.coords()
            _apply_normal_or_basis((ox, oy, oz), (zx, zy, zz), (xx, xy, xz))
        try:
            orig = list(_gl33.color)
            _gl33.color = [orig[0] * 0.55, orig[1] * 0.55, orig[2] * 0.55, orig[3]]
            _gl33.draw_flat(_get_grid_mesh(s))
            _gl33.color = orig
        finally:
            _pop_matrix()

HalGrid = Grid
HalGridFromNormal = Grid
HalGridFromNormalAndDirection = Grid


class Plane(CoordsBase):
    """Square plane from normal or normal+X-direction."""
    def __init__(self, *args):
        prefix, vals = _split_prefix_and_args(args, (6, 7, 9, 10))
        if len(vals) in (6, 9):
            vals = tuple(vals) + (500.0,)
        self._mode = {7: "normal", 10: "basis"}[len(vals)]
        super().__init__(prefix, *vals)

    def draw(self):
        if self._mode == "normal":
            ox, oy, oz, nx, ny, nz, s = self.coords()
            _apply_normal_or_basis((ox, oy, oz), (nx, ny, nz))
        else:
            ox, oy, oz, xx, xy, xz, zx, zy, zz, s = self.coords()
            _apply_normal_or_basis((ox, oy, oz), (zx, zy, zz), (xx, xy, xz))
        try:
            _scale(s, s, 1.0)
            _gl33.draw_lit(_gl33.get_unit_quad())
        finally:
            _pop_matrix()

HalPlaneFromNormal = Plane
HalPlaneFromNormalAndDirection = Plane


class Coords(CoordsBase):
    """RGB XYZ coordinate triad at origin, from normal, or from normal+X-direction."""
    def __init__(self, *args):
        prefix, vals = _split_prefix_and_args(args, (0, 1, 2, 6, 7, 8, 9, 10, 11))
        if len(vals) in (0, 6, 9):
            vals = tuple(vals) + (1.0, 1.0)
        elif len(vals) in (1, 7, 10):
            vals = tuple(vals) + (1.0,)
        self._mode = {2: "origin", 8: "normal", 11: "basis"}[len(vals)]
        super().__init__(prefix, *vals)

    def draw_vector(self, r, stretch, color):
        prev_col = list(_gl33.color)
        _gl33.color = list(color)
        _push_matrix()
        _scale(r, r, 50.0 * stretch)
        _gl33.draw_lit(_gl33.get_unit_cylinder())
        _pop_matrix()
        _gl33.color = prev_col

    def draw(self):
        if self._mode == "origin":
            stretch, r = self.coords()
            _push_matrix()
        elif self._mode == "normal":
            ox, oy, oz, zx, zy, zz, stretch, r = self.coords()
            _apply_normal_or_basis((ox, oy, oz), (zx, zy, zz))
        else:
            ox, oy, oz, xx, xy, xz, zx, zy, zz, stretch, r = self.coords()
            _apply_normal_or_basis((ox, oy, oz), (zx, zy, zz), (xx, xy, xz))

        try:
            self.draw_vector(r, stretch, [0.0, 0.0, 1.0, 1.0])
            _rotate(90, 0, 1, 0)
            self.draw_vector(r, stretch, [1.0, 0.0, 0.0, 1.0])
            _rotate(-90, 1, 0, 0)
            self.draw_vector(r, stretch, [0.0, 1.0, 0.0, 1.0])
        finally:
            _pop_matrix()

CoordsFromNormal = Coords
HalCoordsFromNormal = Coords
CoordsFromNormalAndDirection = Coords
HalCoordsFromNormalAndDirection = Coords


_frustum_mesh_cache = {}

def _get_frustum_mesh(r1, r2, h, slices=32):
    key = (round(float(r1), 5), round(float(r2), 5), round(float(h), 5), slices)
    mesh = _frustum_mesh_cache.get(key)
    if mesh is None:
        r1, r2, h = float(r1), float(r2), float(h)
        slope_len = hypot(h, r1 - r2)
        nr = (h / slope_len) if slope_len > 1e-12 else 1.0
        nz = ((r1 - r2) / slope_len) if slope_len > 1e-12 else 0.0
        floats = []
        for i in range(slices):
            a0 = (2.0 * pi * i) / slices
            a1 = (2.0 * pi * (i + 1)) / slices
            c0, s0 = cos(a0), sin(a0)
            c1, s1 = cos(a1), sin(a1)
            n0 = (c0 * nr, s0 * nr, nz)
            n1 = (c1 * nr, s1 * nr, nz)
            p00 = (r1 * c0, r1 * s0, 0.0)
            p10 = (r1 * c1, r1 * s1, 0.0)
            p11 = (r2 * c1, r2 * s1, h)
            p01 = (r2 * c0, r2 * s0, h)
            floats.extend([
                *p00, *n0, *p10, *n1, *p11, *n1,
                *p00, *n0, *p11, *n1, *p01, *n0,
            ])
        mesh = _VBOMesh(floats, stride_floats=6, mode=GL_TRIANGLES)
        _frustum_mesh_cache[key] = mesh
    return mesh


class _CylinderAxis(CoordsBase):
    """Base for closed cylinders/cones aligned along X, Y, or Z."""
    _axis_rotation = None

    def __init__(self, *args):
        prefix, vals = _split_prefix_and_args(args, (4,))
        super().__init__(prefix, *vals)

    def draw(self):
        p1, r1, p2, r2 = self.coords()
        if p1 > p2:
            p1, p2 = p2, p1
            r1, r2 = r2, r1
        h = p2 - p1

        _push_matrix()
        if self._axis_rotation is not None:
            _rotate(*self._axis_rotation)
        _translate(0.0, 0.0, p1)

        if abs(r1 - r2) < 1e-9:
            _push_matrix()
            _scale(r1, r1, h)
            _gl33.draw_lit(_gl33.get_unit_cylinder())
            _pop_matrix()
        else:
            _gl33.draw_lit(_get_frustum_mesh(r1, r2, h))

        # Bottom cap
        if r1 > 0.0:
            _push_matrix()
            _rotate(180.0, 1.0, 0.0, 0.0)
            _scale(r1, r1, 1.0)
            _gl33.draw_lit(_gl33.get_unit_disk())
            _pop_matrix()

        # Top cap
        if r2 > 0.0:
            _push_matrix()
            _translate(0.0, 0.0, h)
            _scale(r2, r2, 1.0)
            _gl33.draw_lit(_gl33.get_unit_disk())
            _pop_matrix()

        _pop_matrix()

    def volume(self):
        p1, r1, p2, r2 = self.coords()
        h = abs(p1 - p2)
        return pi * h / 3.0 * (r1 * r1 + r1 * r2 + r2 * r2)


class CylinderZ(_CylinderAxis):
    _axis_rotation = None


class CylinderX(_CylinderAxis):
    _axis_rotation = (90, 0, 1, 0)


class CylinderY(_CylinderAxis):
    _axis_rotation = (-90, 1, 0, 0)


class Sphere(CoordsBase):
    def __init__(self, *args):
        prefix, vals = _split_prefix_and_args(args, (4,))
        super().__init__(prefix, *vals)

    def draw(self):
        x, y, z, r = self.coords()
        _push_matrix()
        _translate(x, y, z)
        _scale(r, r, r)
        _gl33.draw_lit(_gl33.get_unit_sphere())
        _pop_matrix()

    def volume(self):
        x, y, z, r = self.coords()
        return 4.0 / 3.0 * pi * r * r * r


_tri_prism_cache = {}


def _get_tri_prism_mesh(x1, y1, x2, y2, x3, y3, z1, z2):
    key = tuple(round(float(v), 5) for v in (x1, y1, x2, y2, x3, y3, z1, z2))
    mesh = _tri_prism_cache.get(key)
    if mesh is None:
        x1, y1, x2, y2, x3, y3, z1, z2 = [float(v) for v in key]
        if z1 > z2:
            z1, z2 = z2, z1
        if (x2 - x1) * (y3 - y1) - (y2 - y1) * (x3 - x1) < 0:
            x2, x3 = x3, x2
            y2, y3 = y3, y2

        floats = []
        # Bottom face (normal 0, 0, -1)
        for vx, vy in ((x1, y1), (x3, y3), (x2, y2)):
            floats.extend([vx, vy, z1, 0.0, 0.0, -1.0])
        # Top face (normal 0, 0, 1)
        for vx, vy in ((x1, y1), (x2, y2), (x3, y3)):
            floats.extend([vx, vy, z2, 0.0, 0.0, 1.0])
        # Three side quads
        for (ax, ay), (bx, by) in (((x1, y1), (x2, y2)), ((x2, y2), (x3, y3)), ((x3, y3), (x1, y1))):
            nx, ny = by - ay, ax - bx
            nl = hypot(nx, ny)
            if nl > 1e-12:
                nx /= nl
                ny /= nl
            p0 = (ax, ay, z1, nx, ny, 0.0)
            p1 = (bx, by, z1, nx, ny, 0.0)
            p2 = (bx, by, z2, nx, ny, 0.0)
            p3 = (ax, ay, z2, nx, ny, 0.0)
            floats.extend([*p0, *p1, *p2, *p0, *p2, *p3])

        mesh = _VBOMesh(floats, stride_floats=6, mode=GL_TRIANGLES)
        _tri_prism_cache[key] = mesh
    return mesh


class TriangleXY(CoordsBase):
    def __init__(self, *args):
        prefix, vals = _split_prefix_and_args(args, (8,))
        super().__init__(prefix, *vals)

    def draw(self):
        _gl33.draw_lit(_get_tri_prism_mesh(*self.coords()))

    def volume(self):
        x1, y1, x2, y2, x3, y3, z1, z2 = self.coords()
        area = abs(0.5 * ((x2 - x1) * (y3 - y1) - (y2 - y1) * (x3 - x1)))
        return abs(z2 - z1) * area


class TriangleXZ(TriangleXY):
    def draw(self):
        _push_matrix()
        _rotate(90, 1, 0, 0)
        super().draw()
        _pop_matrix()


class TriangleYZ(TriangleXY):
    def draw(self):
        _push_matrix()
        _rotate(-90, 0, 1, 0)
        super().draw()
        _pop_matrix()


_arc_mesh_cache = {}


def _get_arc_mesh(x1, x2, r1, r2, a1, a2, steps):
    key = tuple(round(float(v), 5) for v in (x1, x2, r1, r2, a1, a2)) + (int(steps),)
    mesh = _arc_mesh_cache.get(key)
    if mesh is None:
        x1, x2, r1, r2, a1, a2 = [float(v) for v in key[:6]]
        steps = max(1, int(steps))
        if x1 > x2:
            x1, x2 = x2, x1
        if r1 > r2:
            r1, r2 = r2, r1
        while a2 < a1:
            a2 += 360.0
        a1 = radians(a1)
        a2 = radians(a2)
        da = (a2 - a1) / steps

        floats = []
        # End caps
        for ang, sgn in ((a1, -1.0), (a2, 1.0)):
            c, s = cos(ang), sin(ang)
            n = (0.0, -s * sgn, c * sgn)
            p0 = (x1, r1 * c, r1 * s)
            p1 = (x2, r1 * c, r1 * s)
            p2 = (x2, r2 * c, r2 * s)
            p3 = (x1, r2 * c, r2 * s)
            if sgn > 0:
                floats.extend([*p0, *n, *p1, *n, *p2, *n, *p0, *n, *p2, *n, *p3, *n])
            else:
                floats.extend([*p0, *n, *p2, *n, *p1, *n, *p0, *n, *p3, *n, *p2, *n])

        for i in range(steps):
            t0 = a1 + i * da
            t1 = t0 + da
            c0, s0 = cos(t0), sin(t0)
            c1, s1 = cos(t1), sin(t1)

            # Inner & outer curved walls
            for rad, nsgn in ((r1, -1.0), (r2, 1.0)):
                n0 = (0.0, c0 * nsgn, s0 * nsgn)
                n1 = (0.0, c1 * nsgn, s1 * nsgn)
                p00 = (x1, rad * c0, rad * s0)
                p10 = (x2, rad * c0, rad * s0)
                p11 = (x2, rad * c1, rad * s1)
                p01 = (x1, rad * c1, rad * s1)
                if nsgn > 0:
                    floats.extend([*p00, *n0, *p10, *n0, *p11, *n1, *p00, *n0, *p11, *n1, *p01, *n1])
                else:
                    floats.extend([*p00, *n0, *p11, *n1, *p10, *n0, *p00, *n0, *p01, *n1, *p11, *n1])

            # Left (x1) & right (x2) flat faces
            for xval, xnorm in ((x1, -1.0), (x2, 1.0)):
                n = (xnorm, 0.0, 0.0)
                q0 = (xval, r1 * c0, r1 * s0)
                q1 = (xval, r2 * c0, r2 * s0)
                q2 = (xval, r2 * c1, r2 * s1)
                q3 = (xval, r1 * c1, r1 * s1)
                if xnorm > 0:
                    floats.extend([*q0, *n, *q1, *n, *q2, *n, *q0, *n, *q2, *n, *q3, *n])
                else:
                    floats.extend([*q0, *n, *q2, *n, *q1, *n, *q0, *n, *q3, *n, *q2, *n])

        mesh = _VBOMesh(floats, stride_floats=6, mode=GL_TRIANGLES)
        _arc_mesh_cache[key] = mesh
    return mesh


class ArcX(CoordsBase):
    def __init__(self, *args):
        prefix, vals = _split_prefix_and_args(args, (6, 7))
        if len(vals) == 6:
            vals = tuple(vals) + (16,)
        super().__init__(prefix, *vals)

    def draw(self):
        _gl33.draw_lit(_get_arc_mesh(*self.coords()))

    def volume(self):
        x1, x2, r1, r2, a1, a2, steps = self.coords()
        if x1 > x2:
            x1, x2 = x2, x1
        if r1 > r2:
            r1, r2 = r2, r1
        while a2 < a1:
            a2 += 360
        return abs(x2 - x1) * pi * (r2 * r2 - r1 * r1) * ((a2 - a1) / 360.0)


class Box(CoordsBase):
    def __init__(self, *args):
        prefix, vals = _split_prefix_and_args(args, (6,))
        super().__init__(prefix, *vals)

    def draw(self):
        x1, y1, z1, x2, y2, z2 = self.coords()
        if x1 > x2:
            x1, x2 = x2, x1
        if y1 > y2:
            y1, y2 = y2, y1
        if z1 > z2:
            z1, z2 = z2, z1
        _push_matrix()
        _translate(x1, y1, z1)
        _scale(x2 - x1, y2 - y1, z2 - z1)
        _gl33.draw_lit(_gl33.get_unit_box())
        _pop_matrix()

    def volume(self):
        x1, y1, z1, x2, y2, z2 = self.coords()
        return abs((x2 - x1) * (y2 - y1) * (z2 - z1))


def _mesh_source_stamp(filename, data):
    """Returns a lightweight stamp for change detection on STL/OBJ sources."""
    if data is None and filename is not None:
        st = os.stat(filename)
        return ("file", os.path.abspath(filename), st.st_mtime_ns, st.st_size)
    if isinstance(data, (str, bytes)):
        return ("data", data)
    return ("data", tuple(data))

def _compute_tri_normal(t):
    dx1, dy1, dz1 = t[1][0] - t[0][0], t[1][1] - t[0][1], t[1][2] - t[0][2]
    dx2, dy2, dz2 = t[2][0] - t[0][0], t[2][1] - t[0][1], t[2][2] - t[0][2]
    return [dy1 * dz2 - dy2 * dz1, dz1 * dx2 - dz2 * dx1, dy1 * dx2 - dy2 * dx1]


def _half_dim(val, sign):
    if not isinstance(val, str):
        return sign * val
    s = val.strip()
    expr = s if ("{" in s or "}" in s) else "{%s}" % s
    return "%s * (%s)" % (sign, expr)


class BoxCentered(Box):
    def __init__(self, *args):
        prefix, vals = _split_prefix_and_args(args, (3,))
        xw, yw, zw = vals
        super().__init__(
            prefix,
            _half_dim(xw, -0.5),
            _half_dim(yw, -0.5),
            _half_dim(zw, -0.5),
            _half_dim(xw, 0.5),
            _half_dim(yw, 0.5),
            _half_dim(zw, 0.5),
        )


class BoxCenteredXY(Box):
    def __init__(self, *args):
        prefix, vals = _split_prefix_and_args(args, (3,))
        xw, yw, zw = vals
        super().__init__(
            prefix,
            _half_dim(xw, -0.5),
            _half_dim(yw, -0.5),
            0,
            _half_dim(xw, 0.5),
            _half_dim(yw, 0.5),
            zw,
        )


class _MeshBase:
    """Shared base for reloadable STL and OBJ mesh loaders (OpenGL 3.3 VBO/VAO)."""
    def __init__(self, filename=None, data=None):
        self._filename_tmpl = None
        if isinstance(filename, str) and ("{" in filename or "}" in filename):
            prefix_cache = _capture_caller_prefixes()
            self._filename_tmpl = _compile_hud_template(filename, prefix_cache)
            filename = self._resolve_dynamic_filename()

        self._filename = filename
        self._data = data
        self._source_stamp = None
        self._vbo_mesh = None
        self._stale_mesh = None
        self._pending_floats = []
        if self._filename is not None or self._data is not None:
            self.reload(self._filename, self._data, force=True)

    def _resolve_dynamic_filename(self):
        if self._filename_tmpl is None:
            return self._filename
        path = str(self._filename_tmpl())
        return path if os.path.isfile(path) else None

    def sync_dynamic(self):
        """Checks if a templated filename changed and reloads if the target file exists."""
        if self._filename_tmpl is not None:
            new_path = self._resolve_dynamic_filename()
            if new_path is not None and new_path != self._filename:
                self.reload(filename=new_path)
            elif new_path is None and self._filename is not None:
                self._filename = None
                self._source_stamp = None
                self._pending_floats = []
                if self._vbo_mesh is not None:
                    self._stale_mesh = self._vbo_mesh
                    self._vbo_mesh = None

    def _read_lines(self, filename=None, data=None):
        if data is None:
            with open(filename, "r", encoding="utf-8", errors="replace") as f:
                return f.readlines()
        if isinstance(data, bytes):
            return data.decode("utf-8", errors="replace").splitlines()
        if isinstance(data, str):
            return data.split("\n")
        return data

    def reload(self, filename=None, data=None, force=False):
        """Reloads geometry only when the source file or data has changed (unless force=True)."""
        if filename is not None:
            self._filename = filename
            self._data = None
        elif data is not None:
            self._data = data
            self._filename = None

        new_stamp = _mesh_source_stamp(self._filename, self._data)
        if not force and new_stamp == self._source_stamp:
            return False

        self._pending_floats = self._build_floats(self._filename, self._data)
        self._source_stamp = new_stamp
        if self._vbo_mesh is not None:
            self._stale_mesh = self._vbo_mesh
            self._vbo_mesh = None
        return True

    def draw(self):
        self.sync_dynamic()
        if self._stale_mesh is not None:
            self._stale_mesh.delete()
            self._stale_mesh = None
        if self._filename is None and self._data is None:
            return
        if self._vbo_mesh is None:
            self._vbo_mesh = _VBOMesh(self._pending_floats, stride_floats=6, mode=GL_TRIANGLES)
            self._pending_floats = []
        _gl33.draw_lit(self._vbo_mesh)


class STL(_MeshBase):
    """Loads both ASCII and Binary STL files or data buffers."""
    def _build_floats(self, filename=None, data=None):
        raw_bytes = None
        if data is None and filename is not None:
            with open(filename, "rb") as f:
                raw_bytes = f.read()
        elif isinstance(data, bytes):
            raw_bytes = data

        floats = []
        if raw_bytes is not None and len(raw_bytes) >= 84:
            tri_count = struct.unpack("<I", raw_bytes[80:84])[0]
            if 84 + tri_count * 50 == len(raw_bytes):
                offset = 84
                for _ in range(tri_count):
                    vals = struct.unpack("<12fH", raw_bytes[offset:offset + 50])
                    offset += 50
                    n = [vals[0], vals[1], vals[2]]
                    t = (
                        (vals[3], vals[4], vals[5]),
                        (vals[6], vals[7], vals[8]),
                        (vals[9], vals[10], vals[11]),
                    )
                    if n == [0.0, 0.0, 0.0]:
                        n = _compute_tri_normal(t)
                    for v in t:
                        floats.extend([v[0], v[1], v[2], n[0], n[1], n[2]])
                return floats

        lines = raw_bytes.decode("utf-8", errors="replace").splitlines() if raw_bytes is not None else self._read_lines(filename, data)
        t = []
        n = [0.0, 0.0, 0.0]
        for line in lines:
            sline = line.lstrip()
            if sline.startswith("facet normal"):
                parts = sline.split()
                n = [float(parts[-3]), float(parts[-2]), float(parts[-1])]
            elif sline.startswith("vertex"):
                parts = sline.split()
                t.append((float(parts[-3]), float(parts[-2]), float(parts[-1])))
                if len(t) == 3:
                    if n == [0.0, 0.0, 0.0]:
                        n = _compute_tri_normal(t)
                    for v in t:
                        floats.extend([v[0], v[1], v[2], n[0], n[1], n[2]])
                    t = []
                    n = [0.0, 0.0, 0.0]
        return floats


class OBJ(_MeshBase):
    """Loads Wavefront OBJ files or data buffers (triangles, quads, and convex polygons)."""
    def _build_floats(self, filename=None, data=None):
        lines = self._read_lines(filename, data)
        v = []
        vn = []
        faces = []
        for line in lines:
            if line.startswith("#"):
                continue
            if line.startswith("vn "):
                vn.append([float(w) for w in line.split()[1:4]])
            elif line.startswith("v "):
                v.append([float(w) for w in line.split()[1:4]])
            elif line.startswith("f "):
                verts = self.parse_face(line)
                for k in range(1, len(verts) - 1):
                    faces.append((verts[0], verts[k], verts[k + 1]))

        floats = []
        for face in faces:
            p0, p1, p2 = v[face[0][0] - 1], v[face[1][0] - 1], v[face[2][0] - 1]
            face_n = _compute_tri_normal((p0, p1, p2))
            for vert in face:
                pos = v[vert[0] - 1]
                n_idx = vert[2] if len(vert) >= 3 else None
                norm = vn[n_idx - 1] if n_idx else face_n
                floats.extend([pos[0], pos[1], pos[2], norm[0], norm[1], norm[2]])
        return floats

    def parse_int(self, i):
        return None if i == "" else int(i)

    def parse_slash(self, word):
        return [self.parse_int(i) for i in word.split("/")]

    def parse_face(self, line):
        return [self.parse_slash(w) for w in line.split()[1:]]


AsciiSTL = STL
AsciiOBJ = OBJ


# capture current transformation matrix
# note that this transforms from the current coordinate system
# to the viewport system, NOT to the world system
class Capture(object):
    """Captures the current transform matrix in both view space and world space."""
    def __init__(self):
        self.t = _mat4_to_rows(_IDENTITY_4X4)
        self.world_t = list(_IDENTITY_4X4)

    def capture(self):
        cur = _current_matrix()
        self.t = _mat4_to_rows(cur)
        self.world_t = _mat4_mul(_inv_view_matrix, cur)

    def apply(self):
        self.capture()

    def unapply(self):
        pass


def _compile_hud_val(val, prefix_cache):
    """Compiles a HUD value/condition into a zero-arg callable with legacy hal.get_value fallback."""
    if not isinstance(val, str):
        return lambda v=val: v
    s = val.strip()
    if "{" in s or "}" in s:
        return _compile_arg(s, None, prefix_cache)
    if "." in s and s.split(".", 1)[0] in prefix_cache:
        return _resolve_token(s, None, prefix_cache)
    return _make_hal_pin_getter(s)

def _compile_hud_template(template, prefix_cache):
    """Compiles a HUD text string with optional '{expr}' or '{expr:.3f}' placeholders."""
    s = str(template)
    if "{" not in s and "}" not in s:
        return lambda text=s: text

    fmt_parts, getters = [], []
    i, n = 0, len(s)
    while i < n:
        open_idx = s.find("{", i)
        if open_idx == -1:
            fmt_parts.append(s[i:])
            break
        # Only treat '{{...}}' as escaped literal braces when closed by '}}'
        if open_idx + 1 < n and s[open_idx + 1] == "{" and "}}" in s[open_idx + 2:]:
            close_esc = s.find("}}", open_idx + 2)
            fmt_parts.append(s[i:close_esc + 2])
            i = close_esc + 2
            continue

        # Find matching closing '}' accounting for nested '{prefix.attr}' braces
        brace_depth = 1
        j = open_idx + 1
        while j < n and brace_depth > 0:
            if s[j] == "{":
                brace_depth += 1
            elif s[j] == "}":
                brace_depth -= 1
            j += 1
        if brace_depth != 0:
            raise SyntaxError("Vismach Error: Unmatched '{' in Hud string %r" % template)

        close_idx = j - 1
        fmt_parts.append(s[i:open_idx])
        inner = s[open_idx + 1:close_idx].strip()

        expr_part, spec_part, depth = inner, "", 0
        for idx, ch in enumerate(inner):
            if ch == "[":
                depth += 1
            elif ch == "]":
                depth = max(0, depth - 1)
            elif ch == ":" and depth == 0:
                expr_part = inner[:idx].strip()
                spec_part = inner[idx:]
                break

        if not expr_part:
            fmt_parts.append("{" + spec_part + "}")
        else:
            wrapped = expr_part if "{" in expr_part else "{%s}" % expr_part
            getters.append(_compile_arg(wrapped, None, prefix_cache))
            fmt_parts.append("{%d%s}" % (len(getters) - 1, spec_part))
        i = close_idx + 1

    fmt_str = "".join(fmt_parts)
    if not getters:
        return lambda f=fmt_str: f
    return lambda f=fmt_str, gs=getters: f.format(*[g() for g in gs])

# head up display - draws a semi-transparent text box.
_FONT_8X13 = {
    32: (0,0,0,0,0,0,0,0,0,0,0,0,0), 33: (24,24,24,24,24,24,24,0,0,24,24,0,0),
    34: (102,102,102,36,0,0,0,0,0,0,0,0,0), 35: (0,36,36,126,36,36,36,126,36,36,0,0,0),
    36: (24,60,102,96,60,30,6,102,60,24,0,0,0), 37: (0,98,102,12,24,48,102,70,0,0,0,0,0),
    38: (56,108,108,56,118,220,204,204,118,0,0,0,0), 39: (24,24,24,48,0,0,0,0,0,0,0,0,0),
    40: (12,24,48,48,48,48,48,48,24,12,0,0,0), 41: (48,24,12,12,12,12,12,12,24,48,0,0,0),
    42: (0,0,102,60,255,60,102,0,0,0,0,0,0), 43: (0,0,24,24,126,24,24,0,0,0,0,0,0),
    44: (0,0,0,0,0,0,0,0,24,24,48,0,0), 45: (0,0,0,0,126,0,0,0,0,0,0,0,0),
    46: (0,0,0,0,0,0,0,0,24,24,0,0,0), 47: (6,6,12,24,24,48,96,96,0,0,0,0,0),
    48: (60,102,110,118,102,102,102,60,0,0,0,0,0), 49: (24,56,24,24,24,24,24,126,0,0,0,0,0),
    50: (60,102,6,12,24,48,96,126,0,0,0,0,0), 51: (60,102,6,28,6,6,102,60,0,0,0,0,0),
    52: (12,28,60,108,204,254,12,12,0,0,0,0,0), 53: (126,96,124,6,6,6,102,60,0,0,0,0,0),
    54: (60,96,96,124,102,102,102,60,0,0,0,0,0), 55: (126,102,6,12,24,24,24,24,0,0,0,0,0),
    56: (60,102,102,60,102,102,102,60,0,0,0,0,0), 57: (60,102,102,62,6,6,12,56,0,0,0,0,0),
    58: (0,0,24,24,0,0,24,24,0,0,0,0,0), 59: (0,0,24,24,0,0,24,24,48,0,0,0,0),
    60: (6,12,24,48,96,48,24,12,6,0,0,0,0), 61: (0,0,0,126,0,126,0,0,0,0,0,0,0),
    62: (96,48,24,12,6,12,24,48,96,0,0,0,0), 63: (60,102,6,12,24,24,0,24,24,0,0,0,0),
    64: (60,102,110,110,110,96,102,60,0,0,0,0,0), 65: (24,60,102,102,126,102,102,102,0,0,0,0,0),
    66: (124,102,102,124,102,102,102,124,0,0,0,0,0), 67: (60,102,96,96,96,96,102,60,0,0,0,0,0),
    68: (120,108,102,102,102,102,108,120,0,0,0,0,0), 69: (126,96,96,120,96,96,96,126,0,0,0,0,0),
    70: (126,96,96,120,96,96,96,96,0,0,0,0,0), 71: (60,102,96,96,110,102,102,62,0,0,0,0,0),
    72: (102,102,102,126,102,102,102,102,0,0,0,0,0), 73: (60,24,24,24,24,24,24,60,0,0,0,0,0),
    74: (30,12,12,12,12,108,108,56,0,0,0,0,0), 75: (102,108,120,112,120,108,102,102,0,0,0,0,0),
    76: (96,96,96,96,96,96,96,126,0,0,0,0,0), 77: (198,238,254,214,198,198,198,198,0,0,0,0,0),
    78: (102,118,126,126,110,102,102,102,0,0,0,0,0), 79: (60,102,102,102,102,102,102,60,0,0,0,0,0),
    80: (124,102,102,124,96,96,96,96,0,0,0,0,0), 81: (60,102,102,102,102,118,108,54,0,0,0,0,0),
    82: (124,102,102,124,120,108,102,102,0,0,0,0,0), 83: (60,102,96,60,6,6,102,60,0,0,0,0,0),
    84: (126,24,24,24,24,24,24,24,0,0,0,0,0), 85: (102,102,102,102,102,102,102,60,0,0,0,0,0),
    86: (102,102,102,102,102,60,60,24,0,0,0,0,0), 87: (198,198,198,198,214,254,238,198,0,0,0,0,0),
    88: (102,102,60,24,60,102,102,102,0,0,0,0,0), 89: (102,102,102,60,24,24,24,24,0,0,0,0,0),
    90: (126,6,12,24,48,96,96,126,0,0,0,0,0), 91: (60,48,48,48,48,48,48,48,48,60,0,0,0),
    92: (96,96,48,24,24,12,6,6,0,0,0,0,0), 93: (60,12,12,12,12,12,12,12,12,60,0,0,0),
    94: (24,60,102,0,0,0,0,0,0,0,0,0,0), 95: (0,0,0,0,0,0,0,0,0,255,0,0,0),
    96: (48,24,12,0,0,0,0,0,0,0,0,0,0), 97: (0,0,60,6,62,102,102,62,0,0,0,0,0),
    98: (96,96,124,102,102,102,102,124,0,0,0,0,0), 99: (0,0,60,102,96,96,102,60,0,0,0,0,0),
    100: (6,6,62,102,102,102,102,62,0,0,0,0,0), 101: (0,0,60,102,126,96,96,60,0,0,0,0,0),
    102: (28,54,48,124,48,48,48,48,0,0,0,0,0), 103: (0,0,62,102,102,62,6,102,60,0,0,0,0),
    104: (96,96,124,102,102,102,102,102,0,0,0,0,0), 105: (24,0,56,24,24,24,24,60,0,0,0,0,0),
    106: (12,0,28,12,12,12,12,108,56,0,0,0,0), 107: (96,96,102,108,120,108,102,102,0,0,0,0,0),
    108: (56,24,24,24,24,24,24,60,0,0,0,0,0), 109: (0,0,204,254,214,214,198,198,0,0,0,0,0),
    110: (0,0,124,102,102,102,102,102,0,0,0,0,0), 111: (0,0,60,102,102,102,102,60,0,0,0,0,0),
    112: (0,0,124,102,102,124,96,96,96,0,0,0,0), 113: (0,0,62,102,102,62,6,6,6,0,0,0,0),
    114: (0,0,110,118,96,96,96,96,0,0,0,0,0), 115: (0,0,62,96,60,6,6,124,0,0,0,0,0),
    116: (48,48,124,48,48,48,54,28,0,0,0,0,0), 117: (0,0,102,102,102,102,102,62,0,0,0,0,0),
    118: (0,0,102,102,102,60,60,24,0,0,0,0,0), 119: (0,0,198,198,214,254,108,108,0,0,0,0,0),
    120: (0,0,102,60,24,60,102,102,0,0,0,0,0), 121: (0,0,102,102,102,62,6,102,60,0,0,0,0),
    122: (0,0,126,12,24,48,96,126,0,0,0,0,0), 123: (14,24,24,112,24,24,24,14,0,0,0,0,0),
    124: (24,24,24,24,0,24,24,24,24,0,0,0,0), 125: (112,24,24,14,24,24,24,112,0,0,0,0,0),
    126: (54,108,0,0,0,0,0,0,0,0,0,0,0),
}


class Hud(object):
    """Heads-up display rendered with an OpenGL 3.3 Core 2D shader and font atlas."""
    def __init__(self, showme=1):
        self.app = []
        self.strs = []
        self.messages = []
        self.hud_lines = []
        self.show_tags = []
        self.hide_alls = []
        self.labels_3d = []
        self.hud_rgba_r = 0
        self.hud_rgba_g = 0.2
        self.hud_rgba_b = 0
        self.hud_rgba_a = 0.5
        self.hud_text_rgb_r = 1
        self.hud_text_rgb_g = 0.8
        self.hud_text_rgb_b = 0.4
        self.hide_hud = showme == 0
        self.atlas_builder = None
        self._font_spec = None
        self._font_size = 15
        self._glyph_w = 9.0
        self._glyph_h = 15.0
        self._char_step_x = 9.0
        self._use_linear_filter = False
        self._tex = None
        self._vao = None
        self._vbo = None
        self._cached_key = None
        self._cached_bg_count = 0
        self._cached_glyph_count = 0

    def set_font(self, font_name=None, size=15):
        """Sets a custom Xft font family/pattern (e.g. 'DejaVu Sans Mono') and pixel size."""
        self._font_spec = font_name
        self._font_size = int(size)
        self._cached_key = None
        if self._tex is not None:
            glDeleteTextures([self._tex])
            self._tex = None

    def hide(self):
        self.hide_hud = True

    def clear(self):
        print("vismach.py, clear() deprecated, use add_txt() with a tag instead ")

    def show(self, string):
        self.hide_hud = False
        self.add_txt(string)

    def add_txt(self, string, tag=None):
        prefix_cache = _capture_caller_prefixes()
        self.hud_lines += [[_compile_hud_template(string, prefix_cache), None, tag]]

    def add_pin(self, string, pin=None, tag=None):
        prefix_cache = _capture_caller_prefixes()
        pin_fn = _compile_hud_val(pin, prefix_cache) if pin is not None else None
        self.hud_lines += [[str(string), pin_fn, tag]]

    def show_tag_if_same(self, tag, pin, val=True):
        prefix_cache = _capture_caller_prefixes()
        self.show_tags += [[tag, _compile_hud_val(pin, prefix_cache), val]]

    def show_tags_in_pin(self, pin, offs=0):
        prefix_cache = _capture_caller_prefixes()
        self.show_tags += [[_compile_hud_val(pin, prefix_cache), None, offs]]

    def hide_all(self, pin, val=True):
        prefix_cache = _capture_caller_prefixes()
        self.hide_alls += [[_compile_hud_val(pin, prefix_cache), val]]

    def set_hud_rgba(self, r, g, b, a):
        self.hud_rgba_r = r
        self.hud_rgba_g = g
        self.hud_rgba_b = b
        self.hud_rgba_a = a

    def set_hud_text_rgb(self, r, g, b):
        self.hud_text_rgb_r = r
        self.hud_text_rgb_g = g
        self.hud_text_rgb_b = b

    def add_3d_label(self, text, capture_obj, offset=(45, 35), tag=None,
                     bg_rgba=None, text_rgb=None, line_rgba=None):
        """
        Attaches a 2D HUD callout with a leader line to a 3D Capture() node.
        Supports live '{hal.pin}' and '{s.attr:.3f}' format expressions.
        """
        prefix_cache = _capture_caller_prefixes()
        tmpl = _compile_hud_template(text, prefix_cache)
        self.labels_3d.append({
            "tmpl": tmpl,
            "capture": capture_obj,
            "offset": (float(offset[0]), float(offset[1])),
            "tag": tag,
            "bg_rgba": bg_rgba,
            "text_rgb": text_rgb,
            "line_rgba": line_rgba,
        })

    def _project_capture_to_screen(self, capture_obj, w, h):
        """Projects a Capture() eye-space position into 2D pixel coordinates (OpenGL origin bottom-left)."""
        t = getattr(capture_obj, "t", None)
        if t is None:
            return None
        ex, ey, ez = float(t[3][0]), float(t[3][1]), float(t[3][2])
        p = _proj_matrix
        cx = p[0] * ex + p[4] * ey + p[8] * ez + p[12]
        cy = p[1] * ex + p[5] * ey + p[9] * ez + p[13]
        cz = p[2] * ex + p[6] * ey + p[10] * ez + p[14]
        cw = p[3] * ex + p[7] * ey + p[11] * ez + p[15]
        if cw <= 1e-6:
            return None
        ndc_x = cx / cw
        ndc_y = cy / cw
        ndc_z = cz / cw
        if ndc_z < -1.0 or ndc_z > 1.0:
            return None
        sx = (ndc_x * 0.5 + 0.5) * float(w)
        sy = (ndc_y * 0.5 + 0.5) * float(h)
        return sx, sy

    def _draw_3d_labels(self, w, h, show_list):
        if not self.labels_3d:
            return

        cw = self._char_step_x
        ch_h = self._glyph_h
        pad_x, pad_y = 5.0, 4.0

        default_bg = (
            float(self.hud_rgba_r),
            float(self.hud_rgba_g),
            float(self.hud_rgba_b),
            max(0.65, float(self.hud_rgba_a)),
        )
        default_txt = (
            float(self.hud_text_rgb_r),
            float(self.hud_text_rgb_g),
            float(self.hud_text_rgb_b),
            1.0,
        )

        # Group vertices by RGBA color for minimal draw-call batching
        solid_batches = {}
        glyph_batches = {}

        def _norm_rgba(col, fallback, default_alpha=1.0):
            if col is None:
                return fallback
            if len(col) == 3:
                return (float(col[0]), float(col[1]), float(col[2]), float(default_alpha))
            return (float(col[0]), float(col[1]), float(col[2]), float(col[3]))

        for item in self.labels_3d:
            tag = item["tag"]
            if tag is not None:
                tag_list = tag if isinstance(tag, list) else [tag]
                if not any(t in show_list for t in tag_list):
                    continue

            pt = self._project_capture_to_screen(item["capture"], w, h)
            if pt is None:
                continue

            ax, ay = pt
            if ax < -100.0 or ax > w + 100.0 or ay < -100.0 or ay > h + 100.0:
                continue

            bg_col = _norm_rgba(item.get("bg_rgba"), default_bg, default_bg[3])
            txt_col = _norm_rgba(item.get("text_rgb"), default_txt, 1.0)
            line_col = _norm_rgba(item.get("line_rgba"), txt_col, 1.0)

            raw_text = str(item["tmpl"]())
            lines = raw_text.split("\n") if raw_text else [""]
            max_chars = max(len(ln) for ln in lines)

            box_w = max_chars * cw + 2.0 * pad_x
            box_h = len(lines) * ch_h + 2.0 * pad_y

            ox, oy = item["offset"]
            bx0 = ax + ox if ox >= 0 else ax + ox - box_w
            by0 = ay + oy if oy >= 0 else ay + oy - box_h
            bx0 = max(4.0, min(float(w) - box_w - 4.0, bx0))
            by0 = max(4.0, min(float(h) - box_h - 4.0, by0))
            bx1 = bx0 + box_w
            by1 = by0 + box_h

            ex = max(bx0, min(bx1, ax))
            ey = max(by0, min(by1, ay))

            line_buf = solid_batches.setdefault(line_col, [])
            bg_buf = solid_batches.setdefault(bg_col, [])
            txt_buf = glyph_batches.setdefault(txt_col, [])

            # 1. Leader line (1.5 px wide)
            dx, dy = ex - ax, ey - ay
            dist = hypot(dx, dy)
            if dist > 1.0:
                nx = (-dy / dist) * 0.75
                ny = (dx / dist) * 0.75
                line_buf.extend([
                    ax - nx, ay - ny, 0.0, 0.0,
                    ax + nx, ay + ny, 0.0, 0.0,
                    ex + nx, ey + ny, 0.0, 0.0,
                    ax - nx, ay - ny, 0.0, 0.0,
                    ex + nx, ey + ny, 0.0, 0.0,
                    ex - nx, ey - ny, 0.0, 0.0,
                ])

            # 2. Target anchor dot on the 3D part (5x5 px)
            r_dot = 2.5
            line_buf.extend([
                ax - r_dot, ay - r_dot, 0.0, 0.0,
                ax + r_dot, ay - r_dot, 0.0, 0.0,
                ax + r_dot, ay + r_dot, 0.0, 0.0,
                ax - r_dot, ay - r_dot, 0.0, 0.0,
                ax + r_dot, ay + r_dot, 0.0, 0.0,
                ax - r_dot, ay + r_dot, 0.0, 0.0,
            ])

            # 3. Label background box
            bg_buf.extend([
                bx0, by0, 0.0, 0.0,
                bx1, by0, 0.0, 0.0,
                bx1, by1, 0.0, 0.0,
                bx0, by0, 0.0, 0.0,
                bx1, by1, 0.0, 0.0,
                bx0, by1, 0.0, 0.0,
            ])

            # 4. Text characters
            ty = by1 - pad_y - ch_h + 2.0
            for ln in lines:
                tx = bx0 + pad_x
                for ch in ln:
                    code = ord(ch)
                    if 32 <= code <= 255 and code != 127:
                        u0 = code / 256.0
                        u1 = (code + 1) / 256.0
                        gx0, gy0 = tx, ty
                        gx1, gy1 = tx + self._glyph_w, ty + self._glyph_h
                        txt_buf.extend([
                            gx0, gy0, u0, 1.0,
                            gx1, gy0, u1, 1.0,
                            gx1, gy1, u1, 0.0,
                            gx0, gy0, u0, 1.0,
                            gx1, gy1, u1, 0.0,
                            gx0, gy1, u0, 0.0,
                        ])
                    tx += cw
                ty -= ch_h

        if not solid_batches:
            return

        # Pack all batches into a single shared VBO upload
        all_floats = []
        solid_runs = []
        for col, verts in solid_batches.items():
            if verts:
                start = len(all_floats) // 4
                all_floats.extend(verts)
                solid_runs.append((col, start, len(verts) // 4))

        glyph_runs = []
        for col, verts in glyph_batches.items():
            if verts:
                start = len(all_floats) // 4
                all_floats.extend(verts)
                glyph_runs.append((col, start, len(verts) // 4))

        glBindVertexArray(self._vao)
        glBindBuffer(GL_ARRAY_BUFFER, self._vbo)
        raw = struct.pack("<%df" % len(all_floats), *all_floats)
        glBufferData(GL_ARRAY_BUFFER, len(raw), raw, GL_DYNAMIC_DRAW)
        self._cached_key = None

        ortho = _mat4_ortho(0.0, float(w), 0.0, float(h), -1.0, 1.0)
        _gl33.hud.use()
        _gl33.hud.set_mat4("u_proj", ortho)

        # Draw all background boxes, lines, and dots per color group
        _gl33.hud.set_int("u_use_tex", 0)
        for col, start, count in solid_runs:
            _gl33.hud.set_vec4("u_color", *col)
            glDrawArrays(GL_TRIANGLES, start, count)

        # Draw all text glyphs per color group
        if glyph_runs:
            glActiveTexture(GL_TEXTURE0)
            glBindTexture(GL_TEXTURE_2D, self._tex)
            _gl33.hud.set_int("u_tex", 0)
            _gl33.hud.set_int("u_use_tex", 1)
            for col, start, count in glyph_runs:
                _gl33.hud.set_vec4("u_color", *col)
                glDrawArrays(GL_TRIANGLES, start, count)
            glBindTexture(GL_TEXTURE_2D, 0)

        glBindBuffer(GL_ARRAY_BUFFER, 0)
        glBindVertexArray(0)

    def _get_viewport_size(self):
        app = self.app
        if hasattr(app, "get_viewport_size"):
            w, h = app.get_viewport_size()
            return max(1, int(w)), max(1, int(h))
        vp_w = getattr(app, "_vp_w", 0)
        vp_h = getattr(app, "_vp_h", 0)
        if vp_w > 0 and vp_h > 0:
            return int(vp_w), int(vp_h)
        if hasattr(app, "winfo_width"):
            return max(1, int(app.winfo_width())), max(1, int(app.winfo_height()))
        return 1, 1

    def _rasterize_xft_atlas(self, font_spec):
        """Renders an anti-aliased glyph atlas using Linux's native libXft + XGetImage."""
        target = getattr(self.app, "host", self.app)
        dpy = getattr(target, "_dpy", None)
        x11 = getattr(target, "_x11", None)
        owns_dpy = False
        if not dpy or not x11:
            try:
                x11_path = ctypes.util.find_library("X11") or "libX11.so.6"
                x11 = ctypes.CDLL(x11_path)
                x11.XOpenDisplay.argtypes = [ctypes.c_char_p]
                x11.XOpenDisplay.restype = ctypes.c_void_p
                x11.XCloseDisplay.argtypes = [ctypes.c_void_p]
                dpy = x11.XOpenDisplay(None)
                owns_dpy = bool(dpy)
            except Exception:
                dpy = None
        if not dpy or not x11:
            return None
        try:
            xft_path = ctypes.util.find_library("Xft") or "libXft.so.2"
            xft = ctypes.CDLL(xft_path)

            class _XftFont(ctypes.Structure):
                _fields_ = [
                    ("ascent", ctypes.c_int), ("descent", ctypes.c_int),
                    ("height", ctypes.c_int), ("max_advance_width", ctypes.c_int),
                    ("charset", ctypes.c_void_p), ("pattern", ctypes.c_void_p),
                ]

            class _XGlyphInfo(ctypes.Structure):
                _fields_ = [
                    ("width", ctypes.c_ushort), ("height", ctypes.c_ushort),
                    ("x", ctypes.c_short), ("y", ctypes.c_short),
                    ("xOff", ctypes.c_short), ("yOff", ctypes.c_short),
                ]

            class _XRenderColor(ctypes.Structure):
                _fields_ = [
                    ("red", ctypes.c_ushort), ("green", ctypes.c_ushort),
                    ("blue", ctypes.c_ushort), ("alpha", ctypes.c_ushort),
                ]

            class _XftColor(ctypes.Structure):
                _fields_ = [("pixel", ctypes.c_ulong), ("color", _XRenderColor)]

            class _XImage(ctypes.Structure):
                _fields_ = [
                    ("width", ctypes.c_int), ("height", ctypes.c_int),
                    ("xoffset", ctypes.c_int), ("format", ctypes.c_int),
                    ("data", ctypes.c_void_p), ("byte_order", ctypes.c_int),
                    ("bitmap_unit", ctypes.c_int), ("bitmap_bit_order", ctypes.c_int),
                    ("bitmap_pad", ctypes.c_int), ("depth", ctypes.c_int),
                    ("bytes_per_line", ctypes.c_int), ("bits_per_pixel", ctypes.c_int),
                ]
            x11.XDefaultScreen.argtypes = [ctypes.c_void_p]
            x11.XDefaultScreen.restype = ctypes.c_int
            x11.XRootWindow.argtypes = [ctypes.c_void_p, ctypes.c_int]
            x11.XRootWindow.restype = ctypes.c_ulong
            x11.XSync.argtypes = [ctypes.c_void_p, ctypes.c_int]

            screen = x11.XDefaultScreen(dpy)
            root = x11.XRootWindow(dpy, screen)
            x11.XDefaultVisual.argtypes = [ctypes.c_void_p, ctypes.c_int]
            x11.XDefaultVisual.restype = ctypes.c_void_p
            x11.XDefaultColormap.argtypes = [ctypes.c_void_p, ctypes.c_int]
            x11.XDefaultColormap.restype = ctypes.c_ulong
            x11.XDefaultDepth.argtypes = [ctypes.c_void_p, ctypes.c_int]
            x11.XDefaultDepth.restype = ctypes.c_int
            x11.XCreatePixmap.argtypes = [
                ctypes.c_void_p, ctypes.c_ulong, ctypes.c_uint, ctypes.c_uint, ctypes.c_uint
            ]
            x11.XCreatePixmap.restype = ctypes.c_ulong
            x11.XFreePixmap.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
            x11.XCreateGC.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_ulong, ctypes.c_void_p]
            x11.XCreateGC.restype = ctypes.c_void_p
            x11.XFreeGC.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
            x11.XSetForeground.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_ulong]
            x11.XFillRectangle.argtypes = [
                ctypes.c_void_p, ctypes.c_ulong, ctypes.c_void_p,
                ctypes.c_int, ctypes.c_int, ctypes.c_uint, ctypes.c_uint
            ]
            x11.XGetImage.argtypes = [
                ctypes.c_void_p, ctypes.c_ulong, ctypes.c_int, ctypes.c_int,
                ctypes.c_uint, ctypes.c_uint, ctypes.c_ulong, ctypes.c_int
            ]
            x11.XGetImage.restype = ctypes.POINTER(_XImage)
            x11.XDestroyImage.argtypes = [ctypes.POINTER(_XImage)]

            xft.XftFontOpenName.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_char_p]
            xft.XftFontOpenName.restype = ctypes.POINTER(_XftFont)
            xft.XftFontClose.argtypes = [ctypes.c_void_p, ctypes.POINTER(_XftFont)]
            xft.XftTextExtentsUtf8.argtypes = [
                ctypes.c_void_p, ctypes.POINTER(_XftFont), ctypes.c_char_p,
                ctypes.c_int, ctypes.POINTER(_XGlyphInfo)
            ]
            xft.XftDrawCreate.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_void_p, ctypes.c_ulong]
            xft.XftDrawCreate.restype = ctypes.c_void_p
            xft.XftDrawDestroy.argtypes = [ctypes.c_void_p]
            xft.XftColorAllocValue.argtypes = [
                ctypes.c_void_p, ctypes.c_void_p, ctypes.c_ulong,
                ctypes.POINTER(_XRenderColor), ctypes.POINTER(_XftColor)
            ]
            xft.XftDrawStringUtf8.argtypes = [
                ctypes.c_void_p, ctypes.POINTER(_XftColor), ctypes.POINTER(_XftFont),
                ctypes.c_int, ctypes.c_int, ctypes.c_char_p, ctypes.c_int
            ]

            visual = x11.XDefaultVisual(dpy, screen)
            cmap = x11.XDefaultColormap(dpy, screen)
            depth = x11.XDefaultDepth(dpy, screen)

            font_ptr = xft.XftFontOpenName(dpy, screen, font_spec.encode("utf-8"))
            if not font_ptr:
                return None

            xf = font_ptr.contents
            ext = _XGlyphInfo()
            xft.XftTextExtentsUtf8(dpy, font_ptr, b"M", 1, ctypes.byref(ext))

            gw = max(8, int(ext.xOff) if ext.xOff > 0 else int(xf.max_advance_width))
            gh = max(12, int(xf.height) if xf.height > 0 else int(xf.ascent + xf.descent))
            ascent = max(8, int(xf.ascent))
            atlas_w, atlas_h = 256 * gw, gh

            pixmap = x11.XCreatePixmap(dpy, root, atlas_w, atlas_h, depth)
            gc = x11.XCreateGC(dpy, pixmap, 0, None)
            x11.XSetForeground(dpy, gc, 0)
            x11.XFillRectangle(dpy, pixmap, gc, 0, 0, atlas_w, atlas_h)

            draw = xft.XftDrawCreate(dpy, pixmap, visual, cmap)
            rc = _XRenderColor(65535, 65535, 65535, 65535)
            xft_col = _XftColor()
            xft.XftColorAllocValue(dpy, visual, cmap, ctypes.byref(rc), ctypes.byref(xft_col))

            for code in range(32, 256):
                if code == 127:
                    continue
                ch_bytes = chr(code).encode("utf-8")
                xft.XftDrawStringUtf8(
                    draw, ctypes.byref(xft_col), font_ptr, code * gw, ascent, ch_bytes, len(ch_bytes)
                )

            x11.XSync(dpy, 0)
            img_ptr = x11.XGetImage(dpy, pixmap, 0, 0, atlas_w, atlas_h, 0xFFFFFFFF, 2)
            if not img_ptr or not img_ptr.contents.data:
                return None

            img = img_ptr.contents
            bpp = max(1, img.bits_per_pixel // 8)
            raw = ctypes.string_at(img.data, img.bytes_per_line * atlas_h)
            chan = 1 if bpp >= 3 else 0
            alpha_plane = bytearray(atlas_w * atlas_h)
            for row in range(atlas_h):
                row_off = row * img.bytes_per_line
                dst_off = row * atlas_w
                for col in range(atlas_w):
                    alpha_plane[dst_off + col] = raw[row_off + col * bpp + chan]

            x11.XDestroyImage(img_ptr)
            xft.XftDrawDestroy(draw)
            xft.XftFontClose(dpy, font_ptr)
            x11.XFreeGC(dpy, gc)
            x11.XFreePixmap(dpy, pixmap)

            self._glyph_w = float(gw)
            self._glyph_h = float(gh)
            self._char_step_x = float(gw)
            return atlas_w, atlas_h, bytes(alpha_plane)
        except Exception:
            return None
        finally:
            if owns_dpy and dpy:
                x11.XCloseDisplay(dpy)

    def _ensure_gl_resources(self):
        if self._tex is not None:
            return

        pt_size = max(8, int(round(self._font_size * 0.75)))
        family = self._font_spec or "DejaVu Sans Mono"
        if callable(self.atlas_builder):
            xft_res = self.atlas_builder(family, pt_size)
        else:
            xft_res = self._rasterize_xft_atlas("%s:size=%d" % (family, pt_size * 2))
            if xft_res is not None:
                self._glyph_w *= 0.5
                self._glyph_h *= 0.5
                self._char_step_x *= 0.5

        if xft_res is not None:
            atlas_w, atlas_h, pixels = xft_res
            self._use_linear_filter = True
        else:
            atlas_w, atlas_h = 2048, 16
            self._glyph_w = 8.0
            self._glyph_h = 16.0
            self._char_step_x = 9.0
            self._use_linear_filter = False
            pixels = bytearray(atlas_w * atlas_h)
            for code, rows in _FONT_8X13.items():
                x0 = code * 8
                for r_idx, bits in enumerate(rows):
                    y_off = (r_idx + 1) * atlas_w + x0
                    for bit in range(8):
                        if bits & (1 << (7 - bit)):
                            pixels[y_off + bit] = 255
            pixels = bytes(pixels)

        self._tex = glGenTextures(1)
        glBindTexture(GL_TEXTURE_2D, self._tex)
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1)
        glTexImage2D(
            GL_TEXTURE_2D, 0, GL_R8, atlas_w, atlas_h, 0,
            GL_RED, GL_UNSIGNED_BYTE, pixels,
        )
        if self._use_linear_filter:
            glGenerateMipmap(GL_TEXTURE_2D)
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR)
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR)
        else:
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST)
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST)

        if self._vao is None:
            self._vao = glGenVertexArrays(1)
            self._vbo = glGenBuffers(1)
            glBindVertexArray(self._vao)
            glBindBuffer(GL_ARRAY_BUFFER, self._vbo)
            stride = 4 * 4
            glEnableVertexAttribArray(0)
            glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, stride, ctypes.c_void_p(0))
            glEnableVertexAttribArray(1)
            glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, stride, ctypes.c_void_p(8))
            glBindBuffer(GL_ARRAY_BUFFER, 0)
            glBindVertexArray(0)

    def _upload_and_draw_hud(self, drawtext, w, h, bg_rgba, txt_rgb):
        cache_key = (tuple(drawtext), w, h, self._tex)
        glBindVertexArray(self._vao)
        glBindBuffer(GL_ARRAY_BUFFER, self._vbo)

        if cache_key != self._cached_key:
            char_width = self._char_step_x
            char_height = self._glyph_h
            xmargin, ymargin = 5.0, 5.0
            ypos = float(h)

            maxlen = max(len(p) for p in drawtext)
            box_w = float(maxlen * char_width + 2.0 * xmargin)
            box_h = float(len(drawtext) * char_height + 2.0 * ymargin)
            x0, y0 = 0.0, ypos - box_h
            x1, y1 = box_w, ypos
            all_floats = [
                x0, y0, 0.0, 0.0,
                x1, y0, 0.0, 0.0,
                x1, y1, 0.0, 0.0,
                x0, y0, 0.0, 0.0,
                x1, y1, 0.0, 0.0,
                x0, y1, 0.0, 0.0,
            ]
            self._cached_bg_count = 6

            ty = ypos - ymargin - char_height + 2.0
            for string in drawtext:
                tx = xmargin
                for ch in str(string):
                    code = ord(ch)
                    if 32 <= code <= 255 and code != 127:
                        u0 = code / 256.0
                        u1 = (code + 1) / 256.0
                        gx0, gy0 = tx, ty
                        gx1, gy1 = tx + self._glyph_w, ty + self._glyph_h
                        all_floats.extend([
                            gx0, gy0, u0, 1.0,
                            gx1, gy0, u1, 1.0,
                            gx1, gy1, u1, 0.0,
                            gx0, gy0, u0, 1.0,
                            gx1, gy1, u1, 0.0,
                            gx0, gy1, u0, 0.0,
                        ])
                    tx += char_width
                ty -= char_height

            self._cached_glyph_count = (len(all_floats) // 4) - self._cached_bg_count
            raw = struct.pack("<%df" % len(all_floats), *all_floats)
            glBufferData(GL_ARRAY_BUFFER, len(raw), raw, GL_DYNAMIC_DRAW)
            self._cached_key = cache_key

        ortho = _mat4_ortho(0.0, float(w), 0.0, float(h), -1.0, 1.0)
        _gl33.hud.use()
        _gl33.hud.set_mat4("u_proj", ortho)

        _gl33.hud.set_vec4("u_color", *bg_rgba)
        _gl33.hud.set_int("u_use_tex", 0)
        glDrawArrays(GL_TRIANGLES, 0, self._cached_bg_count)

        if self._cached_glyph_count > 0:
            glActiveTexture(GL_TEXTURE0)
            glBindTexture(GL_TEXTURE_2D, self._tex)
            _gl33.hud.set_int("u_tex", 0)
            _gl33.hud.set_vec4("u_color", *txt_rgb)
            _gl33.hud.set_int("u_use_tex", 1)
            glDrawArrays(GL_TRIANGLES, self._cached_bg_count, self._cached_glyph_count)
            glBindTexture(GL_TEXTURE_2D, 0)

        glBindBuffer(GL_ARRAY_BUFFER, 0)
        glBindVertexArray(0)

    def draw(self):
        if _gl33.hud is None:
            return
        messages = []
        show_list = [None]
        hide_hud_requested = False
        for a in self.hide_alls:
            cur_val = a[0]() if callable(a[0]) else hal.get_value(a[0])
            if cur_val == a[1]:
                hide_hud_requested = True
        if not self.hide_hud and not hide_hud_requested:
            for b in self.show_tags:
                tag = None
                if b[1] is None:
                    raw_val = b[0]() if callable(b[0]) else hal.get_value(b[0])
                    tag = int(raw_val + b[2])
                else:
                    cur_val = b[1]() if callable(b[1]) else hal.get_value(b[1])
                    if cur_val == b[2]:
                        tag = b[0]
                if not isinstance(tag, list):
                    tag = [tag]
                if tag is not None:
                    show_list = show_list + tag
            for c in self.hud_lines:
                if not isinstance(c[2], list):
                    c[2] = [c[2]]
                if any(item in c[2] for item in show_list):
                    if c[1] is None:
                        messages += [c[0]() if callable(c[0]) else c[0]]
                    else:
                        val = c[1]() if callable(c[1]) else hal.get_value(c[1])
                        messages += [c[0].format(val)]
            drawtext = self.strs + messages
            if not drawtext and not self.labels_3d:
                return

            self._ensure_gl_resources()
            w, h = self._get_viewport_size()

            glDisable(GL_DEPTH_TEST)
            glEnable(GL_BLEND)
            glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE)

            if drawtext:
                self._upload_and_draw_hud(
                    drawtext,
                    w,
                    h,
                    (self.hud_rgba_r, self.hud_rgba_g, self.hud_rgba_b, self.hud_rgba_a),
                    (self.hud_text_rgb_r, self.hud_text_rgb_g, self.hud_text_rgb_b, 1.0),
                )

            if self.labels_3d:
                self._draw_3d_labels(w, h, show_list)

            glDisable(GL_BLEND)
            glEnable(GL_DEPTH_TEST)

# ---------------------------------------------------------------------------
# OpenGL 3.3 Core Profile GLX Context & Camera Widget (Replaces OpenGLTk/glnav)
# ---------------------------------------------------------------------------
_GLX_DOUBLEBUFFER = 5
_GLX_RED_SIZE = 8
_GLX_GREEN_SIZE = 9
_GLX_BLUE_SIZE = 10
_GLX_DEPTH_SIZE = 12
_GLX_DRAWABLE_TYPE = 0x8010
_GLX_RENDER_TYPE = 0x8011
_GLX_WINDOW_BIT = 0x00000001
_GLX_RGBA_BIT = 0x00000001
_GLX_CONTEXT_MAJOR_VERSION_ARB = 0x2091
_GLX_CONTEXT_MINOR_VERSION_ARB = 0x2092
_GLX_CONTEXT_PROFILE_MASK_ARB = 0x9126
_GLX_CONTEXT_CORE_PROFILE_BIT_ARB = 0x00000001


class _XVisualInfo(ctypes.Structure):
    _fields_ = [
        ("visual", ctypes.c_void_p),
        ("visualid", ctypes.c_ulong),
        ("screen", ctypes.c_int),
        ("depth", ctypes.c_int),
        ("c_class", ctypes.c_int),
        ("red_mask", ctypes.c_ulong),
        ("green_mask", ctypes.c_ulong),
        ("blue_mask", ctypes.c_ulong),
        ("colormap_size", ctypes.c_int),
        ("bits_per_rgb", ctypes.c_int),
    ]


class _XSetWindowAttributes(ctypes.Structure):
    _fields_ = [
        ("background_pixmap", ctypes.c_ulong),
        ("background_pixel", ctypes.c_ulong),
        ("border_pixmap", ctypes.c_ulong),
        ("border_pixel", ctypes.c_ulong),
        ("bit_gravity", ctypes.c_int),
        ("win_gravity", ctypes.c_int),
        ("backing_store", ctypes.c_int),
        ("backing_planes", ctypes.c_ulong),
        ("backing_pixel", ctypes.c_ulong),
        ("save_under", ctypes.c_int),
        ("event_mask", ctypes.c_long),
        ("do_not_propagate_mask", ctypes.c_long),
        ("override_redirect", ctypes.c_int),
        ("colormap", ctypes.c_ulong),
        ("cursor", ctypes.c_ulong),
    ]


class VismachScene(object):
    """
    Toolkit-agnostic OpenGL 3.3 Core Profile scene, camera, backplot, and HUD renderer.
    Can be hosted directly by Tk (_GL33Canvas), Qt (QOpenGLWidget), or GTK (Gtk.GLArea).
    """

    def __init__(self, host=None):
        self.host = host
        self.r_back = 0.0
        self.g_back = 0.0
        self.b_back = 0.0
        self.perspective = True
        self.distance = 30.0
        self.near = 0.1
        self.far = 1000.0
        self.fovy = 30.0
        self.lat = 0.0
        self.lon = 0.0
        self.min_lat = -180.0
        self.max_lat = 180.0
        self.xcenter = 0.0
        self.ycenter = 0.0
        self.zcenter = 0.0
        self.rotation_vectors = None
        self.use_gradient = True
        self.bg_top = (0.11, 0.13, 0.16)
        self.bg_bottom = (0.22, 0.25, 0.30)
        self.show_gizmo = True
        self.gizmo_size = 96
        self._gizmo_hover = None
        self._track_hover = None
        self.show_shadow = True
        self.shadow_z = None       # None = auto-detect lowest Z from model bounds
        self.shadow_radius = None  # None = auto-detect XY radius from model bounds
        self.shadow_opacity = 0.38
        self._vp_w = 1
        self._vp_h = 1
        self.model = None
        self.world2view = None
        self.work2view = None
        self.tool2view = None
        self.plotdata = []
        self.plotlen = 16000
        self._hud = Hud()
        self._hud.app = self
        self.track_mode = "none"   # "none", "tool", or "work"
        self.show_track_gizmo = True
        self._bp_vao = None
        self._bp_vbo = None
        self._bp_cap = 0
        self._bp_uploaded = 0
        self._gizmo_vao = None
        self._gizmo_vbo = None

    @property
    def hud(self):
        return self._hud

    @hud.setter
    def hud(self, value):
        self._hud = value
        if value is not None:
            value.app = self

    _STANDARD_VIEWS = {
        "iso": (-55.0, -45.0),
        "top": (0.0, 0.0),
        "bottom": (180.0, 0.0),
        "front": (-90.0, 0.0),
        "back": (-90.0, 180.0),
        "right": (-90.0, -90.0),
        "left": (-90.0, 90.0),
    }

    def set_standard_view(self, name):
        ang = self._STANDARD_VIEWS.get(str(name).lower())
        if ang is not None:
            self.set_viewangle(ang[0], ang[1])

    def toggle_perspective(self):
        self.perspective = not self.perspective

    def toggle_gizmo(self):
        self.show_gizmo = not self.show_gizmo

    def toggle_gradient(self):
        self.use_gradient = not self.use_gradient

    def toggle_shadow(self):
        self.show_shadow = not self.show_shadow

    _GIZMO_TARGETS = (
        ("right",  ( 1.0,  0.0,  0.0), (0.92, 0.25, 0.25, 1.0), True),
        ("left",   (-1.0,  0.0,  0.0), (0.55, 0.20, 0.20, 1.0), False),
        ("back",   ( 0.0,  1.0,  0.0), (0.25, 0.85, 0.35, 1.0), True),
        ("front",  ( 0.0, -1.0,  0.0), (0.20, 0.52, 0.25, 1.0), False),
        ("top",    ( 0.0,  0.0,  1.0), (0.28, 0.55, 0.95, 1.0), True),
        ("bottom", ( 0.0,  0.0, -1.0), (0.20, 0.35, 0.60, 1.0), False),
    )

    def _gizmo_rot_matrix(self):
        _load_matrix(_IDENTITY_4X4)
        if self.rotation_vectors and len(self.rotation_vectors) >= 2:
            v1, v2 = self.rotation_vectors[0], self.rotation_vectors[1]
            _rotate(self.lat, v1[0], v1[1], v1[2])
            _rotate(self.lon, v2[0], v2[1], v2[2])
        else:
            _rotate(self.lat, 1.0, 0.0, 0.0)
            _rotate(self.lon, 0.0, 0.0, 1.0)
        return list(_current_matrix())

    def _has_track_ring(self):
        return bool(self.show_track_gizmo and (self.tool2view is not None or self.work2view is not None))

    _TRACK_SECTORS = (
        ("none", "None", 195.0, (0.72, 0.77, 0.85, 0.92)),
        ("tool", "Tool", 225.0, (0.95, 0.68, 0.22, 0.95)),
        ("work", "Work", 255.0, (0.22, 0.78, 0.88, 0.95)),
    )

    def _gizmo_rect(self, w, h):
        base = int(self.gizmo_size) + (32 if self._has_track_ring() else 20)
        gs = min(base, max(64, min(w, h) // 3))
        margin = 10
        return w - gs - margin, margin, gs  # gx, gy (OpenGL bottom-left), gs

    def _proj_pill_rect(self, gx, gy, gs):
        pw = max(40.0, gs * 0.36)
        ph = max(18.0, gs * 0.17)
        px1 = gx + gs - 2.0
        py1 = gy + gs - 2.0
        return px1 - pw, py1 - ph, px1, py1

    def hit_test_gizmo(self, mx, my):
        """Returns ('view', name), ('track', mode), or ('proj', 'toggle') at (mx, my), or None."""
        if not self.show_gizmo:
            return None
        w, h = self.get_viewport_size()
        gx, gy_gl, gs = self._gizmo_rect(w, h)
        py_gl = h - float(my)
        px_gl = float(mx)
        if not (gx <= px_gl <= gx + gs and gy_gl <= py_gl <= gy_gl + gs):
            return None

        # 1. Upper-right Persp/Ortho pill button
        px0, py0, px1, py1 = self._proj_pill_rect(gx, gy_gl, gs)
        if px0 <= px_gl <= px1 and py0 <= py_gl <= py1:
            return ("proj", "toggle")

        has_ring = self._has_track_ring()
        cx = gx + gs * 0.5
        cy = gy_gl + gs * 0.5
        dx_c = px_gl - cx
        dy_c = py_gl - cy
        dist_norm = hypot(dx_c, dy_c) / (gs * 0.5)

        # 2. Lower-left 90-degree tracking arc (180..270 deg, radius 0.73..1.02)
        if has_ring and 0.73 <= dist_norm <= 1.02:
            ang = degrees(atan2(dy_c, dx_c)) % 360.0
            for mode, _, mid_deg, _ in self._TRACK_SECTORS:
                if abs(((ang - mid_deg + 180.0) % 360.0) - 180.0) <= 14.5:
                    return ("track", mode)

        # 3. Upper-left Isometric/Home badge (135 deg, clear of the tracking arc)
        hit_r2 = (gs * 0.11) ** 2
        iso_x = cx - gs * 0.31
        iso_y = cy + gs * 0.31
        if (px_gl - iso_x) ** 2 + (py_gl - iso_y) ** 2 <= hit_r2:
            return ("view", "iso")

        # 4. Inner 3D XYZ axis spheres
        rot = self._gizmo_rot_matrix()
        arm_px = gs * (0.24 if has_ring else 0.30)
        best_name = None
        best_z = -1e9

        for name, (vx, vy, vz), _, _ in self._GIZMO_TARGETS:
            sx = rot[0] * vx + rot[4] * vy + rot[8] * vz
            sy = rot[1] * vx + rot[5] * vy + rot[9] * vz
            sz = rot[2] * vx + rot[6] * vy + rot[10] * vz
            tx = cx + sx * arm_px
            ty = cy + sy * arm_px
            dx = px_gl - tx
            dy = py_gl - ty
            if dx * dx + dy * dy <= hit_r2 and sz > best_z:
                best_z = sz
                best_name = name
        return ("view", best_name) if best_name is not None else None

    def hover_gizmo(self, mx, my):
        res = self.hit_test_gizmo(mx, my)
        vhit = res[1] if (res is not None and res[0] in ("view", "proj")) else None
        thit = res[1] if (res is not None and res[0] == "track") else None
        changed = (vhit != self._gizmo_hover) or (thit != self._track_hover)
        self._gizmo_hover = vhit
        self._track_hover = thit
        return changed

    def click_gizmo(self, mx, my):
        res = self.hit_test_gizmo(mx, my)
        if res is None:
            return False
        if res[0] == "view":
            self.set_standard_view(res[1])
            return True
        if res[0] == "track":
            self.set_track_mode(res[1])
            return True
        if res[0] == "proj":
            self.toggle_perspective()
            return True
        return False

    def _draw_gizmo(self, w, h):
        if not self.show_gizmo or _gl33.lit is None:
            return
        gx, gy, gs = self._gizmo_rect(w, h)
        has_ring = self._has_track_ring()
        triad_scale = 0.72 if has_ring else 0.88

        glViewport(gx, gy, gs, gs)
        glClear(GL_DEPTH_BUFFER_BIT)
        glEnable(GL_DEPTH_TEST)
        glDepthMask(GL_TRUE)
        glDisable(GL_BLEND)

        saved_proj = list(_proj_matrix)
        _proj_matrix[:] = _mat4_ortho(-1.45, 1.45, -1.45, 1.45, -5.0, 5.0)
        _push_matrix()
        _load_matrix(self._gizmo_rot_matrix())
        _scale(triad_scale, triad_scale, triad_scale)

        # Positive axis shafts (+X red, +Y green, +Z blue)
        for axis_rot, col in (
            ((90.0, 0.0, 1.0, 0.0), [0.92, 0.25, 0.25, 1.0]),
            ((-90.0, 1.0, 0.0, 0.0), [0.25, 0.85, 0.35, 1.0]),
            (None, [0.28, 0.55, 0.95, 1.0]),
        ):
            _push_matrix()
            if axis_rot is not None:
                _rotate(*axis_rot)
            _scale(0.055, 0.055, 0.82)
            _gl33.color = col
            _gl33.emission = [0.0, 0.0, 0.0]
            _gl33.draw_lit(_gl33.get_unit_cylinder(16))
            _pop_matrix()

        # Endpoint spheres (highlighted when hovered)
        for name, (vx, vy, vz), col, is_pos in self._GIZMO_TARGETS:
            hovered = (self._gizmo_hover == name)
            rad = 0.20 if hovered else (0.16 if is_pos else 0.11)
            _push_matrix()
            _translate(vx * 0.92, vy * 0.92, vz * 0.92)
            _scale(rad, rad, rad)
            _gl33.color = [min(1.0, c * 1.35) for c in col[:3]] + [1.0] if hovered else list(col)
            _gl33.emission = [0.25, 0.25, 0.25] if hovered else [0.0, 0.0, 0.0]
            _gl33.draw_lit(_gl33.get_unit_sphere(16, 10))
            _pop_matrix()

        _pop_matrix()

        # Unrotated upper-left Isometric/Home badge
        hovered_iso = (self._gizmo_hover == "iso")
        iso_rad = 0.15 if hovered_iso else 0.12
        _push_matrix()
        _load_matrix(_IDENTITY_4X4)
        _translate(-0.90, 0.90, 0.0)
        _scale(iso_rad, iso_rad, iso_rad)
        _gl33.color = [1.0, 1.0, 1.0, 1.0] if hovered_iso else [0.82, 0.84, 0.88, 1.0]
        _gl33.emission = [0.25, 0.25, 0.25] if hovered_iso else [0.0, 0.0, 0.0]
        _gl33.draw_lit(_gl33.get_unit_sphere(16, 10))
        _pop_matrix()

        _proj_matrix[:] = saved_proj
        glViewport(0, 0, w, h)

        # Draw 2D overlays: upper-right Persp/Ortho pill + lower-left 90-deg tracking arc
        if _gl33.hud is not None and self.hud is not None:
            self._draw_gizmo_overlays(w, h, gx, gy, gs, has_ring)

    def _draw_gizmo_overlays(self, w, h, gx, gy, gs, has_ring):
        glDisable(GL_DEPTH_TEST)
        glDepthMask(GL_FALSE)
        glEnable(GL_BLEND)
        glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE)

        saved_proj = list(_proj_matrix)
        _proj_matrix[:] = _mat4_ortho(0.0, float(w), 0.0, float(h), -1.0, 1.0)
        cx, cy, rad = gx + gs * 0.5, gy + gs * 0.5, gs * 0.49

        # 1. Lower-left 90-degree tracking arc sectors
        if has_ring:
            arc_mesh = _gl33.get_unit_arc_ring()
            for mode, _, mid_deg, active_col in self._TRACK_SECTORS:
                _push_matrix()
                _load_matrix(_IDENTITY_4X4)
                _translate(cx, cy, 0.0)
                _rotate(mid_deg, 0.0, 0.0, 1.0)
                _scale(rad, rad, 1.0)
                if self.track_mode == mode:
                    _gl33.color = list(active_col)
                elif self._track_hover == mode:
                    _gl33.color = [0.30, 0.35, 0.43, 0.82]
                else:
                    _gl33.color = [0.14, 0.17, 0.21, 0.62]
                _gl33.draw_flat(arc_mesh)
                _pop_matrix()

        # 2. Upper-right Persp / Ortho rounded pill button
        px0, py0, px1, py1 = self._proj_pill_rect(gx, gy, gs)
        pw, ph = px1 - px0, py1 - py0
        _push_matrix()
        _load_matrix(_IDENTITY_4X4)
        _translate((px0 + px1) * 0.5, (py0 + py1) * 0.5, 0.0)
        _scale(ph, ph, 1.0)
        if self._gizmo_hover == "toggle":
            _gl33.color = [0.32, 0.56, 0.96, 0.95] if self.perspective else [0.30, 0.68, 0.62, 0.95]
        elif self.perspective:
            _gl33.color = [0.22, 0.46, 0.85, 0.88]
        else:
            _gl33.color = [0.20, 0.56, 0.52, 0.88]
        _gl33.draw_flat(_gl33.get_unit_pill(pw / max(1.0, ph)))
        _pop_matrix()

        # 3. Labels for tracking arcs and projection pill (using dedicated _gizmo_vao/_gizmo_vbo)
        self.hud._ensure_gl_resources()
        if self.hud._tex is not None:
            if self._gizmo_vao is None:
                self._gizmo_vao = glGenVertexArrays(1)
                self._gizmo_vbo = glGenBuffers(1)
                glBindVertexArray(self._gizmo_vao)
                glBindBuffer(GL_ARRAY_BUFFER, self._gizmo_vbo)
                glEnableVertexAttribArray(0)
                glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, ctypes.c_void_p(0))
                glEnableVertexAttribArray(1)
                glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, ctypes.c_void_p(8))
            else:
                glBindVertexArray(self._gizmo_vao)
                glBindBuffer(GL_ARRAY_BUFFER, self._gizmo_vbo)

            _gl33.hud.use()
            _gl33.hud.set_mat4("u_proj", _proj_matrix)
            _gl33.hud.set_int("u_tex", 0)
            _gl33.hud.set_int("u_use_tex", 1)
            glActiveTexture(GL_TEXTURE0)
            glBindTexture(GL_TEXTURE_2D, self.hud._tex)

            # Curved tracking labels inside the 3 lower-left 27-deg sectors
            if has_ring:
                sc = 0.58
                cw, gw, gh = self.hud._char_step_x * sc, self.hud._glyph_w * sc, self.hud._glyph_h * sc
                r_mid = rad * 0.875
                step_deg = degrees(cw / max(1.0, r_mid))
                for mode, label, mid_deg, _ in self._TRACK_SECTORS:
                    a0 = mid_deg - step_deg * (len(label) - 1) * 0.5
                    floats = []
                    for i, ch in enumerate(label):
                        a = radians(a0 + i * step_deg)
                        ca, sa = cos(a), sin(a)
                        px, py = cx + r_mid * ca, cy + r_mid * sa
                        tx, ty = -sa, ca
                        rx, ry = -ca, -sa
                        hw, hh = gw * 0.5, gh * 0.5
                        u0, u1 = ord(ch) / 256.0, (ord(ch) + 1) / 256.0
                        floats.extend([
                            px - tx * hw - rx * hh, py - ty * hw - ry * hh, u0, 1.0,
                            px + tx * hw - rx * hh, py + ty * hw - ry * hh, u1, 1.0,
                            px + tx * hw + rx * hh, py + ty * hw + ry * hh, u1, 0.0,
                            px - tx * hw - rx * hh, py - ty * hw - ry * hh, u0, 1.0,
                            px + tx * hw + rx * hh, py + ty * hw + ry * hh, u1, 0.0,
                            px - tx * hw + rx * hh, py - ty * hw + ry * hh, u0, 0.0,
                        ])
                    raw = struct.pack("<%df" % len(floats), *floats)
                    glBufferData(GL_ARRAY_BUFFER, len(raw), raw, GL_STREAM_DRAW)
                    _gl33.hud.set_vec4(
                        "u_color",
                        *(0.07, 0.09, 0.12, 1.0) if self.track_mode == mode else (0.85, 0.88, 0.93, 1.0),
                    )
                    glDrawArrays(GL_TRIANGLES, 0, len(floats) // 4)

            # Horizontal centered label for the Persp / Ortho pill
            plabel = "Persp" if self.perspective else "Ortho"
            psc = 0.72
            pcw, pgw, pgh = self.hud._char_step_x * psc, self.hud._glyph_w * psc, self.hud._glyph_h * psc
            ptx = px0 + (pw - len(plabel) * pcw) * 0.5
            pty = py0 + (ph - pgh) * 0.5 + 1.0
            pfloats = []
            for ch in plabel:
                u0, u1 = ord(ch) / 256.0, (ord(ch) + 1) / 256.0
                pfloats.extend([
                    ptx, pty, u0, 1.0,  ptx + pgw, pty, u1, 1.0,  ptx + pgw, pty + pgh, u1, 0.0,
                    ptx, pty, u0, 1.0,  ptx + pgw, pty + pgh, u1, 0.0,  ptx, pty + pgh, u0, 0.0,
                ])
                ptx += pcw
            raw = struct.pack("<%df" % len(pfloats), *pfloats)
            glBufferData(GL_ARRAY_BUFFER, len(raw), raw, GL_STREAM_DRAW)
            _gl33.hud.set_vec4("u_color", 0.96, 0.98, 1.0, 1.0)
            glDrawArrays(GL_TRIANGLES, 0, len(pfloats) // 4)

            glBindTexture(GL_TEXTURE_2D, 0)
            glBindBuffer(GL_ARRAY_BUFFER, 0)
            glBindVertexArray(0)

        _proj_matrix[:] = saved_proj
        glDepthMask(GL_TRUE)
        glEnable(GL_DEPTH_TEST)

    def get_viewport_size(self):
        return max(1, int(self._vp_w)), max(1, int(self._vp_h))

    def resize(self, width, height):
        self._vp_w = max(1, int(width))
        self._vp_h = max(1, int(height))

    def set_latitudelimits(self, min_lat, max_lat):
        self.min_lat = float(min_lat)
        self.max_lat = float(max_lat)

    def set_viewangle(self, lat, lon):
        self.lat = max(self.min_lat, min(self.max_lat, float(lat)))
        self.lon = float(lon) % 360.0

    def orbit(self, dx, dy, sensitivity=0.5):
        self.lon = (self.lon + dx * sensitivity) % 360.0
        self.lat = max(self.min_lat, min(self.max_lat, self.lat + dy * sensitivity))

    def pan(self, dx, dy, viewport_height=None):
        h = max(1.0, float(viewport_height or self._vp_h or 1))
        scale = (2.0 * self.distance * tan(radians(self.fovy) * 0.5)) / h
        mv = _view_matrix
        rx, ry, rz = mv[0], mv[4], mv[8]
        ux, uy, uz = mv[1], mv[5], mv[9]
        self.xcenter -= (dx * rx - dy * ux) * scale
        self.ycenter -= (dx * ry - dy * uy) * scale
        self.zcenter -= (dx * rz - dy * uz) * scale

    def zoom(self, factor):
        self.distance = max(1e-3, self.distance * factor)

    def set_track_mode(self, mode):
        m = str(mode).lower()
        if m in ("none", "tool", "work"):
            self.track_mode = m
            self._apply_camera_tracking()

    def _apply_camera_tracking(self):
        target = None
        if self.track_mode == "tool" and self.tool2view is not None:
            target = self.tool2view
        elif self.track_mode == "work" and self.work2view is not None:
            target = self.work2view
        if target is not None and hasattr(target, "world_t"):
            wt = target.world_t
            self.xcenter = wt[12]
            self.ycenter = wt[13]
            self.zcenter = wt[14]

    def plotclear(self):
        del self.plotdata[:self.plotlen]
        self._bp_uploaded = 0

    def init_gl(self):
        """Compiles shaders and resets cached VBOs on the active OpenGL 3.3 Core context."""
        global _active_prog
        _active_prog = 0
        _gl33.lit = None
        _gl33.flat = None
        _gl33.hud = None
        _gl33.bg_grad = None
        _gl33.shadow = None
        _gl33._empty_vao = None
        _gl33.unit_meshes.clear()
        _grid_mesh_cache.clear()
        _frustum_mesh_cache.clear()
        _tri_prism_cache.clear()
        _arc_mesh_cache.clear()
        self._bp_vao = None
        self._bp_vbo = None
        self._bp_cap = 0
        self._bp_uploaded = 0
        self._gizmo_vao = None
        self._gizmo_vbo = None
        if self.hud is not None and self.hud._tex is not None:
            self.hud._tex = None
            self.hud._vao = None
            self.hud._vbo = None
            self.hud._cached_key = None
        _gl33.init()
        glDisable(GL_CULL_FACE)
        glDepthFunc(GL_LESS)
        glEnable(GL_DEPTH_TEST)
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA)

    def compute_camera_matrices(self, width=None, height=None):
        w = max(1, int(width or self._vp_w or 1))
        h = max(1, int(height or self._vp_h or 1))
        aspect = float(w) / float(h)
        if self.perspective:
            proj = _mat4_perspective(self.fovy, aspect, self.near, self.far)
        else:
            half_h = self.distance * tan(radians(self.fovy) * 0.5)
            half_w = half_h * aspect
            proj = _mat4_ortho(-half_w, half_w, -half_h, half_h, self.near, self.far)

        _load_matrix(_IDENTITY_4X4)
        _translate(0.0, 0.0, -self.distance)
        if self.rotation_vectors and len(self.rotation_vectors) >= 2:
            v1, v2 = self.rotation_vectors[0], self.rotation_vectors[1]
            _rotate(self.lat, v1[0], v1[1], v1[2])
            _rotate(self.lon, v2[0], v2[1], v2[2])
        else:
            _rotate(self.lat, 1.0, 0.0, 0.0)
            _rotate(self.lon, 0.0, 0.0, 1.0)
        _translate(-self.xcenter, -self.ycenter, -self.zcenter)
        view = list(_current_matrix())
        _view_matrix[:] = view
        return proj, view

    def _draw_backplot(self):
        count = len(self.plotdata)
        if count < 2 or _gl33.flat is None:
            return
        if self._bp_vao is None:
            self._bp_vao = glGenVertexArrays(1)
            self._bp_vbo = glGenBuffers(1)
            self._bp_cap = 0
            self._bp_uploaded = 0
            glBindVertexArray(self._bp_vao)
            glBindBuffer(GL_ARRAY_BUFFER, self._bp_vbo)
            glEnableVertexAttribArray(0)
            glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 12, ctypes.c_void_p(0))
            glBindBuffer(GL_ARRAY_BUFFER, 0)
            glBindVertexArray(0)

        glBindVertexArray(self._bp_vao)
        glBindBuffer(GL_ARRAY_BUFFER, self._bp_vbo)
        needed_bytes = count * 12
        if needed_bytes > self._bp_cap or count < self._bp_uploaded:
            new_cap = max(needed_bytes, self.plotlen * 12)
            glBufferData(GL_ARRAY_BUFFER, new_cap, None, GL_DYNAMIC_DRAW)
            self._bp_cap = new_cap
            self._bp_uploaded = 0

        if self._bp_uploaded < count:
            delta = self.plotdata[self._bp_uploaded:count]
            floats = [float(c) for p in delta for c in p]
            raw = struct.pack("<%df" % len(floats), *floats)
            glBufferSubData(GL_ARRAY_BUFFER, self._bp_uploaded * 12, len(raw), raw)
            self._bp_uploaded = count

        mvp = _mat4_mul(_proj_matrix, _current_matrix())
        _gl33.flat.use()
        _gl33.flat.set_mat4("u_mvp", mvp)
        _gl33.flat.set_vec4("u_color", 1.0, 0.5, 0.5, 1.0)
        _gl33._last_flat_color = None
        glDrawArrays(GL_LINE_STRIP, 0, count)
        glBindBuffer(GL_ARRAY_BUFFER, 0)
        glBindVertexArray(0)

    def render_frame(self, width=None, height=None):
        """Renders one complete frame into the active OpenGL 3.3 Core context."""
        global _stats_fresh, _render_pass, _has_transparent
        if width is not None and height is not None:
            self.resize(width, height)
        w, h = self.get_viewport_size()
        if w <= 1 or self.model is None:
            return

        glViewport(0, 0, w, h)
        glClearColor(self.r_back, self.g_back, self.b_back, 1.0)
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT)
        if self.use_gradient and (self.r_back == 0.0 and self.g_back == 0.0 and self.b_back == 0.0):
            _gl33.draw_gradient(self.bg_top, self.bg_bottom)

        poll_all_stats()
        if self.track_mode != "none":
            self._apply_camera_tracking()
        proj, view = self.compute_camera_matrices(w, h)
        _proj_matrix[:] = proj
        _view_matrix[:] = view
        _inv_view_matrix[:] = _mat4_invert(view)

        try:
            # Pass 1: Opaque geometry (also updates all Capture() transforms)
            _render_pass = "opaque"
            _has_transparent = False
            _gl33.color = [1.0, 1.0, 1.0, 1.0]
            _gl33.emission = [0.0, 0.0, 0.0]
            glDepthMask(GL_TRUE)
            glDisable(GL_BLEND)
            need_bounds = (
                self.show_shadow
                and (self.shadow_z is None or self.shadow_radius is None)
                and getattr(self, "_cached_shadow_model", None) is not self.model
            )
            _gl33._bounds = [None, 0.0] if need_bounds else None
            self.model.traverse()
            if need_bounds:
                b_z, b_r = _gl33._bounds
                _gl33._bounds = None
                self._cached_shadow_model = self.model
                self._auto_shadow_z = 0.0 if b_z is None else float(b_z)
                self._auto_shadow_r = b_r * 1.15 if b_r > 1e-6 else float(self.distance) * 0.32

            if self.show_shadow:
                sz = float(self.shadow_z) if self.shadow_z is not None else getattr(self, "_auto_shadow_z", 0.0)
                sr = float(self.shadow_radius) if self.shadow_radius is not None else getattr(self, "_auto_shadow_r", self.distance * 0.32)
                _gl33.draw_floor_shadow(sr, z_offset=sz, opacity=self.shadow_opacity)

            # Pass 2: Translucent geometry (only if any alpha < 1.0 was seen)
            if _has_transparent:
                _render_pass = "transparent"
                _gl33.color = [1.0, 1.0, 1.0, 1.0]
                _gl33.emission = [0.0, 0.0, 0.0]
                glEnable(GL_BLEND)
                glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA)
                glDepthMask(GL_FALSE)
                glEnable(GL_CULL_FACE)
                glCullFace(GL_BACK)
                self.model.traverse()
        finally:
            glDisable(GL_CULL_FACE)
            glDepthMask(GL_TRUE)
            glDisable(GL_BLEND)
            _render_pass = None
            _stats_fresh = False

        if self.world2view is not None and self.work2view is not None and self.tool2view is not None:
            view2world = invert(self.world2view.t)
            view2work = invert(self.work2view.t)
            tx, ty, tz = self.tool2view.t[3][:3]
            wx = tx * view2work[0][0] + ty * view2work[1][0] + tz * view2work[2][0] + view2work[3][0]
            wy = tx * view2work[0][1] + ty * view2work[1][1] + tz * view2work[2][1] + view2work[3][1]
            wz = tx * view2work[0][2] + ty * view2work[1][2] + tz * view2work[2][2] + view2work[3][2]
            if len(self.plotdata) == self.plotlen:
                del self.plotdata[:self.plotlen // 10]
                self._bp_uploaded = 0
            point = [wx, wy, wz]
            if not self.plotdata or point != self.plotdata[-1]:
                self.plotdata.append(point)

            _push_matrix()
            _mult_matrix(_rows_to_mat4(view2world))
            _mult_matrix(_rows_to_mat4(self.work2view.t))

            if hasattr(self.hud, "draw"):
                self.hud.draw()

            self._draw_backplot()
            _pop_matrix()
        elif hasattr(self.hud, "draw"):
            self.hud.draw()
        self._draw_gizmo(w, h)


_SCENE_ATTRS = frozenset((
    "r_back", "g_back", "b_back",
    "perspective", "distance", "near", "far", "fovy",
    "lat", "lon", "min_lat", "max_lat",
    "xcenter", "ycenter", "zcenter", "rotation_vectors",
    "model", "world2view", "work2view", "tool2view",
    "plotdata", "plotlen", "hud",
    "use_gradient", "bg_top", "bg_bottom", "show_gizmo", "gizmo_size",
    "show_shadow", "shadow_z", "shadow_radius", "shadow_opacity",
    "track_mode", "show_track_gizmo",
))


class _GL33Canvas(tkinter.Frame):
    """Tkinter widget hosting a true OpenGL 3.3 Core Profile child X11/GLX window."""
    def __init__(self, master=None, **kw):
        for opt in ("double", "depth", "rgba"):
            kw.pop(opt, None)
        super().__init__(master, bg="black", **kw)
        object.__setattr__(self, "scene", VismachScene(host=self))

        self._x11 = None
        self._glx = None
        self._dpy = None
        self._ctx = None
        self._win_id = None
        self._gl_initialized = False
        self._redraw_scheduled = False
        self._last_bg_hex = None
        self._vp_w = 0
        self._vp_h = 0
        self._last_mx = 0
        self._last_my = 0

        self.bind("<Map>", self._on_map)
        self.bind("<Expose>", self._on_expose)
        self.bind("<Configure>", self._on_configure)
        self.bind("<Destroy>", self._on_destroy)

        self.bind("<ButtonPress-1>", self._on_btn1_press)
        self.bind("<B1-Motion>", self._on_btn1_motion)
        self.bind("<ButtonPress-2>", self._on_btn2_press)
        self.bind("<B2-Motion>", self._on_btn2_motion)
        self.bind("<ButtonPress-3>", self._on_btn3_press)
        self.bind("<B3-Motion>", self._on_btn3_motion)
        self.bind("<Button-4>", lambda e: self._zoom(0.9))
        self.bind("<Button-5>", lambda e: self._zoom(1.1))
        self.bind("<MouseWheel>", self._on_mousewheel)
        self.bind("<Motion>", self._on_motion)
        self.bind("<Leave>", self._on_leave)

    def _init_glx(self):
        if self._ctx is not None or getattr(self, "_initializing_glx", False):
            return
        if not self.winfo_ismapped():
            return
        self._initializing_glx = True
        try:
            self.update_idletasks()
            parent_xid = self.winfo_id()
            if not parent_xid:
                return
            x11_path = ctypes.util.find_library("X11") or "libX11.so.6"
            gl_path = ctypes.util.find_library("GL") or "libGL.so.1"
            self._x11 = ctypes.CDLL(x11_path)
            self._glx = ctypes.CDLL(gl_path)

            self._x11.XOpenDisplay.argtypes = [ctypes.c_char_p]
            self._x11.XOpenDisplay.restype = ctypes.c_void_p
            self._x11.XDefaultScreen.argtypes = [ctypes.c_void_p]
            self._x11.XDefaultScreen.restype = ctypes.c_int
            self._x11.XRootWindow.argtypes = [ctypes.c_void_p, ctypes.c_int]
            self._x11.XRootWindow.restype = ctypes.c_ulong
            self._x11.XCreateColormap.argtypes = [
                ctypes.c_void_p, ctypes.c_ulong, ctypes.c_void_p, ctypes.c_int
            ]
            self._x11.XCreateColormap.restype = ctypes.c_ulong
            self._x11.XCreateWindow.argtypes = [
                ctypes.c_void_p, ctypes.c_ulong,
                ctypes.c_int, ctypes.c_int, ctypes.c_uint, ctypes.c_uint,
                ctypes.c_uint, ctypes.c_int, ctypes.c_uint, ctypes.c_void_p,
                ctypes.c_ulong, ctypes.POINTER(_XSetWindowAttributes),
            ]
            self._x11.XCreateWindow.restype = ctypes.c_ulong
            self._x11.XMapWindow.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
            self._x11.XResizeWindow.argtypes = [
                ctypes.c_void_p, ctypes.c_ulong, ctypes.c_uint, ctypes.c_uint
            ]
            self._x11.XDestroyWindow.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
            self._x11.XCloseDisplay.argtypes = [ctypes.c_void_p]
            self._x11.XSync.argtypes = [ctypes.c_void_p, ctypes.c_int]
            self._x11.XFlush.argtypes = [ctypes.c_void_p]

            self._glx.glXGetProcAddressARB.argtypes = [ctypes.c_char_p]
            self._glx.glXGetProcAddressARB.restype = ctypes.c_void_p
            self._glx.glXChooseFBConfig.argtypes = [
                ctypes.c_void_p, ctypes.c_int,
                ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int),
            ]
            self._glx.glXChooseFBConfig.restype = ctypes.POINTER(ctypes.c_void_p)
            self._glx.glXGetVisualFromFBConfig.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
            self._glx.glXGetVisualFromFBConfig.restype = ctypes.POINTER(_XVisualInfo)
            self._glx.glXMakeCurrent.argtypes = [
                ctypes.c_void_p, ctypes.c_ulong, ctypes.c_void_p
            ]
            self._glx.glXMakeCurrent.restype = ctypes.c_bool
            self._glx.glXSwapBuffers.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
            self._glx.glXDestroyContext.argtypes = [ctypes.c_void_p, ctypes.c_void_p]

            self._dpy = self._x11.XOpenDisplay(None)
            if not self._dpy:
                raise RuntimeError("Vismach Error: Could not open X11 display for OpenGL 3.3")
            screen = self._x11.XDefaultScreen(self._dpy)
            root = self._x11.XRootWindow(self._dpy, screen)

            base_fb = [
                _GLX_DRAWABLE_TYPE, _GLX_WINDOW_BIT,
                _GLX_RENDER_TYPE, _GLX_RGBA_BIT,
                _GLX_DOUBLEBUFFER, 1,
                _GLX_RED_SIZE, 8,
                _GLX_GREEN_SIZE, 8,
                _GLX_BLUE_SIZE, 8,
                _GLX_DEPTH_SIZE, 24,
            ]
            fb_attribs = (ctypes.c_int * (len(base_fb) + 1))(*base_fb, 0)
            msaa_extra = [100000, 1, 100001, 4]
            fb_msaa = (ctypes.c_int * (len(base_fb) + len(msaa_extra) + 1))(
                *base_fb, *msaa_extra, 0
            )
            n_configs = ctypes.c_int(0)
            configs = self._glx.glXChooseFBConfig(
                self._dpy, screen, fb_msaa, ctypes.byref(n_configs)
            )
            if not configs or n_configs.value == 0:
                configs = self._glx.glXChooseFBConfig(
                    self._dpy, screen, fb_attribs, ctypes.byref(n_configs)
                )
            if not configs or n_configs.value == 0:
                raise RuntimeError("Vismach Error: No suitable GLX framebuffer config found")

            fb_config = configs[0]
            vis = self._glx.glXGetVisualFromFBConfig(self._dpy, fb_config).contents

            cmap = self._x11.XCreateColormap(self._dpy, root, vis.visual, 0)
            swa = _XSetWindowAttributes()
            swa.colormap = cmap
            swa.border_pixel = 0
            swa.bit_gravity = 1  # NorthWestGravity: prevents X11 clearing exposed strips on resize
            swa.event_mask = 0x00028000  # StructureNotifyMask | ExposureMask

            w = max(1, self.winfo_width())
            h = max(1, self.winfo_height())
            self._win_id = self._x11.XCreateWindow(
                self._dpy, parent_xid,
                0, 0, w, h, 0,
                vis.depth, 1, vis.visual,
                (1 << 3) | (1 << 4) | (1 << 11) | (1 << 13),
                ctypes.byref(swa),
            )
            self._x11.XMapWindow(self._dpy, self._win_id)
            self._x11.XSync(self._dpy, 0)

            addr = self._glx.glXGetProcAddressARB(b"glXCreateContextAttribsARB")
            if addr:
                create_ctx = ctypes.CFUNCTYPE(
                    ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p,
                    ctypes.c_void_p, ctypes.c_bool, ctypes.POINTER(ctypes.c_int),
                )(addr)
                ctx_attribs = (ctypes.c_int * 7)(
                    _GLX_CONTEXT_MAJOR_VERSION_ARB, 3,
                    _GLX_CONTEXT_MINOR_VERSION_ARB, 3,
                    _GLX_CONTEXT_PROFILE_MASK_ARB, _GLX_CONTEXT_CORE_PROFILE_BIT_ARB,
                    0,
                )
                self._ctx = create_ctx(self._dpy, fb_config, None, True, ctx_attribs)

            if not self._ctx:
                raise RuntimeError("Vismach Error: Failed to create OpenGL 3.3 Core context")

            if not self._glx.glXMakeCurrent(self._dpy, self._win_id, self._ctx):
                self._glx.glXDestroyContext(self._dpy, self._ctx)
                self._ctx = None
                raise RuntimeError("Vismach Error: glXMakeCurrent failed on OpenGL 3.3 context")

            for fn_name in (b"glXSwapIntervalEXT", b"glXSwapIntervalMESA", b"glXSwapIntervalSGI"):
                addr = self._glx.glXGetProcAddressARB(fn_name)
                if addr:
                    if fn_name == b"glXSwapIntervalEXT":
                        fn = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_ulong, ctypes.c_int)(addr)
                        fn(self._dpy, self._win_id, 1)
                    else:
                        fn = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_int)(addr)
                        fn(1)
                    break

            self._gl_initialized = False
        finally:
            self._initializing_glx = False

    def activate(self):
        if self._dpy and self._win_id and self._ctx:
            self._glx.glXMakeCurrent(self._dpy, self._win_id, self._ctx)

    def swap_buffers(self):
        if self._dpy and self._win_id:
            self._glx.glXSwapBuffers(self._dpy, self._win_id)

    def _schedule_redraw(self):
        if not self._redraw_scheduled:
            self._redraw_scheduled = True
            self.after_idle(self.tkRedraw)

    def _on_map(self, _event=None):
        self._init_glx()
        self._schedule_redraw()

    def _on_expose(self, _event=None):
        self._schedule_redraw()

    def _on_destroy(self, _event=None):
        if self._dpy:
            self._glx.glXMakeCurrent(self._dpy, 0, None)
            if self._ctx:
                self._glx.glXDestroyContext(self._dpy, self._ctx)
                self._ctx = None
            if self._win_id:
                self._x11.XDestroyWindow(self._dpy, self._win_id)
                self._win_id = None
            self._x11.XCloseDisplay(self._dpy)
            self._dpy = None

    def _on_motion(self, event):
        if self.scene.hover_gizmo(event.x, event.y):
            self.tkRedraw()

    def _on_leave(self, _event=None):
        if self.scene._gizmo_hover is not None or self.scene._track_hover is not None:
            self.scene._gizmo_hover = None
            self.scene._track_hover = None
            self.tkRedraw()

    def _on_btn1_press(self, event):
        self._last_mx, self._last_my = event.x, event.y
        if self.scene.click_gizmo(event.x, event.y):
            self.tkRedraw()

    def _on_btn2_press(self, event):
        self._last_mx, self._last_my = event.x, event.y

    def _on_btn3_press(self, event):
        self._last_mx, self._last_my = event.x, event.y

    def _on_btn3_motion(self, event):
        dy = event.y - self._last_my
        self._last_mx, self._last_my = event.x, event.y
        self._zoom(1.0 + dy * 0.005)

    def _on_mousewheel(self, event):
        self._zoom(0.9 if event.delta > 0 else 1.1)

    def _sync_tk_bg(self):
        r = max(0, min(255, int(round(self.r_back * 255))))
        g = max(0, min(255, int(round(self.g_back * 255))))
        b = max(0, min(255, int(round(self.b_back * 255))))
        bg_hex = "#%02x%02x%02x" % (r, g, b)
        if bg_hex != self._last_bg_hex:
            self._last_bg_hex = bg_hex
            try:
                self.configure(bg=bg_hex)
                if self.master is not None:
                    self.master.configure(bg=bg_hex)
            except tkinter.TclError:
                pass

    def _on_configure(self, event):
        w = max(1, int(event.width))
        h = max(1, int(event.height))
        self._vp_w = w
        self._vp_h = h
        self.scene.resize(w, h)
        if self._dpy and self._win_id:
            self._x11.XResizeWindow(self._dpy, self._win_id, w, h)
            self._x11.XFlush(self._dpy)
            if self._ctx is not None:
                self.tkRedraw()
                return
        self._schedule_redraw()

    def set_latitudelimits(self, min_lat, max_lat):
        self.scene.set_latitudelimits(min_lat, max_lat)

    def set_viewangle(self, lat, lon, forcerotate=1):
        self.scene.set_viewangle(lat, lon)
        self.tkRedraw()

    def _on_btn1_motion(self, event):
        dx = event.x - self._last_mx
        dy = event.y - self._last_my
        self._last_mx, self._last_my = event.x, event.y
        if event.state & 0x0001:  # Shift + Button-1 -> orbit rotate (matches glnav)
            self.scene.orbit(dx, dy)
        else:  # Button-1 drag -> screen-space pan
            self.scene.pan(dx, dy, self._vp_h or self.winfo_height())
        self.tkRedraw()

    def _on_btn2_motion(self, event):
        dx = event.x - self._last_mx
        dy = event.y - self._last_my
        self._last_mx, self._last_my = event.x, event.y
        self.scene.orbit(dx, dy)
        self.tkRedraw()

    def _zoom(self, factor):
        self.scene.zoom(factor)
        self.tkRedraw()

    def tkRedraw(self, *_args):
        self._redraw_scheduled = False
        if not self.winfo_exists():
            return
        if self._ctx is None:
            self._init_glx()
        if self._ctx is None:
            return
        self.activate()
        if not self._gl_initialized:
            self._gl_initialized = True
            self.basic_lighting()
        w = max(1, self._vp_w or self.winfo_width())
        h = max(1, self._vp_h or self.winfo_height())
        self._sync_tk_bg()
        self.render_frame(w, h)
        glFinish()
        self.swap_buffers()

    def render_frame(self, width=None, height=None):
        self.scene.render_frame(width, height)


for _attr in _SCENE_ATTRS:
    setattr(
        _GL33Canvas,
        _attr,
        property(
            lambda self, a=_attr: getattr(self.scene, a),
            lambda self, val, a=_attr: setattr(self.scene, a, val),
        ),
    )


class O(_GL33Canvas):
    def basic_lighting(self):
        self.activate()
        self.scene.init_gl()

    def redraw(self, *args):
        w = max(1, self._vp_w or self.winfo_width())
        h = max(1, self._vp_h or self.winfo_height())
        self.scene.render_frame(w, h)

    def plotclear(self):
        self.scene.plotclear()


old_plotclear = False

def main(model, tool, work, size=10, hud=0, rotation_vectors=None, lat=0, lon=0, function=None):
    _check_stats_ready()
    app = tkinter.Tk()
    app.configure(bg="black")
    import nf
    hidpi = nf.init_hidpi(app)

    # Default 400x400 viewport is in device pixels; scale it for HiDPI.
    t = O(app, double=1, depth=1,
          width=int(round(400 * hidpi)), height=int(round(400 * hidpi)))
    # set which axes to rotate around
    if rotation_vectors: t.rotation_vectors = rotation_vectors
    # we want to be able to see the model from all angles
    t.set_latitudelimits(-180, 180)
    # set starting viewpoint if desired
    t.after(100, lambda: t.set_viewangle(lat, lon, forcerotate=1))

    vcomp = hal.component("vismach")
    vcomp.newpin("plotclear",hal.Type.BOOL,hal.Dir.IN)
    vcomp.ready()

    #there's probably a better way of doing this
    global HUD
    HUD = 0
    if(hud != 0 and hasattr(hud, "app")):
            HUD = hud
                #point our app at the global
            t.hud = HUD

    t.hud.app = t #HUD needs to know where to draw
    t.hud._font_size = int(round(t.hud._font_size * hidpi))

    # need to capture the world coordinate system
    world = Capture()

    t.model = Collection([model, world])
    t.perspective = True
    t.distance = size * 3
    t.near = size * 0.01
    t.far = size * 10.0
    t.tool2view = tool
    t.world2view = world
    t.work2view = work

    t.pack(fill="both", expand=1)
    app.update()

    _running = True

    def update():
        global old_plotclear, _stats_fresh
        if not _running:
            return
        try:
            _stats_fresh = False
            poll_all_stats()
            if function:
                function()
            if not t.winfo_exists():
                return
            t.tkRedraw()
            new_plotclear = vcomp["plotclear"]
            if new_plotclear and not old_plotclear:
                t.plotclear()
            old_plotclear = new_plotclear
        except (SystemExit, tkinter.TclError, RuntimeError, linuxcnc.error):
            pass
        except Exception as exc:
            sys.stderr.write("Vismach update warning: %s\n" % exc)
        finally:
            try:
                if _running and t.winfo_exists():
                    t.after(100, update)
            except tkinter.TclError:
                pass

    update()

    def quit(*args):
        # Stop scheduled updates and exit mainloop cleanly instead of raising
        # SystemExit inside a ctypes/OpenGL call
        nonlocal _running
        _running = False
        try:
            app.quit()
        except tkinter.TclError:
            pass

    signal.signal(signal.SIGTERM, quit)
    signal.signal(signal.SIGINT, quit)

    try:
        app.mainloop()
    except SystemExit:
        pass
