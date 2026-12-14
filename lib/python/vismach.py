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
import subprocess
import sys
import threading
import tkinter
import time
import numpy as np

from OpenGL.GL import *

_registered_stats = []
_stats_fresh = False
_render_pass = "opaque"
_has_transparent = False

def halcmd(command, warn_unlink=True):
    """Executes a single halcmd string (such as 'net ...', 'unlinkp ...', or 'setp ...')."""
    cmd = str(command).strip()
    if not cmd:
        return
    parts = cmd.split()
    is_unlink = (len(parts) >= 2 and parts[0] == "unlinkp")
    was_linked = False
    if is_unlink and warn_unlink:
        chk = subprocess.run(["halcmd", "-s", "show", "pin", parts[1]], capture_output=True, text=True)
        was_linked = (chk.returncode == 0 and any(tok in chk.stdout for tok in ("<==", "==>", "<=>")))
    res = subprocess.run(["halcmd", *parts], capture_output=True, text=True)
    if is_unlink and res.returncode == 0 and was_linked:
        sys.stderr.write("Vismach halcmd warning: unlinked %s\n" % parts[1])
    elif res.returncode != 0 and not is_unlink:
        sys.stderr.write("Vismach halcmd warning (%s): %s\n" % (cmd, res.stderr.strip()))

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

    def get_unit_disc(self, segs=36):
        m = self.unit_meshes.get(("disc", segs))
        if m is None:
            pts = [(cos(2*pi*i/segs), sin(2*pi*i/segs)) for i in range(segs + 1)]
            f = [c for i in range(segs) for c in (0,0,0, *pts[i],0, *pts[i+1],0)]
            m = self.unit_meshes[("disc", segs)] = _VBOMesh(f, stride_floats=3)
        return m

    def get_unit_pill(self, aspect=2.1, segs=12):
        key = ("pill", aspect, segs)
        m = self.unit_meshes.get(key)
        if m is None:
            r = 0.5
            cx_off = max(0.0, aspect * 0.5 - r)
            pts = [(cx_off + r * cos(radians(-90.0 + 180.0 * i / segs)), r * sin(radians(-90.0 + 180.0 * i / segs))) for i in range(segs + 1)]
            pts += [(-cx_off + r * cos(radians(90.0 + 180.0 * i / segs)), r * sin(radians(90.0 + 180.0 * i / segs))) for i in range(segs + 1)]
            floats = [c for i in range(len(pts)) for c in (0.0, 0.0, 0.0, pts[i][0], pts[i][1], 0.0, pts[(i + 1) % len(pts)][0], pts[(i + 1) % len(pts)][1], 0.0)]
            m = self.unit_meshes[key] = _VBOMesh(floats, stride_floats=3, mode=GL_TRIANGLES)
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
    where position/target may each be a Capture or a 3-element [x, y, z] list.
    """
    def __init__(self, parts, *args):
        self.parts = parts
        prefix, rest = _split_comp(args)
        if len(rest) != 3:
            raise TypeError("Track expects (parts, [prefix,] position, target, world)")
        self.point1, self.point2, self.world = rest
        cache = None
        for attr, pt in (("_p1_fns", self.point1), ("_p2_fns", self.point2)):
            if isinstance(pt, (list, tuple)):
                if len(pt) != 3:
                    raise TypeError("Track coordinate list must have 3 elements")
                if cache is None:
                    cache = _capture_caller_prefixes()
                setattr(self, attr, [_compile_arg(v, prefix, cache) for v in pt])
            else:
                setattr(self, attr, None)

    def apply(self):
        # Compute point1 and point2 in pure world coordinates so camera pan/orbit
        # cannot introduce floating-point cancellation or jitter.
        x1, y1, z1 = self.point1.world_pos(self.world) if self._p1_fns is None else [float(f()) for f in self._p1_fns]
        x2, y2, z2 = self.point2.world_pos(self.world) if self._p2_fns is None else [float(f()) for f in self._p2_fns]

        dx = x2 - x1
        dy = y2 - y1
        dz = z2 - z1
        horiz = hypot(dx, dy)
        length = hypot(horiz, dz)

        _push_matrix()
        # Move into the world Capture frame, then to point1
        _mult_matrix(self.world.world_t)
        _translate(x1, y1, z1)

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
        self.sensor_t = _mat4_to_rows(_IDENTITY_4X4)

    def capture(self):
        cur = _current_matrix()
        self.t = _mat4_to_rows(cur)
        self.world_t = _mat4_mul(_inv_view_matrix, cur)

    def world_pos(self, world=None):
        """Returns [x, y, z] in world space, or relative to `world` Capture if given."""
        if world is not None:
            m = _mat4_mul(_mat4_invert(world.world_t), self.world_t)
            return [m[12], m[13], m[14]]
        return [self.world_t[12], self.world_t[13], self.world_t[14]]

    def apply(self):
        self.capture()

    def unapply(self):
        pass


class CylindricalTool(_MeshBase, ArgsBase):
    """
    Parametric watertight cylindrical tool aligned along the Z-axis
    from z_base (default 0.0, gauge line) to -length (tool tip).
    """

    def __init__(self, *args, segments=32):
        prefix, vals = _split_prefix_and_args(args, (2, 3))
        if len(vals) == 2:
            length, diameter = vals
            z_base = 0.0
        else:
            length, diameter, z_base = vals

        self._segments = max(8, int(segments))
        # Precompute unit circle points once
        self._ring = tuple(
            (cos((2.0 * pi * i) / self._segments), sin((2.0 * pi * i) / self._segments))
            for i in range(self._segments)
        )
        self._last_dims = None
        self._cached_floats = []
        self._needs_vbo_upload = False
        self._mesh_lock = threading.Lock()
        ArgsBase.__init__(self, prefix, length, diameter, z_base)
        _MeshBase.__init__(self)

    def _current_dims(self):
        length, diameter, z_base = self.coords()
        return (
            round(max(0.0, float(length)), 5),
            round(max(0.0, float(diameter)), 5),
            round(float(z_base), 5),
        )

    def sync_dynamic(self):
        dims = self._current_dims()
        if dims == self._last_dims:
            return

        with self._mesh_lock:
            if dims == self._last_dims:
                return
            length, diameter, z_base = dims
            floats = []

            if length > 1e-6 and diameter > 1e-6:
                r = diameter * 0.5
                z_tip = z_base - length
                ring = self._ring
                segs = self._segments

                for i in range(segs):
                    c0, s0 = ring[i]
                    c1, s1 = ring[(i + 1) % segs]
                    x0, y0 = r * c0, r * s0
                    x1, y1 = r * c1, r * s1

                    floats.extend((
                        # Bottom tip cap (-Z)
                        0.0, 0.0, z_tip, 0.0, 0.0, -1.0,
                        x1, y1, z_tip, 0.0, 0.0, -1.0,
                        x0, y0, z_tip, 0.0, 0.0, -1.0,
                        # Top gauge-line cap (+Z)
                        0.0, 0.0, z_base, 0.0, 0.0, 1.0,
                        x0, y0, z_base, 0.0, 0.0, 1.0,
                        x1, y1, z_base, 0.0, 0.0, 1.0,
                        # Side wall (2 triangles)
                        x0, y0, z_tip, c0, s0, 0.0,
                        x1, y1, z_tip, c1, s1, 0.0,
                        x1, y1, z_base, c1, s1, 0.0,
                        x0, y0, z_tip, c0, s0, 0.0,
                        x1, y1, z_base, c1, s1, 0.0,
                        x0, y0, z_base, c0, s0, 0.0,
                    ))

            self._cached_floats = floats
            self._pending_floats = floats
            self._source_stamp = ("tool", dims)
            self._needs_vbo_upload = True
            self._last_dims = dims

    def _build_floats(self, filename=None, data=None):
        self.sync_dynamic()
        with self._mesh_lock:
            return self._cached_floats

    def draw(self):
        self.sync_dynamic()
        with self._mesh_lock:
            if self._needs_vbo_upload:
                if self._vbo_mesh is not None:
                    self._stale_mesh = self._vbo_mesh
                    self._vbo_mesh = None
                floats_to_upload = self._cached_floats
                self._needs_vbo_upload = False
            else:
                floats_to_upload = None

        if self._stale_mesh is not None:
            self._stale_mesh.delete()
            self._stale_mesh = None

        if floats_to_upload is not None:
            self._vbo_mesh = (
                _VBOMesh(floats_to_upload, stride_floats=6, mode=GL_TRIANGLES)
                if floats_to_upload else None
            )

        if self._vbo_mesh is not None:
            _gl33.draw_lit(self._vbo_mesh)


# ===========================================================================
# High-Rate Virtual Sensor & Contact Engine (500 - 1000 Hz)
# ===========================================================================

def _ensure_sensor_capture(target):
    """
    Accepts either a Capture() node or any visual primitive/Collection/Mesh
    and returns a Capture() attached to that node's transform frame.
    """
    if isinstance(target, Capture):
        return target
    cap = getattr(target, "_sensor_capture", None)
    if cap is not None:
        return cap
    cap = Capture()
    target._sensor_capture = cap
    if hasattr(target, "parts") and isinstance(target.parts, list):
        target.parts.append(cap)
    return cap


def _capture_local_pos(target_cap, ref_cap):
    """
    Returns the exact (x, y, z) position of `target_cap` expressed in the local
    coordinate frame of `ref_cap` (accounting for all rotations, such as B/C rotary axes).
    """
    t_obj = getattr(target_cap, "sensor_t", None)
    r_obj = getattr(ref_cap, "sensor_t", None)
    if t_obj is None or r_obj is None:
        return (0.0, 0.0, 0.0)

    px, py, pz = float(t_obj[3][0]), float(t_obj[3][1]), float(t_obj[3][2])
    ox, oy, oz = float(r_obj[3][0]), float(r_obj[3][1]), float(r_obj[3][2])
    dx, dy, dz = px - ox, py - oy, pz - oz

    lx = dx * r_obj[0][0] + dy * r_obj[0][1] + dz * r_obj[0][2]
    ly = dx * r_obj[1][0] + dy * r_obj[1][1] + dz * r_obj[1][2]
    lz = dx * r_obj[2][0] + dy * r_obj[2][1] + dz * r_obj[2][2]
    return (float(lx), float(ly), float(lz))


def _mat4_translate_only(x, y, z):
    return [
        1.0, 0.0, 0.0, 0.0,
        0.0, 1.0, 0.0, 0.0,
        0.0, 0.0, 1.0, 0.0,
        float(x), float(y), float(z), 1.0,
    ]


def _mat4_rotate_only(angle_deg, x, y, z):
    if angle_deg == 0.0:
        return list(_IDENTITY_4X4)
    rad = radians(float(angle_deg))
    c = cos(rad)
    s = sin(rad)
    length = sqrt(x * x + y * y + z * z)
    if length < 1e-12:
        return list(_IDENTITY_4X4)
    ux, uy, uz = x / length, y / length, z / length
    omc = 1.0 - c
    return [
        ux * ux * omc + c,      uy * ux * omc + uz * s, uz * ux * omc - uy * s, 0.0,
        ux * uy * omc - uz * s, uy * uy * omc + c,      uz * uy * omc + ux * s, 0.0,
        ux * uz * omc + uy * s, uy * uz * omc - ux * s, uz * uz * omc + c,      0.0,
        0.0,                    0.0,                    0.0,                    1.0,
    ]


def _mat4_scale_only(sx, sy, sz):
    return [
        float(sx), 0.0, 0.0, 0.0,
        0.0, float(sy), 0.0, 0.0,
        0.0, 0.0, float(sz), 0.0,
        0.0, 0.0, 0.0, 1.0,
    ]


def evaluate_kinematics(node, mat=None):
    """
    Traverses the Vismach scene graph without OpenGL calls and updates all
    Capture.sensor_t matrices via each node's coords() method.
    """
    if mat is None:
        mat = list(_IDENTITY_4X4)

    if isinstance(node, Capture):
        node.sensor_t = _mat4_to_rows(mat)
        return

    # If a primitive/mesh has an attached sensor Capture(), record its transform
    attached_cap = getattr(node, "_sensor_capture", None)
    if attached_cap is not None:
        attached_cap.sensor_t = _mat4_to_rows(mat)

    if isinstance(node, Translate):
        v, x, y, z = node.coords()
        m_next = _mat4_mul(mat, _mat4_translate_only(x * v, y * v, z * v))
        for part in node.parts:
            evaluate_kinematics(part, m_next)
        return

    if isinstance(node, VectorTranslate):
        x, y, z, sc = node.coords()
        m_next = _mat4_mul(mat, _mat4_translate_only(sc * x, sc * y, sc * z))
        for part in node.parts:
            evaluate_kinematics(part, m_next)
        return

    if isinstance(node, Rotate):
        if hasattr(node, "get_values"):
            c_vals = node.coords()
            var = c_vals[0] if isinstance(c_vals, (list, tuple)) else c_vals
            th, x, y, z = node.get_values()
        else:
            var, th, x, y, z = node.coords()
        m_next = _mat4_mul(mat, _mat4_rotate_only(th * var, x, y, z))
        for part in node.parts:
            evaluate_kinematics(part, m_next)
        return

    if isinstance(node, RotateEuler):
        order, th1, th2, th3 = node.coords()
        m_next = mat
        axes = _EULER_AXES.get(int(order))
        if axes is not None:
            for th, ax in zip((th1, th2, th3), axes):
                m_next = _mat4_mul(m_next, _mat4_rotate_only(th, *ax))
        for part in node.parts:
            evaluate_kinematics(part, m_next)
        return

    if isinstance(node, Scale):
        x, y, z, factor = node.coords()
        m_next = _mat4_mul(mat, _mat4_scale_only(x * factor, y * factor, z * factor))
        for part in node.parts:
            evaluate_kinematics(part, m_next)
        return

    if isinstance(node, Show):
        const, var, sc_true, sc_false = node.coords()
        sc = sc_true if const == var else sc_false
        m_next = _mat4_mul(mat, _mat4_scale_only(sc, sc, sc))
        for part in node.parts:
            evaluate_kinematics(part, m_next)
        return

    if isinstance(node, Track):
        w_t = getattr(node.world, "sensor_t", None)
        p1_t = getattr(node.point1, "sensor_t", None)
        p2_t = getattr(node.point2, "sensor_t", None)
        if w_t is not None and p1_t is not None and p2_t is not None:
            w_m = _rows_to_mat4(w_t)
            w_inv = _mat4_invert(w_m)
            p1 = _mat4_mul(w_inv, _rows_to_mat4(p1_t))
            p2 = _mat4_mul(w_inv, _rows_to_mat4(p2_t))
            dx, dy, dz = p2[12] - p1[12], p2[13] - p1[13], p2[14] - p1[14]
            horiz = hypot(dx, dy)
            length = hypot(horiz, dz)
            m_next = _mat4_mul(mat, w_m)
            m_next = _mat4_mul(m_next, _mat4_translate_only(p1[12], p1[13], p1[14]))
            if length > 1e-12:
                tilt_deg = degrees(atan2(horiz, dz))
                if horiz > 1e-12:
                    m_next = _mat4_mul(m_next, _mat4_rotate_only(tilt_deg, -dy / horiz, dx / horiz, 0.0))
                elif dz < 0.0:
                    m_next = _mat4_mul(m_next, _mat4_rotate_only(180.0, 1.0, 0.0, 0.0))
            for part in node.parts:
                evaluate_kinematics(part, m_next)
        return

    parts = getattr(node, "parts", None)
    if parts:
        for part in parts:
            evaluate_kinematics(part, mat)


_CONTAIN_RAY_DIR = np.array([1.0, 0.314159265, 0.271828182], dtype=np.float64)

def _point_in_mesh(pt, tris, bmin, bmax):
    if len(tris) == 0 or np.any(pt < bmin) or np.any(pt > bmax):
        return False
    V0, V1, V2 = tris[:, 0], tris[:, 1], tris[:, 2]
    E1 = V1 - V0
    E2 = V2 - V0
    H = np.cross(_CONTAIN_RAY_DIR, E2)
    det = np.sum(E1 * H, axis=1)
    valid = np.abs(det) > 1e-10
    if not np.any(valid):
        return False
    inv_det = np.where(valid, 1.0 / np.where(valid, det, 1.0), 0.0)
    T = pt - V0
    u = np.sum(T * H, axis=1) * inv_det
    mask = valid & (u >= 0.0) & (u <= 1.0)
    if not np.any(mask):
        return False
    Q = np.cross(T, E1)
    v = np.sum(_CONTAIN_RAY_DIR * Q, axis=1) * inv_det
    mask &= (v >= 0.0) & ((u + v) <= 1.0)
    if not np.any(mask):
        return False
    t = np.sum(E2 * Q, axis=1) * inv_det
    return (int(np.sum(mask & (t > 1e-9))) & 1) == 1

def _pack_poly_data(tris):
    """Precomputes AABBs, corners, and deduplicated undirected edges for triangle arrays."""
    tris = np.asarray(tris, dtype=np.float64).reshape(-1, 3, 3)
    bmin = tris.min(axis=(0, 1))
    bmax = tris.max(axis=(0, 1))
    corners = np.array([
        [bmin[0], bmin[1], bmin[2]],
        [bmax[0], bmin[1], bmin[2]],
        [bmin[0], bmax[1], bmin[2]],
        [bmax[0], bmax[1], bmin[2]],
        [bmin[0], bmin[1], bmax[2]],
        [bmax[0], bmin[1], bmax[2]],
        [bmin[0], bmax[1], bmax[2]],
        [bmax[0], bmax[1], bmax[2]],
    ], dtype=np.float64)

    # Deduplicate undirected edges once so closed meshes run 2x faster
    raw_e0 = np.concatenate([tris[:, 0], tris[:, 1], tris[:, 2]], axis=0)
    raw_e1 = np.concatenate([tris[:, 1], tris[:, 2], tris[:, 0]], axis=0)
    quant_0 = np.round(raw_e0 * 1e6).astype(np.int64)
    quant_1 = np.round(raw_e1 * 1e6).astype(np.int64)
    swap = (
        (quant_0[:, 0] > quant_1[:, 0])
        | ((quant_0[:, 0] == quant_1[:, 0]) & (quant_0[:, 1] > quant_1[:, 1]))
        | ((quant_0[:, 0] == quant_1[:, 0]) & (quant_0[:, 1] == quant_1[:, 1]) & (quant_0[:, 2] > quant_1[:, 2]))
    )
    keys = np.hstack([np.where(swap[:, None], quant_1, quant_0), np.where(swap[:, None], quant_0, quant_1)])
    _, unique_idx = np.unique(keys, axis=0, return_index=True)

    e0 = raw_e0[unique_idx]
    e1 = raw_e1[unique_idx]
    return {
        "tris": tris,
        "tri_min": tris.min(axis=1),
        "tri_max": tris.max(axis=1),
        "bmin": bmin,
        "bmax": bmax,
        "corners": corners,
        "e0": e0,
        "e1": e1,
        "e_min": np.minimum(e0, e1),
        "e_max": np.maximum(e0, e1),
    }


class ContactSphere:
    """Spherical contact volume attached to a Capture() or Sphere() primitive."""
    def __init__(self, target, radius=None):
        self.capture = _ensure_sensor_capture(target)
        if radius is None and isinstance(target, Sphere):
            _, _, _, radius = target.coords()
        self.radius = float(2.0 if radius is None else radius)


class ContactBox:
    """Axis-aligned box contact volume attached to a Capture() or Box() primitive."""
    def __init__(self, target, box_min=None, box_max=None):
        self.capture = _ensure_sensor_capture(target)
        if box_min is None or box_max is None:
            if isinstance(target, Box):
                x1, y1, z1, x2, y2, z2 = target.coords()
                box_min = (min(x1, x2), min(y1, y2), min(z1, z2))
                box_max = (max(x1, x2), max(y1, y2), max(z1, z2))
            else:
                raise ValueError("ContactBox requires (box_min, box_max) or a Box primitive")
        self.box_min = np.asarray(box_min, dtype=np.float64)
        self.box_max = np.asarray(box_max, dtype=np.float64)
        self._poly_cache = None

    def get_poly_data(self):
        if self._poly_cache is None:
            x0, y0, z0 = self.box_min
            x1, y1, z1 = self.box_max
            v = [
                [x0, y0, z0], [x1, y0, z0], [x1, y1, z0], [x0, y1, z0],
                [x0, y0, z1], [x1, y0, z1], [x1, y1, z1], [x0, y1, z1],
            ]
            tris = [
                [v[0], v[2], v[1]], [v[0], v[3], v[2]],  # -Z
                [v[4], v[5], v[6]], [v[4], v[6], v[7]],  # +Z
                [v[0], v[1], v[5]], [v[0], v[5], v[4]],  # -Y
                [v[2], v[3], v[7]], [v[2], v[7], v[6]],  # +Y
                [v[0], v[4], v[7]], [v[0], v[7], v[3]],  # -X
                [v[1], v[2], v[6]], [v[1], v[6], v[5]],  # +X
            ]
            self._poly_cache = _pack_poly_data(tris)
        return self._poly_cache


class ContactCylinder:
    """Cylindrical/conical contact volume attached to a Capture() or CylinderX/Y/Z() primitive."""
    def __init__(self, target, radius=None, z_min=None, z_max=None, segments=24, axis="z"):
        self.capture = _ensure_sensor_capture(target)
        self._axis = str(axis).lower()
        r_start = r_end = None
        if isinstance(target, (CylinderX, CylinderY, CylinderZ)):
            self._axis = "x" if isinstance(target, CylinderX) else ("y" if isinstance(target, CylinderY) else "z")
            p1, r1, p2, r2 = [float(v) for v in target.coords()]
            if p1 > p2:
                p1, r1, p2, r2 = p2, r2, p1, r1
            if radius is None:
                r_start, r_end = abs(r1), abs(r2)
            if z_min is None:
                z_min = p1
            if z_max is None:
                z_max = p2
        self.radius = float(10.0 if radius is None else radius)
        self.z_min = float(0.0 if z_min is None else z_min)
        self.z_max = float(10.0 if z_max is None else z_max)
        self._r1 = float(self.radius if r_start is None else r_start)
        self._r2 = float(self.radius if r_end is None else r_end)
        self._segments = int(segments)
        self._poly_cache = None

    def _pt(self, c, s, axial):
        if self._axis == "x":
            return [axial, c, s]
        if self._axis == "y":
            return [s, axial, c]
        return [c, s, axial]

    def get_poly_data(self):
        if self._poly_cache is None:
            angles = np.linspace(0.0, 2.0 * np.pi, self._segments, endpoint=False)
            cos_1, sin_1 = np.cos(angles) * self._r1, np.sin(angles) * self._r1
            cos_2, sin_2 = np.cos(angles) * self._r2, np.sin(angles) * self._r2
            tris = []
            c_min = self._pt(0.0, 0.0, self.z_min)
            c_max = self._pt(0.0, 0.0, self.z_max)
            for i in range(self._segments):
                j = (i + 1) % self._segments
                b0 = self._pt(cos_1[i], sin_1[i], self.z_min)
                b1 = self._pt(cos_1[j], sin_1[j], self.z_min)
                t0 = self._pt(cos_2[i], sin_2[i], self.z_max)
                t1 = self._pt(cos_2[j], sin_2[j], self.z_max)
                tris.extend([
                    [b0, b1, t1], [b0, t1, t0],
                    [c_max, t0, t1],
                    [c_min, b1, b0],
                ])
            self._poly_cache = _pack_poly_data(tris)
        return self._poly_cache


class ContactMesh:
    """Reloadable STL() or OBJ() contact mesh attached to a Capture() or directly to the mesh."""
    def __init__(self, target, mesh=None):
        if mesh is None and isinstance(target, _MeshBase):
            mesh = target
        if mesh is None:
            raise ValueError("ContactMesh requires an STL() or OBJ() mesh object")
        self.capture = _ensure_sensor_capture(target)
        self.mesh = mesh
        self._stamp = None
        self._poly_cache = None

    def get_poly_data(self):
        if hasattr(self.mesh, "sync_dynamic"):
            self.mesh.sync_dynamic()
        lock = getattr(self.mesh, "_mesh_lock", None)
        if lock is not None:
            with lock:
                cur_stamp = getattr(self.mesh, "_source_stamp", None)
                if self._poly_cache is not None and cur_stamp == self._stamp:
                    return self._poly_cache
                floats = list(getattr(self.mesh, "_cached_floats", None) or self.mesh._pending_floats)
        else:
            cur_stamp = getattr(self.mesh, "_source_stamp", None)
            if self._poly_cache is not None and cur_stamp == self._stamp:
                return self._poly_cache
            floats = self.mesh._pending_floats or self.mesh._build_floats(
                self.mesh._filename, self.mesh._data
            )
        if not floats:
            return None

        verts = np.asarray(floats, dtype=np.float64).reshape(-1, 6)[:, :3]
        self._poly_cache = _pack_poly_data(verts.reshape(-1, 3, 3))
        self._stamp = cur_stamp
        return self._poly_cache


class VirtualSensorLoop:
    """
    High-rate background thread (default 500 Hz) for 3D touch probes, tool setters,
    home switches, and collision detection across any combination of ContactSphere,
    ContactBox, ContactCylinder, and ContactMesh.
    Multiple contacts targeting the same (comp, pin_name) are OR-ed automatically.
    """

    def __init__(self, model=None, hz=500.0):
        self.model = model
        self.dt = 1.0 / float(hz)
        self._pin_groups = {}   # (comp, pin_name) -> list of boolean callables
        self._running = False
        self._thread = None
        self._lock = threading.Lock()

    def _register_check(self, comp, pin_name, check_fn):
        with self._lock:
            self._pin_groups.setdefault((comp, pin_name), []).append(check_fn)

    def add_contact(self, comp, pin_name, a, b, invert=False, enable=True):
        """
        Symmetric 3D contact sensor between `a` and `b` (any combination of
        ContactSphere, ContactBox, ContactCylinder, and ContactMesh).
        """
        # Normalize so if exactly one volume is a ContactSphere, it is `a`
        if isinstance(b, ContactSphere) and not isinstance(a, ContactSphere):
            a, b = b, a

        prefix_cache = _capture_caller_prefixes()
        enable_fn = _compile_hud_val(enable, prefix_cache)

        # 1. Sphere <-> Sphere
        if isinstance(a, ContactSphere) and isinstance(b, ContactSphere):
            r_sum2 = (a.radius + b.radius) ** 2

            def _check():
                if not enable_fn():
                    return False
                dx, dy, dz = _capture_local_pos(a.capture, b.capture)
                hit = (dx * dx + dy * dy + dz * dz) <= r_sum2
                return (not hit) if invert else hit

            self._register_check(comp, pin_name, _check)
            return

        # 2. Sphere <-> Box
        if isinstance(a, ContactSphere) and isinstance(b, ContactBox):
            bmin = b.box_min
            bmax = b.box_max
            r2 = a.radius ** 2
            pt = np.empty(3, dtype=np.float64)

            def _check():
                if not enable_fn():
                    return False
                pt[:] = _capture_local_pos(a.capture, b.capture)
                closest = np.clip(pt, bmin, bmax)
                diff = pt - closest
                hit = bool(np.dot(diff, diff) <= r2)
                return (not hit) if invert else hit

            self._register_check(comp, pin_name, _check)
            return

        # 3. Sphere <-> Cylinder (analytic fast-path for uniform X/Y/Z cylinders)
        if isinstance(a, ContactSphere) and isinstance(b, ContactCylinder) and abs(b._r1 - b._r2) < 1e-9:
            r_cyl = b._r1
            c_min = b.z_min
            c_max = b.z_max
            r2 = a.radius ** 2
            axis = b._axis

            def _check():
                if not enable_fn():
                    return False
                px, py, pz = _capture_local_pos(a.capture, b.capture)
                if axis == "x":
                    p_ax, p_r1, p_r2 = px, py, pz
                elif axis == "y":
                    p_ax, p_r1, p_r2 = py, px, pz
                else:
                    p_ax, p_r1, p_r2 = pz, px, py
                dr = max(0.0, hypot(p_r1, p_r2) - r_cyl)
                dz = 0.0 if c_min <= p_ax <= c_max else min(abs(p_ax - c_min), abs(p_ax - c_max))
                hit = (dr * dr + dz * dz) <= r2
                return (not hit) if invert else hit

            self._register_check(comp, pin_name, _check)
            return

        # 4. Sphere <-> Mesh
        if isinstance(a, ContactSphere) and isinstance(b, ContactMesh):
            if b.get_poly_data() is None and getattr(b.mesh, "_filename_tmpl", None) is None:
                raise ValueError("Could not extract triangle data from mesh object")
            r = a.radius
            r2 = r * r
            pt = np.empty(3, dtype=np.float64)
            tri_cache = {"poly_id": None, "data": None}

            def _get_sphere_mesh_data():
                pd = b.get_poly_data()
                if pd is None:
                    return None
                if tri_cache["data"] is not None and tri_cache["poly_id"] == id(pd):
                    return tri_cache["data"]
                tris = pd["tris"]
                A, B, C = tris[:, 0, :], tris[:, 1, :], tris[:, 2, :]
                AB, AC, BC = B - A, C - A, C - B
                normals = np.cross(AB, AC)
                n_len2 = np.sum(normals * normals, axis=1) + 1e-12
                data = {
                    "aabb_min": pd["bmin"] - r,
                    "aabb_max": pd["bmax"] + r,
                    "A": A, "B": B, "C": C,
                    "AB": AB, "AC": AC, "BC": BC,
                    "ab_len2": np.sum(AB * AB, axis=1) + 1e-12,
                    "ac_len2": np.sum(AC * AC, axis=1) + 1e-12,
                    "bc_len2": np.sum(BC * BC, axis=1) + 1e-12,
                    "normals": normals,
                    "n_len": np.sqrt(n_len2),
                    "n_len2": n_len2,
                }
                tri_cache["poly_id"] = id(pd)
                tri_cache["data"] = data
                return data

            def _check():
                if not enable_fn():
                    return False
                md = _get_sphere_mesh_data()
                if md is None:
                    return False
                pt[:] = _capture_local_pos(a.capture, b.capture)
                if np.any(pt < md["aabb_min"]) or np.any(pt > md["aabb_max"]):
                    return invert

                AP = pt - md["A"]
                n_m = md["normals"]
                signed_dist = np.sum(AP * n_m, axis=1) / md["n_len"]
                mask = np.abs(signed_dist) <= r
                if not np.any(mask):
                    pd = b.get_poly_data()
                    hit = _point_in_mesh(pt, pd["tris"], pd["bmin"], pd["bmax"]) if pd is not None else False
                    return (not hit) if invert else hit

                Ap_m = AP[mask]
                AB_m, AC_m, BC_m = md["AB"][mask], md["AC"][mask], md["BC"][mask]
                A_m, B_m = md["A"][mask], md["B"][mask]
                nm_sub = n_m[mask]
                n2_sub = md["n_len2"][mask]

                proj = pt - (np.sum(Ap_m * nm_sub, axis=1) / n2_sub)[:, None] * nm_sub
                v0, v1, v2 = AC_m, AB_m, proj - A_m
                d00 = np.sum(v0 * v0, axis=1)
                d01 = np.sum(v0 * v1, axis=1)
                d11 = np.sum(v1 * v1, axis=1)
                d20 = np.sum(v2 * v0, axis=1)
                d21 = np.sum(v2 * v1, axis=1)
                denom = d00 * d11 - d01 * d01 + 1e-12
                u = (d11 * d20 - d01 * d21) / denom
                v = (d00 * d21 - d01 * d20) / denom
                inside = (u >= 0.0) & (v >= 0.0) & (u + v <= 1.0)

                if np.any(inside):
                    if np.min(np.sum((pt - proj[inside]) ** 2, axis=1)) <= r2:
                        return not invert

                def _seg_dist2(P0, V, len2):
                    t = np.clip(np.sum((pt - P0) * V, axis=1) / len2, 0.0, 1.0)
                    closest = P0 + t[:, None] * V
                    return np.sum((pt - closest) ** 2, axis=1)

                min_d2 = min(
                    np.min(_seg_dist2(A_m, AB_m, md["ab_len2"][mask])),
                    np.min(_seg_dist2(A_m, AC_m, md["ac_len2"][mask])),
                    np.min(_seg_dist2(B_m, BC_m, md["bc_len2"][mask])),
                )
                hit = bool(min_d2 <= r2)
                if not hit:
                    pd = b.get_poly_data()
                    if pd is not None:
                        hit = _point_in_mesh(pt, pd["tris"], pd["bmin"], pd["bmax"])
                return (not hit) if invert else hit

            self._register_check(comp, pin_name, _check)
            return

        # 5. Polyhedron <-> Polyhedron (Box, Cylinder, Mesh in any combination)
        if hasattr(a, "get_poly_data") and hasattr(b, "get_poly_data"):
            self._add_poly_poly_contact(comp, pin_name, a, b, invert=invert, enable_fn=enable_fn)
            return

        raise TypeError("Unsupported contact volume pairing: %r vs %r" % (type(a), type(b)))

    def _add_poly_poly_contact(self, comp, pin_name, a, b, invert=False, enable_fn=None):
        """
        Generic OBB broad-phase + deduplicated-edge Moller-Trumbore intersection
        for any pairing of ContactBox, ContactCylinder, and ContactMesh.
        """
        Ra = np.empty((3, 3), dtype=np.float64)
        Rb = np.empty((3, 3), dtype=np.float64)
        Oa = np.empty(3, dtype=np.float64)
        Ob = np.empty(3, dtype=np.float64)

        def _seg_tri_intersect(P0, P1, V0, V1, V2):
            if len(P0) == 0 or len(V0) == 0:
                return False
            E1 = V1 - V0
            E2 = V2 - V0
            for start in range(0, len(P0), 256):
                p0_c = P0[start:start + 256]
                D = P1[start:start + 256] - p0_c
                H = np.cross(D[:, None, :], E2[None, :, :])
                det = np.sum(E1[None, :, :] * H, axis=2)
                valid = np.abs(det) > 1e-10
                if not np.any(valid):
                    continue
                inv_det = np.where(valid, 1.0 / np.where(valid, det, 1.0), 0.0)
                T = p0_c[:, None, :] - V0[None, :, :]
                u = np.sum(T * H, axis=2) * inv_det
                mask = valid & (u >= 0.0) & (u <= 1.0)
                if not np.any(mask):
                    continue
                Q = np.cross(T, E1[None, :, :])
                v = np.sum(D[:, None, :] * Q, axis=2) * inv_det
                mask &= (v >= 0.0) & ((u + v) <= 1.0)
                if not np.any(mask):
                    continue
                t = np.sum(E2[None, :, :] * Q, axis=2) * inv_det
                if np.any(mask & (t >= 0.0) & (t <= 1.0)):
                    return True
            return False

        def _check():
            if enable_fn is not None and not enable_fn():
                return False

            pa = a.get_poly_data()
            pb = b.get_poly_data()
            if pa is None or pb is None:
                return False

            ta = getattr(a.capture, "sensor_t", None)
            tb = getattr(b.capture, "sensor_t", None)
            if ta is None or tb is None:
                return False

            Ra[0, 0], Ra[1, 0], Ra[2, 0] = ta[0][0], ta[0][1], ta[0][2]
            Ra[0, 1], Ra[1, 1], Ra[2, 1] = ta[1][0], ta[1][1], ta[1][2]
            Ra[0, 2], Ra[1, 2], Ra[2, 2] = ta[2][0], ta[2][1], ta[2][2]
            Oa[0], Oa[1], Oa[2] = ta[3][0], ta[3][1], ta[3][2]

            Rb[0, 0], Rb[1, 0], Rb[2, 0] = tb[0][0], tb[0][1], tb[0][2]
            Rb[0, 1], Rb[1, 1], Rb[2, 1] = tb[1][0], tb[1][1], tb[1][2]
            Rb[0, 2], Rb[1, 2], Rb[2, 2] = tb[2][0], tb[2][1], tb[2][2]
            Ob[0], Ob[1], Ob[2] = tb[3][0], tb[3][1], tb[3][2]

            R_rel = Rb.T @ Ra
            t_rel = Rb.T @ (Oa - Ob)

            # 1. Broad-phase OBB overlap check in B's local frame
            corners_in_b = pa["corners"] @ R_rel.T + t_rel
            a_in_b_min = corners_in_b.min(axis=0)
            a_in_b_max = corners_in_b.max(axis=0)
            if np.any(a_in_b_max < pb["bmin"]) or np.any(a_in_b_min > pb["bmax"]):
                return invert

            ov_min = np.maximum(a_in_b_min, pb["bmin"])
            ov_max = np.minimum(a_in_b_max, pb["bmax"])

            # 2. Filter candidate triangles of B inside overlap volume
            mask_b = np.all((pb["tri_max"] >= ov_min) & (pb["tri_min"] <= ov_max), axis=1)
            hit = False
            if np.any(mask_b):
                e0_in_b = pa["e0"] @ R_rel.T + t_rel
                e1_in_b = pa["e1"] @ R_rel.T + t_rel
                em_min = np.minimum(e0_in_b, e1_in_b)
                em_max = np.maximum(e0_in_b, e1_in_b)
                mask_ea = np.all((em_max >= ov_min) & (em_min <= ov_max), axis=1)

                cand_b = pb["tris"][mask_b]
                hit = _seg_tri_intersect(
                    e0_in_b[mask_ea], e1_in_b[mask_ea],
                    cand_b[:, 0], cand_b[:, 1], cand_b[:, 2],
                )

                if not hit:
                    tris_a_in_b = pa["tris"] @ R_rel.T + t_rel
                    ta_min = tris_a_in_b.min(axis=1)
                    ta_max = tris_a_in_b.max(axis=1)
                    mask_a = np.all((ta_max >= ov_min) & (ta_min <= ov_max), axis=1)
                    if np.any(mask_a):
                        mask_eb = np.all((pb["e_max"] >= ov_min) & (pb["e_min"] <= ov_max), axis=1)
                        cand_a = tris_a_in_b[mask_a]
                        hit = _seg_tri_intersect(
                            pb["e0"][mask_eb], pb["e1"][mask_eb],
                            cand_a[:, 0], cand_a[:, 1], cand_a[:, 2],
                        )

            if not hit and len(pa["e0"]) > 0 and len(pb["e0"]) > 0:
                pt_a_in_b = pa["e0"][0] @ R_rel.T + t_rel
                if _point_in_mesh(pt_a_in_b, pb["tris"], pb["bmin"], pb["bmax"]):
                    hit = True
                else:
                    pt_b_in_a = R_rel.T @ (pb["e0"][0] - t_rel)
                    if _point_in_mesh(pt_b_in_a, pa["tris"], pa["bmin"], pa["bmax"]):
                        hit = True

            return (not hit) if invert else hit

        self._register_check(comp, pin_name, _check)

    # Convenience wrappers (backward compatible)
    def add_box_probe(self, comp, pin_name, probe_cap, work_cap,
                      box_min, box_max, tip_radius=2.0, invert=False, enable=True):
        self.add_contact(
            comp, pin_name,
            ContactSphere(probe_cap, radius=tip_radius),
            ContactBox(work_cap, box_min, box_max),
            invert=invert, enable=enable,
        )

    def add_stl_probe(self, comp, pin_name, probe_cap, work_cap,
                      stl_part, tip_radius=2.0, invert=False, enable=True):
        self.add_contact(
            comp, pin_name,
            ContactSphere(probe_cap, radius=tip_radius),
            ContactMesh(work_cap, stl_part),
            invert=invert, enable=enable,
        )

    def add_home_switch(self, comp, pin_name, sensor_cap, dog_cap,
                        zone=(15.0, 10.0, 10.0), invert=False, enable=True):
        zx, zy, zz = float(zone[0]), float(zone[1]), float(zone[2])
        self.add_contact(
            comp, pin_name,
            ContactSphere(sensor_cap, radius=0.0),
            ContactBox(dog_cap, (-zx, -zy, -zz), (zx, zy, zz)),
            invert=invert, enable=enable,
        )

    def start(self):
        if self._running:
            return
        self._running = True
        self._thread = threading.Thread(target=self._loop, daemon=True)
        self._thread.start()

    def stop(self):
        self._running = False

    def _loop(self):
        next_t = time.perf_counter()
        last_vals = {}
        warned_errors = set()
        while self._running:
            if self.model is not None:
                try:
                    evaluate_kinematics(self.model)
                except Exception as exc:
                    key = ("kin", type(exc).__name__, str(exc))
                    if key not in warned_errors:
                        warned_errors.add(key)
                        sys.stderr.write("Vismach sensor kinematics warning: %s\n" % exc)
                with self._lock:
                    items = list(self._pin_groups.items())
                for (comp, pin_name), checks in items:
                    val = False
                    for idx, fn in enumerate(checks):
                        try:
                            if fn():
                                val = True
                                break
                        except Exception as exc:
                            key = (pin_name, idx, type(exc).__name__, str(exc))
                            if key not in warned_errors:
                                warned_errors.add(key)
                                sys.stderr.write("Vismach sensor warning (%s): %s\n" % (pin_name, exc))
                    pin_key = (id(comp), pin_name)
                    if last_vals.get(pin_key) is not val:
                        try:
                            comp[pin_name] = val
                            last_vals[pin_key] = val
                        except Exception:
                            pass

            next_t += self.dt
            sleep_s = next_t - time.perf_counter()
            if sleep_s > 0.0:
                time.sleep(sleep_s)
            else:
                next_t = time.perf_counter()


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

def _make_hal_writer(target, pin=None):
    """Creates a callable `write(val)` that updates a dict key, hal.component pin, external HAL pin, or signal."""
    if isinstance(target, dict):
        k = str(pin)
        def _write_dict(val):
            cur = target.get(k)
            if isinstance(cur, bool):
                target[k] = bool(val)
            elif isinstance(cur, int) and not isinstance(cur, bool):
                target[k] = int(round(float(val)))
            else:
                target[k] = val if isinstance(val, bool) else float(val)
        return _write_dict

    if isinstance(target, hal.component):
        p = str(pin)
        def _write_comp(val):
            cur = target[p]
            if isinstance(cur, bool):
                target[p] = bool(val)
            elif isinstance(cur, int):
                target[p] = int(round(float(val)))
            else:
                target[p] = float(val)
        return _write_comp

    name = str(target if pin is None else pin).strip()
    if name.startswith(":"):
        sig = name[1:]
        bound_in = None
        res = subprocess.run(["halcmd", "-s", "show", "sig", sig], capture_output=True, text=True)
        for line in res.stdout.splitlines():
            parts = line.strip().split()
            for idx, tok in enumerate(parts[:-1]):
                if tok in ("<==", "<=>"):
                    bound_in = parts[idx + 1]
                    break
            if bound_in:
                break
        if bound_in is not None:
            def _write_sig_pin(val, p=bound_in):
                v_str = ("1" if val else "0") if isinstance(val, bool) else str(val)
                try:
                    hal.set_p(p, v_str)
                except Exception:
                    halcmd("setp %s %s" % (p, v_str), warn_unlink=False)
            return _write_sig_pin
        def _write_sig(val):
            v_str = ("1" if val else "0") if isinstance(val, bool) else str(val)
            halcmd("sets %s %s" % (sig, v_str), warn_unlink=False)
        return _write_sig

    def _write_pin(val):
        v_str = ("1" if val else "0") if isinstance(val, bool) else str(val)
        try:
            hal.set_p(name, v_str)
        except Exception:
            halcmd("setp %s %s" % (name, v_str), warn_unlink=False)
    return _write_pin

def _make_hal_reader(target, pin, prefix_cache):
    """Creates a zero-arg callable `read()` for a dict key, hal.component pin, external pin, signal, or expression."""
    if isinstance(target, dict):
        return _make_attr_getter(target, str(pin))
    if isinstance(target, hal.component):
        return _make_attr_getter(target, str(pin))
    name = str(target if pin is None else pin).strip()
    if "{" in name or "}" in name:
        return _compile_arg(name, None, prefix_cache)
    if name.startswith(":"):
        sig = name[1:]
        # Resolve one connected pin on the signal once at startup so live reads use fast hal.get_value()
        res = subprocess.run(["halcmd", "-s", "show", "sig", sig], capture_output=True, text=True)
        for line in res.stdout.splitlines():
            parts = line.strip().split()
            for idx, tok in enumerate(parts[:-1]):
                if tok in ("<==", "==>", "<=>"):
                    bound_pin = parts[idx + 1]
                    return _make_hal_pin_getter(bound_pin)
        sys.stderr.write("Vismach warning: HAL signal %r has no linked pins\n" % sig)
        return lambda: 0.0
    return _compile_hud_val(name, prefix_cache)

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
        self.controls = []
        self.panel_title = "Controls"
        self.panel_collapsed = False
        self._panel_pos = None          # (x0, y0, x1, y1) in OpenGL bottom-left coords
        self._ctrl_rects = []           # cached hit regions from last draw
        self._hover_ctrl = None
        self._active_slider = None      # index into self.controls during drag
        self._pressed_btn = None        # index into self.controls while mouse button held
        self._editing_idx = None        # index of slider currently in keyboard edit mode
        self._edit_buf = ""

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

    def set_panel_title(self, title="Controls", collapsed=False):
        """Sets the header title and initial collapsed state of the interactive HUD control drawer."""
        self.panel_title = str(title)
        self.panel_collapsed = bool(collapsed)

    def add_status_badge(self, label, states, tag=None):
        """
        Adds a multi-state live indicator pill to the HUD control panel.
        `states` is a list of `(condition_expr, display_text[, rgba])` tuples.
        """
        prefix_cache = _capture_caller_prefixes()
        compiled = []
        for entry in states:
            cond_fn = _compile_hud_val(entry[0], prefix_cache)
            text = str(entry[1])
            rgba = entry[2] if len(entry) > 2 else (0.22, 0.55, 0.85, 0.90)
            compiled.append((cond_fn, text, rgba))
        self.controls.append({
            "kind": "badge",
            "label": str(label),
            "states": compiled,
            "tag": tag,
        })

    def add_button(self, label, target, pin=None, value=1, momentary=True, tag=None):
        """
        Adds a clickable button to the HUD control panel.
        If `momentary=True`, writes `value` on press and `0` on release.
        """
        writer = _make_hal_writer(target, pin)
        self.controls.append({
            "kind": "button",
            "label": str(label),
            "write": writer,
            "value": value,
            "momentary": bool(momentary),
            "tag": tag,
        })

    def add_selector(self, label, options, momentary=True, tag=None):
        """
        Adds a single row with `label` on the left and inline state buttons on the right.
        `options` is a list of `(btn_label, target, active_expr[, active_rgba[, pin[, value]]])` tuples.
        """
        prefix_cache = _capture_caller_prefixes()
        compiled_opts = []
        for opt in options:
            btn_lbl = str(opt[0])
            target = opt[1]
            active_fn = _compile_hud_val(opt[2], prefix_cache)
            active_col = opt[3] if (len(opt) > 3 and opt[3] is not None) else (0.22, 0.56, 0.90, 0.94)
            pin = opt[4] if len(opt) > 4 else None
            val = opt[5] if len(opt) > 5 else 1
            compiled_opts.append({
                "label": btn_lbl,
                "write": _make_hal_writer(target, pin),
                "active": active_fn,
                "color": active_col if len(active_col) == 4 else (*active_col[:3], 0.94),
                "value": val,
            })
        self.controls.append({
            "kind": "selector",
            "label": str(label),
            "options": compiled_opts,
            "momentary": bool(momentary),
            "tag": tag,
        })

    def add_toggle(self, label, target, pin=None, initial=None, tag=None):
        """Adds a boolean checkbox toggle bound to a HAL pin or signal."""
        prefix_cache = _capture_caller_prefixes()
        reader = _make_hal_reader(target, pin, prefix_cache)
        writer = _make_hal_writer(target, pin)
        init_val = bool(initial) if initial is not None else None
        if init_val is not None:
            writer(init_val)
        self.controls.append({
            "kind": "toggle",
            "label": str(label),
            "read": reader,
            "write": writer,
            "initial": init_val,
            "tag": tag,
        })

    def add_slider(self, label, target, pin=None, min_val=0.0, max_val=1.0,
                   step=0.05, fmt="{:.2f}", initial=None, tag=None):
        """
        Adds an interactive slider with drag, [-] / [+] step buttons,
        mouse-wheel adjustment, and click-to-type numeric entry.
        """
        prefix_cache = _capture_caller_prefixes()
        reader = _make_hal_reader(target, pin, prefix_cache)
        writer = _make_hal_writer(target, pin)
        lo, hi = float(min_val), float(max_val)
        st = max(1e-9, float(step))
        init_val = max(lo, min(hi, float(initial))) if initial is not None else None
        if init_val is not None:
            writer(init_val)
        self.controls.append({
            "kind": "slider",
            "label": str(label),
            "read": reader,
            "write": writer,
            "min": lo,
            "max": hi,
            "step": st,
            "fmt": str(fmt),
            "initial": init_val,
            "tag": tag,
        })

    def apply_initial_values(self):
        """Re-applies configured `initial=` values for all controls."""
        for ctrl in self.controls:
            if ctrl.get("initial") is not None:
                ctrl["write"](ctrl["initial"])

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

    def _flush_2d_batches(self, w, h, solid_batches, glyph_batches):
        """Uploads color-grouped solid quads and text glyphs in one VBO batch and draws them."""
        if not solid_batches and not glyph_batches:
            return

        all_floats, solid_runs, glyph_runs = [], [], []
        for col, verts in solid_batches.items():
            if verts:
                start = len(all_floats) // 4
                all_floats.extend(verts)
                solid_runs.append((col, start, len(verts) // 4))

        for col, verts in glyph_batches.items():
            if verts:
                start = len(all_floats) // 4
                all_floats.extend(verts)
                glyph_runs.append((col, start, len(verts) // 4))

        if not all_floats:
            return

        glBindVertexArray(self._vao)
        glBindBuffer(GL_ARRAY_BUFFER, self._vbo)
        raw = struct.pack("<%df" % len(all_floats), *all_floats)
        glBufferData(GL_ARRAY_BUFFER, len(raw), raw, GL_DYNAMIC_DRAW)
        self._cached_key = None

        ortho = _mat4_ortho(0.0, float(w), 0.0, float(h), -1.0, 1.0)
        _gl33.hud.use()
        _gl33.hud.set_mat4("u_proj", ortho)

        if solid_runs:
            _gl33.hud.set_int("u_use_tex", 0)
            for col, start, count in solid_runs:
                _gl33.hud.set_vec4("u_color", *col)
                glDrawArrays(GL_TRIANGLES, start, count)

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

        self._flush_2d_batches(w, h, solid_batches, glyph_batches)

    @staticmethod
    def _snap_slider(ctrl, raw_val):
        lo, hi, st = ctrl["min"], ctrl["max"], ctrl["step"]
        v = max(lo, min(hi, float(raw_val)))
        snapped = lo + round((v - lo) / st) * st
        # Clean floating-point rounding artifacts based on step precision (handles 1e-5 etc.)
        s_fixed = ("%.10f" % st).rstrip("0")
        decimals = len(s_fixed.split(".")[1]) if "." in s_fixed else 0
        return max(lo, min(hi, round(snapped, decimals)))

    def _commit_text_edit(self):
        idx = self._editing_idx
        self._editing_idx = None
        if idx is None or not (0 <= idx < len(self.controls)):
            return
        ctrl = self.controls[idx]
        try:
            val = float(self._edit_buf.strip())
            ctrl["write"](self._snap_slider(ctrl, val))
        except ValueError:
            pass
        self._edit_buf = ""

    def handle_key(self, keysym, char=""):
        """Handles keyboard input when a HUD slider value box is being edited. Returns True if consumed."""
        if self._editing_idx is None:
            return False
        if keysym in ("Return", "KP_Enter"):
            self._commit_text_edit()
            return True
        if keysym == "Escape":
            self._editing_idx = None
            self._edit_buf = ""
            return True
        if keysym == "BackSpace":
            self._edit_buf = self._edit_buf[:-1]
            return True
        if char and char in "0123456789.-+":
            if char == "." and "." in self._edit_buf:
                return True
            if char in "-+" and len(self._edit_buf) > 0:
                return True
            self._edit_buf += char
            return True
        return True

    def _set_slider_from_x(self, ctrl, track_rect, px_gl):
        tx0, _, tx1, _ = track_rect
        frac = (px_gl - tx0) / max(1.0, tx1 - tx0)
        raw = ctrl["min"] + max(0.0, min(1.0, frac)) * (ctrl["max"] - ctrl["min"])
        ctrl["write"](self._snap_slider(ctrl, raw))

    def hit_test_controls(self, mx, my):
        """Returns `(kind, ctrl_idx, sub_part)` under `(mx, my)` (top-left origin), or None."""
        if not self.controls or self.hide_hud:
            return None
        _, h = self._get_viewport_size()
        px_gl = float(mx)
        py_gl = float(h) - float(my)
        for kind, idx, sub, (x0, y0, x1, y1) in reversed(self._ctrl_rects):
            if x0 <= px_gl <= x1 and y0 <= py_gl <= y1:
                return (kind, idx, sub)
        return None

    def hover_controls(self, mx, my):
        hit = self.hit_test_controls(mx, my)
        changed = (hit != self._hover_ctrl)
        self._hover_ctrl = hit
        return changed

    def press_controls(self, mx, my):
        """Handles left mouse press inside the HUD control panel. Returns True if consumed."""
        if not self.controls or self.hide_hud:
            return False
        _, h = self._get_viewport_size()
        px_gl = float(mx)
        py_gl = float(h) - float(my)
        hit = self.hit_test_controls(mx, my)

        # Clicking outside an active text-edit box commits the typed value
        if self._editing_idx is not None:
            if hit is None or hit[1] != self._editing_idx or hit[2] != "valbox":
                self._commit_text_edit()

        if hit is None:
            return False

        kind, idx, sub = hit
        if kind == "header":
            self.panel_collapsed = not self.panel_collapsed
            return True

        ctrl = self.controls[idx]
        if kind == "button":
            self._pressed_btn = idx
            ctrl["write"](ctrl["value"])
            return True

        if kind == "toggle":
            ctrl["write"](not bool(ctrl["read"]()))
            return True

        if kind == "slider":
            cur = float(ctrl["read"]())
            if sub == "dec":
                ctrl["write"](self._snap_slider(ctrl, cur - ctrl["step"]))
                return True
            if sub == "inc":
                ctrl["write"](self._snap_slider(ctrl, cur + ctrl["step"]))
                return True
            if sub == "valbox":
                self._editing_idx = idx
                self._edit_buf = str(self._snap_slider(ctrl, cur))
                return True
            if sub == "track":
                self._active_slider = (idx, None)
                for k2, i2, s2, r2 in self._ctrl_rects:
                    if i2 == idx and s2 == "track":
                        self._active_slider = (idx, r2)
                        self._set_slider_from_x(ctrl, r2, px_gl)
                        break
                return True
        if kind == "selector":
            self._pressed_btn = (idx, sub)
            opt = ctrl["options"][sub]
            opt["write"](opt["value"])
            return True
        return True

    def drag_controls(self, mx, my):
        """Updates active slider during left-button drag. Returns True if consumed."""
        if self._active_slider is None:
            return False
        idx, track_rect = self._active_slider
        if track_rect is not None and 0 <= idx < len(self.controls):
            self._set_slider_from_x(self.controls[idx], track_rect, float(mx))
        return True

    def release_controls(self):
        """Releases active slider drag or momentary button. Returns True if state changed."""
        changed = False
        if self._active_slider is not None:
            self._active_slider = None
            changed = True
        if self._pressed_btn is not None:
            pressed = self._pressed_btn
            self._pressed_btn = None
            if isinstance(pressed, tuple):
                idx, opt_idx = pressed
                if 0 <= idx < len(self.controls):
                    ctrl = self.controls[idx]
                    if ctrl.get("momentary"):
                        ctrl["options"][opt_idx]["write"](0)
            elif 0 <= pressed < len(self.controls):
                ctrl = self.controls[pressed]
                if ctrl.get("momentary"):
                    ctrl["write"](0)
            changed = True
        return changed

    def scroll_controls(self, mx, my, delta_steps):
        """Steps a hovered slider by `delta_steps * step` on mouse wheel. Returns True if consumed."""
        hit = self.hit_test_controls(mx, my)
        if hit is None or hit[0] != "slider":
            return False
        ctrl = self.controls[hit[1]]
        cur = float(ctrl["read"]())
        ctrl["write"](self._snap_slider(ctrl, cur + delta_steps * ctrl["step"]))
        return True

    def _draw_control_panel(self, w, h, show_list, top_offset=0.0):
        if not self.controls:
            self._ctrl_rects = []
            return

        cw = self._char_step_x
        ch_h = self._glyph_h
        pad_x, pad_y = 8.0, 6.0
        row_h = ch_h + 8.0
        hdr_h = ch_h + 8.0

        visible = []
        for idx, ctrl in enumerate(self.controls):
            tag = ctrl.get("tag")
            if tag is not None:
                tag_list = tag if isinstance(tag, list) else [tag]
                if not any(t in show_list for t in tag_list):
                    continue
            visible.append((idx, ctrl))

        min_row_w = [len(self.panel_title) * cw + 60.0]
        for _, c in visible:
            lbl_w = len(c["label"]) * cw
            if c["kind"] == "selector":
                opts = c["options"]
                bw = max(58.0, max(len(o["label"]) for o in opts) * cw + 14.0)
                min_row_w.append(lbl_w + len(opts) * bw + max(0, len(opts) - 1) * 4.0 + 24.0)
            else:
                min_row_w.append(lbl_w + 215.0)
        panel_w = min(max(280.0, max(min_row_w)), float(w) - 16.0)

        x0 = 8.0
        y0 = 8.0
        total_h = hdr_h + (0.0 if self.panel_collapsed else len(visible) * (row_h + 3.0) + pad_y)
        max_y1 = max(y0 + hdr_h, float(h) - top_offset - 8.0)
        y1 = min(max_y1, y0 + total_h)

        solid_batches = {}
        glyph_batches = {}
        rects = []

        def _quad(col, qx0, qy0, qx1, qy1):
            solid_batches.setdefault(col, []).extend([
                qx0, qy0, 0.0, 0.0,  qx1, qy0, 0.0, 0.0,  qx1, qy1, 0.0, 0.0,
                qx0, qy0, 0.0, 0.0,  qx1, qy1, 0.0, 0.0,  qx0, qy1, 0.0, 0.0,
            ])

        def _text(col, text_str, tx, ty, max_w=None):
            buf = glyph_batches.setdefault(col, [])
            cur_x = tx
            for ch in str(text_str):
                if max_w is not None and (cur_x + cw - tx) > max_w:
                    break
                code = ord(ch)
                if 32 <= code <= 255 and code != 127:
                    u0, u1 = code / 256.0, (code + 1) / 256.0
                    gx1, gy1 = cur_x + self._glyph_w, ty + self._glyph_h
                    buf.extend([
                        cur_x, ty, u0, 1.0,  gx1, ty, u1, 1.0,  gx1, gy1, u1, 0.0,
                        cur_x, ty, u0, 1.0,  gx1, gy1, u1, 0.0,  cur_x, gy1, u0, 0.0,
                    ])
                cur_x += cw

        bg_main = (0.08, 0.10, 0.14, 0.84)
        hdr_hovered = (self._hover_ctrl is not None and self._hover_ctrl[0] == "header")
        bg_hdr = (0.18, 0.24, 0.34, 0.94) if hdr_hovered else (0.13, 0.17, 0.24, 0.92)
        txt_main = (0.94, 0.96, 0.99, 1.0)
        txt_dim = (0.75, 0.80, 0.88, 1.0)

        # Panel background + collapsible header pinned at bottom (y0 .. y0 + hdr_h)
        _quad(bg_main, x0, y0, x0 + panel_w, y1)
        _quad(bg_hdr, x0, y0, x0 + panel_w, y0 + hdr_h)
        rects.append(("header", -1, "header", (x0, y0, x0 + panel_w, y0 + hdr_h)))
        arrow = "[+]" if self.panel_collapsed else "[-]"
        _text(txt_main, "%s %s" % (arrow, self.panel_title), x0 + pad_x, y0 + 4.0, panel_w - 2 * pad_x)

        if not self.panel_collapsed:
            cur_y1 = y1 - pad_y
            for idx, ctrl in visible:
                ry1 = cur_y1
                ry0 = ry1 - row_h
                cur_y1 = ry0 - 3.0
                kind = ctrl["kind"]
                hovered = (self._hover_ctrl is not None and self._hover_ctrl[1] == idx)
                sub_hover = self._hover_ctrl[2] if hovered else None

                if kind == "badge":
                    _text(txt_dim, ctrl["label"], x0 + pad_x, ry0 + 4.0)
                    badge_txt, badge_col = "-", (0.25, 0.28, 0.34, 0.85)
                    for cond_fn, st_txt, st_col in ctrl["states"]:
                        if cond_fn():
                            badge_txt = st_txt
                            badge_col = st_col if len(st_col) == 4 else (*st_col[:3], 0.90)
                            break
                    bw = max(90.0, len(badge_txt) * cw + 14.0)
                    bx1 = x0 + panel_w - pad_x
                    bx0 = bx1 - bw
                    _quad(badge_col, bx0, ry0 + 2.0, bx1, ry1 - 2.0)
                    _text((1.0, 1.0, 1.0, 1.0), badge_txt, bx0 + 7.0, ry0 + 4.0)

                elif kind == "button":
                    pressed = (self._pressed_btn == idx)
                    bcol = (0.28, 0.56, 0.92, 0.96) if pressed else (
                        (0.24, 0.34, 0.48, 0.92) if hovered else (0.18, 0.24, 0.34, 0.88)
                    )
                    bx0, bx1 = x0 + pad_x, x0 + panel_w - pad_x
                    _quad(bcol, bx0, ry0 + 1.0, bx1, ry1 - 1.0)
                    rects.append(("button", idx, "btn", (bx0, ry0 + 1.0, bx1, ry1 - 1.0)))
                    tx = bx0 + max(6.0, ((bx1 - bx0) - len(ctrl["label"]) * cw) * 0.5)
                    _text(txt_main, ctrl["label"], tx, ry0 + 4.0)

                elif kind == "selector":
                    opts = ctrl["options"]
                    n_opts = max(1, len(opts))
                    btn_w = max(58.0, max(len(o["label"]) for o in opts) * cw + 14.0)
                    gap = 4.0
                    total_btns_w = n_opts * btn_w + (n_opts - 1) * gap
                    bx_start = x0 + panel_w - pad_x - total_btns_w
                    label_max_w = max(20.0, bx_start - (x0 + pad_x) - 6.0)
                    _text(txt_dim, ctrl["label"], x0 + pad_x, ry0 + 4.0, label_max_w)

                    for opt_idx, opt in enumerate(opts):
                        ox0 = bx_start + opt_idx * (btn_w + gap)
                        ox1 = ox0 + btn_w
                        is_active = bool(opt["active"]())
                        is_pressed = (self._pressed_btn == (idx, opt_idx))
                        is_opt_hover = (hovered and sub_hover == opt_idx)
                        if is_pressed:
                            ocol = (0.34, 0.64, 0.98, 0.98)
                        elif is_active:
                            ocol = opt["color"]
                        elif is_opt_hover:
                            ocol = (0.24, 0.32, 0.44, 0.92)
                        else:
                            ocol = (0.15, 0.19, 0.27, 0.86)
                        _quad(ocol, ox0, ry0 + 1.0, ox1, ry1 - 1.0)
                        rects.append(("selector", idx, opt_idx, (ox0, ry0 + 1.0, ox1, ry1 - 1.0)))
                        tx = ox0 + max(4.0, (btn_w - len(opt["label"]) * cw) * 0.5)
                        _text((1.0, 1.0, 1.0, 1.0) if is_active else txt_dim, opt["label"], tx, ry0 + 4.0)

                elif kind == "toggle":
                    val = bool(ctrl["read"]())
                    _text(txt_main, ctrl["label"], x0 + pad_x, ry0 + 4.0)
                    box_sz = ch_h
                    bx1 = x0 + panel_w - pad_x
                    bx0 = bx1 - box_sz
                    by0 = ry0 + (row_h - box_sz) * 0.5
                    by1 = by0 + box_sz
                    frame_col = (0.32, 0.62, 0.95, 0.95) if hovered else (0.26, 0.32, 0.42, 0.90)
                    _quad(frame_col, bx0, by0, bx1, by1)
                    if val:
                        _quad((0.20, 0.82, 0.42, 1.0), bx0 + 3.0, by0 + 3.0, bx1 - 3.0, by1 - 3.0)
                    else:
                        _quad((0.10, 0.12, 0.16, 1.0), bx0 + 2.0, by0 + 2.0, bx1 - 2.0, by1 - 2.0)
                    rects.append(("toggle", idx, "chk", (x0 + pad_x, ry0, bx1, ry1)))

                elif kind == "slider":
                    val = float(ctrl["read"]())
                    lo, hi = ctrl["min"], ctrl["max"]
                    frac = max(0.0, min(1.0, (val - lo) / max(1e-9, hi - lo)))

                    # Layout from right: [valbox] [+] [===track===] [-]  Label
                    val_str = (self._edit_buf + "|") if self._editing_idx == idx else ctrl["fmt"].format(val)
                    val_w = max(62.0, len(val_str) * cw + 10.0)
                    vx1 = x0 + panel_w - pad_x
                    vx0 = vx1 - val_w

                    step_w = ch_h + 2.0
                    inc_x1 = vx0 - 4.0
                    inc_x0 = inc_x1 - step_w

                    track_w = max(70.0, min(130.0, panel_w * 0.34))
                    tx1 = inc_x0 - 3.0
                    tx0 = tx1 - track_w

                    dec_x1 = tx0 - 3.0
                    dec_x0 = dec_x1 - step_w

                    label_max_w = max(20.0, dec_x0 - (x0 + pad_x) - 6.0)
                    _text(txt_main, ctrl["label"], x0 + pad_x, ry0 + 4.0, label_max_w)

                    # [-] button
                    c_dec = (0.30, 0.45, 0.65, 0.95) if sub_hover == "dec" else (0.18, 0.23, 0.32, 0.90)
                    _quad(c_dec, dec_x0, ry0 + 2.0, dec_x1, ry1 - 2.0)
                    _text(txt_main, "-", dec_x0 + (step_w - cw) * 0.5, ry0 + 4.0)
                    rects.append(("slider", idx, "dec", (dec_x0, ry0 + 2.0, dec_x1, ry1 - 2.0)))

                    # Slider track & thumb
                    ty_mid = (ry0 + ry1) * 0.5
                    _quad((0.16, 0.20, 0.27, 0.95), tx0, ty_mid - 3.0, tx1, ty_mid + 3.0)
                    fill_x = tx0 + frac * (tx1 - tx0)
                    _quad((0.24, 0.58, 0.95, 0.95), tx0, ty_mid - 3.0, fill_x, ty_mid + 3.0)
                    thumb_col = (0.98, 0.85, 0.35, 1.0) if sub_hover == "track" else (0.92, 0.95, 1.0, 1.0)
                    _quad(thumb_col, fill_x - 4.0, ry0 + 3.0, fill_x + 4.0, ry1 - 3.0)
                    rects.append(("slider", idx, "track", (tx0, ry0 + 1.0, tx1, ry1 - 1.0)))

                    # [+] button
                    c_inc = (0.30, 0.45, 0.65, 0.95) if sub_hover == "inc" else (0.18, 0.23, 0.32, 0.90)
                    _quad(c_inc, inc_x0, ry0 + 2.0, inc_x1, ry1 - 2.0)
                    _text(txt_main, "+", inc_x0 + (step_w - cw) * 0.5, ry0 + 4.0)
                    rects.append(("slider", idx, "inc", (inc_x0, ry0 + 2.0, inc_x1, ry1 - 2.0)))

                    # Click-to-type numeric value box
                    is_ed = (self._editing_idx == idx)
                    vcol = (0.12, 0.28, 0.46, 0.98) if is_ed else (
                        (0.20, 0.26, 0.36, 0.95) if sub_hover == "valbox" else (0.12, 0.15, 0.21, 0.92)
                    )
                    _quad(vcol, vx0, ry0 + 2.0, vx1, ry1 - 2.0)
                    _text((1.0, 0.92, 0.55, 1.0) if is_ed else txt_main, val_str, vx0 + 5.0, ry0 + 4.0, val_w - 6.0)
                    rects.append(("slider", idx, "valbox", (vx0, ry0 + 2.0, vx1, ry1 - 2.0)))

        self._ctrl_rects = rects
        self._flush_2d_batches(w, h, solid_batches, glyph_batches)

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
            if not drawtext and not self.labels_3d and not self.controls:
                return

            self._ensure_gl_resources()
            w, h = self._get_viewport_size()

            glDisable(GL_DEPTH_TEST)
            glEnable(GL_BLEND)
            glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE)

            top_off = 0.0
            if drawtext:
                top_off = float(len(drawtext) * self._glyph_h + 10.0)
                self._upload_and_draw_hud(
                    drawtext,
                    w,
                    h,
                    (self.hud_rgba_r, self.hud_rgba_g, self.hud_rgba_b, self.hud_rgba_a),
                    (self.hud_text_rgb_r, self.hud_text_rgb_g, self.hud_text_rgb_b, 1.0),
                )

            if self.labels_3d:
                self._draw_3d_labels(w, h, show_list)

            if self.controls:
                self._draw_control_panel(w, h, show_list, top_offset=top_off)

            glDisable(GL_BLEND)
            glEnable(GL_DEPTH_TEST)
        else:
            self._ctrl_rects = []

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
        self._gizmo_vao = self._gizmo_vbo = None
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
        self._clear_hover = False
        self._plotters = []

    @property
    def hud(self):
        return self._hud

    @hud.setter
    def hud(self, value):
        self._hud = value
        if value is not None:
            value.app = self

    def _has_backplot(self):
        return bool(
            (self.world2view is not None and self.work2view is not None and self.tool2view is not None)
            or self.plotdata
        )

    _STANDARD_VIEWS = {
        "iso": (-55.0, -45.0),
        "top": (0.0, 0.0),
        "bottom": (180.0, 0.0),
        "front": (-90.0, 0.0),
        "back": (-90.0, 180.0),
        "right": (-90.0, -90.0),
        "left": (-90.0, 90.0),
    }

    def set_standard_view(self, name, step=1):
        key = str(name).lower()
        if key == "iso":
            quads = (315.0, 225.0, 135.0, 45.0)  # -45, -135, 135, 45 deg
            cur_lon = float(self.lon) % 360.0
            if abs(float(self.lat) - (-55.0)) < 1.0:
                for i, q in enumerate(quads):
                    if abs(((cur_lon - q + 180.0) % 360.0) - 180.0) < 1.0:
                        self.set_viewangle(-55.0, quads[(i + step) % 4])
                        return
            self.set_viewangle(-55.0, -45.0)
            return
        ang = self._STANDARD_VIEWS.get(key)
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
            _rotate(self.lat, *v1); _rotate(self.lon, *v2)
        else:
            _rotate(self.lat, 1.0, 0.0, 0.0); _rotate(self.lon, 0.0, 0.0, 1.0)
        return list(_current_matrix())

    _TRACK_META = {
        "none": ("Track: Off",  (0.28,0.33,0.41,0.86), (0.37,0.43,0.53,0.95), (0.94,0.96,1.0,1.0)),
        "tool": ("Track: Tool", (0.90,0.63,0.18,0.92), (0.98,0.72,0.25,0.98), (0.08,0.09,0.12,1.0)),
        "work": ("Track: Work", (0.18,0.72,0.84,0.92), (0.24,0.82,0.94,0.98), (0.08,0.09,0.12,1.0)),
    }

    def _available_track_modes(self):
        if not self.show_track_gizmo: return []
        modes = ["none"]
        if self.tool2view is not None: modes.append("tool")
        if self.work2view is not None: modes.append("work")
        return modes if len(modes) > 1 else []

    def _cycle_track_mode(self, step=1):
        modes = self._available_track_modes()
        if not modes: return
        cur = self.track_mode if self.track_mode in modes else "none"
        self.set_track_mode(modes[(modes.index(cur) + step) % len(modes)])

    def _gizmo_pill_entries(self):
        entries = [
            ("proj", "Persp" if self.perspective else "Ortho",
             (0.22,0.46,0.85,0.88) if self.perspective else (0.20,0.56,0.52,0.88),
             (0.32,0.56,0.96,0.95) if self.perspective else (0.30,0.68,0.62,0.95),
             (0.96,0.98,1.0,1.0), 0.0),
            ("iso", "Iso", (0.25,0.29,0.36,0.86), (0.35,0.41,0.50,0.95), (0.95,0.97,1.0,1.0), 0.0),
        ]
        t_modes = self._available_track_modes()
        if t_modes:
            cur = self.track_mode if self.track_mode in t_modes else "none"
            entries.append(("track", *self._TRACK_META[cur], 0.0))
        if self._has_backplot():
            has_pts = len(self.plotdata) >= 2
            c_col = (0.48,0.22,0.24,0.88) if has_pts else (0.28,0.20,0.22,0.65)
            c_txt = (0.96,0.98,1.0,1.0) if has_pts else (0.70,0.72,0.76,0.75)
            entries.append(("clear", "Clear", c_col, (0.72,0.26,0.28,0.95), c_txt, 5.0))
        return entries

    def _gizmo_layout(self, w, h):
        ts = min(int(self.gizmo_size) + 12, max(64, min(w, h) // 3))
        step_x = self.hud._char_step_x if self.hud is not None else 9.0
        pw, ph = max(78.0, len("Track: Work") * step_x * 0.72 + 16.0), max(18.0, ts * 0.19)
        entries = self._gizmo_pill_entries()
        total_h = len(entries) * ph + max(0, len(entries) - 1) * 4.0 + sum(e[5] for e in entries)
        block_h = max(float(ts), total_h)
        by0 = 10.0
        cy_mid = by0 + block_h * 0.5
        ty0 = cy_mid - ts * 0.5
        ty1 = ty0 + ts
        px1 = float(w) - 10.0
        px0 = px1 - pw
        tx0 = px0 - 6.0 - ts
        pills, cur_y = [], cy_mid + total_h * 0.5
        for pid, lbl, col, hcol, tcol, gap in entries:
            y1 = cur_y - gap
            y0 = y1 - ph
            pills.append({"id": pid, "label": lbl, "rect": (px0, y0, px1, y1), "color": col, "hover_color": hcol, "text_color": tcol})
            cur_y = y0 - 4.0
        gy0 = min(ty0, pills[-1]["rect"][1]) if pills else ty0
        gy1 = max(ty1, pills[0]["rect"][3]) if pills else ty1
        return {"triad_box": (int(round(tx0)), int(round(ty0)), int(round(ts))), "pills": pills, "bounds": (tx0, gy0, px1, gy1)}

    def hit_test_gizmo(self, mx, my):
        if not self.show_gizmo: return None
        w, h = self.get_viewport_size()
        lay = self._gizmo_layout(w, h)
        px, py = float(mx), float(h) - float(my)
        bx0, by0, bx1, by1 = lay["bounds"]
        if not (bx0 <= px <= bx1 and by0 <= py <= by1): return None
        for pill in lay["pills"]:
            x0, y0, x1, y1 = pill["rect"]
            if x0 <= px <= x1 and y0 <= py <= y1: return ("pill", pill["id"])
        tx0, ty0, ts = lay["triad_box"]
        cx, cy, hit_r2, rot, arm = tx0 + ts*0.5, ty0 + ts*0.5, (ts*0.13)**2, self._gizmo_rot_matrix(), ts*0.30
        best, best_z = None, -1e9
        for name, (vx, vy, vz), _, _ in self._GIZMO_TARGETS:
            sx = rot[0]*vx + rot[4]*vy + rot[8]*vz
            sy = rot[1]*vx + rot[5]*vy + rot[9]*vz
            sz = rot[2]*vx + rot[6]*vy + rot[10]*vz
            if (px - (cx + sx*arm))**2 + (py - (cy + sy*arm))**2 <= hit_r2 and sz > best_z:
                best, best_z = name, sz
        return ("view", best) if best is not None else None

    def hover_gizmo(self, mx, my):
        res = self.hit_test_gizmo(mx, my)
        nh = res[1] if res is not None else None
        chg = (nh != self._gizmo_hover) or self._clear_hover
        self._gizmo_hover = nh
        self._clear_hover = (nh == "clear")
        return chg

    def click_gizmo(self, mx, my, reverse=False):
        res = self.hit_test_gizmo(mx, my) if self.show_gizmo else None
        if res is None: return False
        kind, target = res
        if kind == "view": self.set_standard_view(target); return True
        if target == "proj": self.toggle_perspective(); return True
        if target == "iso": self.set_standard_view("iso", step=(-1 if reverse else 1)); return True
        if target == "track": self._cycle_track_mode(-1 if reverse else 1); return True
        if target == "clear": self.plotclear(); return True
        return False

    def hover_pointer(self, mx, my):
        """Updates hover state for both the HUD control panel and the 3D orientation gizmo."""
        hud_chg = self.hud is not None and self.hud.hover_controls(mx, my)
        giz_chg = self.hover_gizmo(mx, my)
        return hud_chg or giz_chg

    def press_pointer(self, mx, my, reverse=False):
        """Handles primary pointer press on HUD controls or the 3D orientation gizmo."""
        if self.hud is not None and self.hud.press_controls(mx, my):
            return True
        if self.click_gizmo(mx, my, reverse=reverse):
            return True
        return False

    def drag_pointer(self, mx, my):
        """Handles primary pointer drag when an interactive HUD slider is active."""
        if self.hud is not None and self.hud.drag_controls(mx, my):
            return True
        return False

    def release_pointer(self):
        """Releases any active HUD slider drag or momentary button."""
        if self.hud is not None and self.hud.release_controls():
            return True
        return False

    def scroll_pointer(self, mx, my, delta_steps, zoom_factor=None):
        """Steps a hovered HUD slider on mouse wheel, or zooms the camera otherwise."""
        if self.hud is not None and self.hud.scroll_controls(mx, my, delta_steps):
            return True
        if zoom_factor is not None:
            self.zoom(zoom_factor)
            return True
        return False

    def handle_key(self, keysym, char=""):
        """Forwards key events to an active inline HUD numeric input field."""
        if self.hud is not None and self.hud.handle_key(keysym, char):
            return True
        return False

    def leave_pointer(self):
        """Clears all HUD and gizmo hover highlights when the pointer leaves the viewport."""
        hud_chg = False
        if self.hud is not None and self.hud._hover_ctrl is not None:
            self.hud._hover_ctrl = None
            hud_chg = True
        if hud_chg or self._gizmo_hover is not None or self._clear_hover:
            self._gizmo_hover = None
            self._clear_hover = False
            return True
        return False

    def _draw_gizmo(self, w, h):
        if not self.show_gizmo or _gl33.lit is None: return
        lay = self._gizmo_layout(w, h)
        tx0, ty0, ts = lay["triad_box"]
        glDisable(GL_DEPTH_TEST); glDepthMask(GL_FALSE); glEnable(GL_BLEND)
        glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE)
        saved = list(_proj_matrix)
        _proj_matrix[:] = _mat4_ortho(0.0, float(w), 0.0, float(h), -1.0, 1.0)
        _push_matrix(); _load_matrix(_IDENTITY_4X4); _translate(tx0+ts*0.5, ty0+ts*0.5, 0.0); _scale(ts*0.46, ts*0.46, 1.0)
        _gl33.color = [0.11, 0.13, 0.17, 0.48]; _gl33.draw_flat(_gl33.get_unit_disc(36)); _pop_matrix()
        for pill in lay["pills"]:
            x0, y0, x1, y1 = pill["rect"]; pw, ph = x1-x0, y1-y0
            _push_matrix(); _load_matrix(_IDENTITY_4X4); _translate((x0+x1)*0.5, (y0+y1)*0.5, 0.0); _scale(ph, ph, 1.0)
            _gl33.color = list(pill["hover_color"] if self._gizmo_hover == pill["id"] else pill["color"])
            _gl33.draw_flat(_gl33.get_unit_pill(pw / max(1.0, ph))); _pop_matrix()
        _proj_matrix[:] = saved
        glViewport(tx0, ty0, ts, ts); glClear(GL_DEPTH_BUFFER_BIT); glEnable(GL_DEPTH_TEST); glDepthMask(GL_TRUE); glDisable(GL_BLEND)
        rot = self._gizmo_rot_matrix()
        _proj_matrix[:] = _mat4_ortho(-1.45, 1.45, -1.45, 1.45, -5.0, 5.0)
        _push_matrix(); _load_matrix(rot); _scale(0.88, 0.88, 0.88)
        for arot, col in (((90,0,1,0),[0.92,0.25,0.25,1]),((-90,1,0,0),[0.25,0.85,0.35,1]),(None,[0.28,0.55,0.95,1])):
            _push_matrix(); (arot and _rotate(*arot)); _scale(0.055, 0.055, 0.82)
            _gl33.color, _gl33.emission = col, [0.0,0.0,0.0]; _gl33.draw_lit(_gl33.get_unit_cylinder(16)); _pop_matrix()
        for name, (vx, vy, vz), col, is_pos in self._GIZMO_TARGETS:
            hov = (self._gizmo_hover == name); rad = 0.21 if hov else (0.17 if is_pos else 0.11)
            _push_matrix(); _translate(vx*0.92, vy*0.92, vz*0.92); _scale(rad, rad, rad)
            _gl33.color = [min(1.0, c*1.35) for c in col[:3]]+[1.0] if hov else list(col)
            _gl33.emission = [0.25,0.25,0.25] if hov else [0.0,0.0,0.0]; _gl33.draw_lit(_gl33.get_unit_sphere(16, 10)); _pop_matrix()
        _pop_matrix(); _proj_matrix[:] = saved; glViewport(0, 0, w, h)
        if _gl33.hud is not None and self.hud is not None:
            self._draw_gizmo_labels(w, h, lay, rot)

    def _draw_gizmo_labels(self, w, h, lay, rot):
        self.hud._ensure_gl_resources()
        if self.hud._tex is None: return
        glDisable(GL_DEPTH_TEST); glDepthMask(GL_FALSE); glEnable(GL_BLEND)
        glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE)
        saved = list(_proj_matrix); _proj_matrix[:] = _mat4_ortho(0.0, float(w), 0.0, float(h), -1.0, 1.0)
        if self._gizmo_vao is None:
            self._gizmo_vao, self._gizmo_vbo = glGenVertexArrays(1), glGenBuffers(1)
            glBindVertexArray(self._gizmo_vao); glBindBuffer(GL_ARRAY_BUFFER, self._gizmo_vbo)
            glEnableVertexAttribArray(0); glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, ctypes.c_void_p(0))
            glEnableVertexAttribArray(1); glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, ctypes.c_void_p(8))
        else:
            glBindVertexArray(self._gizmo_vao); glBindBuffer(GL_ARRAY_BUFFER, self._gizmo_vbo)
        _gl33.hud.use(); _gl33.hud.set_mat4("u_proj", _proj_matrix); _gl33.hud.set_int("u_tex", 0); _gl33.hud.set_int("u_use_tex", 1)
        glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, self.hud._tex)
        def _lbl(txt, lx, ly, sc, rgba):
            cw, gw, gh = self.hud._char_step_x*sc, self.hud._glyph_w*sc, self.hud._glyph_h*sc
            tx, ty, fl = lx - len(txt)*cw*0.5, ly - gh*0.5, []
            for ch in txt:
                c = ord(ch)
                if 32 <= c <= 255 and c != 127:
                    u0, u1 = c/256.0, (c+1)/256.0
                    fl.extend([tx,ty,u0,1, tx+gw,ty,u1,1, tx+gw,ty+gh,u1,0, tx,ty,u0,1, tx+gw,ty+gh,u1,0, tx,ty+gh,u0,0])
                tx += cw
            if fl:
                raw = struct.pack("<%df" % len(fl), *fl)
                glBufferData(GL_ARRAY_BUFFER, len(raw), raw, GL_STREAM_DRAW)
                _gl33.hud.set_vec4("u_color", *rgba); glDrawArrays(GL_TRIANGLES, 0, len(fl)//4)
        tx0, ty0, ts = lay["triad_box"]; cx, cy, tip = tx0+ts*0.5, ty0+ts*0.5, (0.92*0.88/1.45)*(ts*0.5)
        pts = sorted((rot[2]*vx+rot[6]*vy+rot[10]*vz, l, cx+(rot[0]*vx+rot[4]*vy+rot[8]*vz)*tip, cy+(rot[1]*vx+rot[5]*vy+rot[9]*vz)*tip)
                     for l,(vx,vy,vz) in (("X",(1,0,0)),("Y",(0,1,0)),("Z",(0,0,1))))
        for _, l, lx, ly in pts: _lbl(l, lx, ly - 1.2, 0.64, (0.98, 0.99, 1.0, 1.0))
        for pill in lay["pills"]:
            x0, y0, x1, y1 = pill["rect"]; _lbl(pill["label"], (x0+x1)*0.5, (y0+y1)*0.5+1.0, 0.70, pill["text_color"])
        glBindTexture(GL_TEXTURE_2D, 0); glBindBuffer(GL_ARRAY_BUFFER, 0); glBindVertexArray(0)
        _proj_matrix[:] = saved; glDepthMask(GL_TRUE); glEnable(GL_DEPTH_TEST)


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

    def clear_plotters(self):
        """Clears the backplot history on all Plotter nodes in the scene."""
        for p in self._plotters:
            if hasattr(p, "clear"):
                p.clear()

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
        self.configure(takefocus=True)
        self.bind("<ButtonRelease-1>", self._on_btn1_release)
        self.bind("<Key>", self._on_key)
        self.bind("<Button-4>", lambda e: self._on_scroll(e, 1, 0.9))
        self.bind("<Button-5>", lambda e: self._on_scroll(e, -1, 1.1))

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

    def _on_key(self, event):
        if self.scene.handle_key(event.keysym, event.char):
            self.tkRedraw()

    def _on_motion(self, event):
        if self.scene.hover_pointer(event.x, event.y):
            self.tkRedraw()

    def _on_scroll(self, event, step_dir, zoom_factor):
        if self.scene.scroll_pointer(event.x, event.y, step_dir, zoom_factor):
            self.tkRedraw()

    def _on_leave(self, _event=None):
        if self.scene.leave_pointer():
            self.tkRedraw()

    def _on_btn1_press(self, event):
        self._last_mx, self._last_my = event.x, event.y
        self.focus_set()
        if self.scene.press_pointer(event.x, event.y, reverse=bool(event.state & 0x0001)):
            self.tkRedraw()

    def _on_btn1_motion(self, event):
        if self.scene.drag_pointer(event.x, event.y):
            self.tkRedraw()
            return
        dx = event.x - self._last_mx
        dy = event.y - self._last_my
        self._last_mx, self._last_my = event.x, event.y
        if event.state & 0x0001:  # Shift + Button-1 -> orbit rotate (matches glnav)
            self.scene.orbit(dx, dy)
        else:  # Button-1 drag -> screen-space pan
            self.scene.pan(dx, dy, self._vp_h or self.winfo_height())
        self.tkRedraw()

    def _on_btn1_release(self, _event=None):
        if self.scene.release_pointer():
            self.tkRedraw()

    def _on_btn2_press(self, event):
        self._last_mx, self._last_my = event.x, event.y

    def _on_btn2_motion(self, event):
        dx = event.x - self._last_mx
        dy = event.y - self._last_my
        self._last_mx, self._last_my = event.x, event.y
        self.scene.orbit(dx, dy)
        self.tkRedraw()

    def _on_btn3_press(self, event):
        self._last_mx, self._last_my = event.x, event.y
        if self.scene.click_gizmo(event.x, event.y, reverse=True):
            self.tkRedraw()

    def _on_btn3_motion(self, event):
        dy = event.y - self._last_my
        self._last_mx, self._last_my = event.x, event.y
        self._zoom(1.0 + dy * 0.005)

    def _on_mousewheel(self, event):
        step_dir = 1 if event.delta > 0 else -1
        self._on_scroll(event, step_dir, 0.9 if event.delta > 0 else 1.1)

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

def main(model, tool, work, size=10, hud=0, rotation_vectors=None, lat=0, lon=0, function=None, sensors=None):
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
    if hasattr(t.hud, "apply_initial_values"):
        t.hud.apply_initial_values()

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

    if sensors is not None:
        if getattr(sensors, "model", None) is None:
            sensors.model = model
        if hasattr(sensors, "start"):
            sensors.start()

    try:
        app.mainloop()
    except SystemExit:
        pass
    finally:
        if sensors is not None and hasattr(sensors, "stop"):
            sensors.stop()

