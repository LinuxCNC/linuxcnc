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

import sys, rs274.OpenGLTk, signal, hal
import tkinter

from OpenGL.GL import *
from OpenGL.GLU import *
from math import *
import glnav
import os
import struct
import inspect
import operator
import linuxcnc
import threading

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


def _sync_gl_modelview():
    """Uploads the current pure-Python modelview matrix to legacy GL (removed in Commit 3)."""
    glMatrixMode(GL_MODELVIEW)
    glLoadMatrixf((GLfloat * 16)(*_current_matrix()))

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
    """Detects an optional leading prefix (hal.component, linuxcnc.stat, hal, dict) in *args."""
    if args and _is_valid_prefix_obj(args[0]):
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

    # redundant once we move to OpenGl 3.3
    @property
    def q(self):
        quad = self.__dict__.get("_q")
        if quad is None:
            quad = gluNewQuadric()
            self.__dict__["_q"] = quad
        return quad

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

class Track(Collection, ArgsBase):
    """move and rotate an object to point from one capture()'d coordinate system to another.
    We need "world" to convert coordinates from GL_MODELVIEW coordinates to our coordinate system
    Supports:
      - Track(parts, position, target, world)
      - Track(parts, prefix, position, target, world)
    """
    def __init__(self, parts, *args):
        self.parts = parts
        comp, rest = _split_comp(args)
        if len(rest) != 3:
            raise TypeError("Track expects (parts, [prefix,] position, target, world)")

        position, target, world = rest
        self.world = world

        expr_args = []
        if isinstance(position, (list, tuple)):
            if len(position) != 3:
                raise ValueError("Track position list must have 3 coordinates")
            self._pos_capture = None
            self._pos_slice = (0, 3)
            expr_args.extend(position)
        else:
            self._pos_capture = position
            self._pos_slice = None

        if isinstance(target, (list, tuple)):
            if len(target) != 3:
                raise ValueError("Track target list must have 3 coordinates")
            self._tgt_capture = None
            start = len(expr_args)
            self._tgt_slice = (start, start + 3)
            expr_args.extend(target)
        else:
            self._tgt_capture = target
            self._tgt_slice = None

        ArgsBase.__init__(self, comp, *expr_args)

    def _resolve_endpoints(self, vals):
        w_inv = invert(self.world.t)
        if self._pos_capture is not None:
            p = matmul(self._pos_capture.t, w_inv)
            x1, y1, z1 = p[3][0], p[3][1], p[3][2]
        else:
            x1, y1, z1 = vals[self._pos_slice[0]:self._pos_slice[1]]

        if self._tgt_capture is not None:
            t = matmul(self._tgt_capture.t, w_inv)
            x2, y2, z2 = t[3][0], t[3][1], t[3][2]
        else:
            x2, y2, z2 = vals[self._tgt_slice[0]:self._tgt_slice[1]]

        return x1, y1, z1, x2, y2, z2

    def apply(self):
        vals = self.coords()
        x1, y1, z1, x2, y2, z2 = self._resolve_endpoints(vals)
        dx, dy, dz = x2 - x1, y2 - y1, z2 - z1
        length = sqrt(dx * dx + dy * dy + dz * dz)
        if length < 1e-9:
            _push_matrix()
            _translate(x1, y1, z1)
            return
        axis = (1, 0, 0) if hypot(dx, dy) < 0.001 else self.cross((dx, dy, dz), (0, 0, 1))
        angle = -atan2(hypot(dx, dy), dz) * 180.0 / pi
        _push_matrix()
        _translate(x1, y1, z1)
        _rotate(angle, *axis)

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
    """
    Sets RGBA material color and optional emissive glow (0.0..1.0).
    Supports:
      - Color(parts, color[, glow])
      - Color(parts, prefix, color[, glow])
      - Color(color, parts)  # legacy swapped order (opaque only, no glow)
    """
    def __init__(self, *args, **kwargs):
        if not args:
            raise TypeError("Color expects (parts, [prefix,] color[, glow]) or (color, parts)")
        glow = kwargs.get("glow", 0.0)
        if _is_parts_list(args[0]):
            parts = args[0]
            comp, rest = _split_comp(args[1:])
            if len(rest) == 1:
                color = rest[0]
            elif len(rest) == 2:
                color, glow = rest
            else:
                raise TypeError("Color expects (parts, [prefix,] color[, glow])")
            rgba = list(color) + ([1.0] if len(color) == 3 else [])
            if len(rgba) != 4:
                raise ValueError("Color specification must have 3 (RGB) or 4 (RGBA) channels")
        elif len(args) == 2 and _is_parts_list(args[1]):
            if "glow" in kwargs:
                raise TypeError("Legacy Color(color, parts) does not support glow")
            color, parts, comp, glow = args[0], args[1], None, 0.0
            if len(color) not in (3, 4):
                raise ValueError("Color specification must have 3 (RGB) or 4 (RGBA) channels")
            # Legacy swapped order has always rendered opaque for any A
            rgba = [color[0], color[1], color[2], 1.0]
        else:
            raise TypeError("Color expects (parts, [prefix,] color[, glow]) or (color, parts)")

        self.parts = parts
        self.vol = 0
        ArgsBase.__init__(self, comp, *(rgba + [glow]))

    def traverse(self):
        global _has_transparent
        r, g, b, a, glow = self.coords()
        is_transparent = a < 1.0
        if is_transparent:
            _has_transparent = True
        if a <= 0.0:
            return

        in_pass = (not is_transparent) if _render_pass == "opaque" else is_transparent
        glPushAttrib(GL_LIGHTING_BIT | GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT)
        if in_pass:
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE)
            glDepthMask(GL_TRUE if _render_pass == "opaque" else GL_FALSE)
        else:
            glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE)
            glDepthMask(GL_FALSE)
        glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE, [r, g, b, a])
        if glow:
            g_val = float(glow)
            glMaterialfv(GL_FRONT_AND_BACK, GL_EMISSION, [r * g_val, g * g_val, b * g_val, 1.0])
        else:
            glMaterialfv(GL_FRONT_AND_BACK, GL_EMISSION, [0.0, 0.0, 0.0, 1.0])
        Collection.traverse(self)
        glPopAttrib()

    def apply(self):
        rgba = self.coords()
        glPushAttrib(GL_LIGHTING_BIT)
        glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE, rgba)

    def unapply(self):
        glPopAttrib()


class Line(ArgsBase):
    def __init__(self, *args, **kwargs):
        comp, rest = _split_comp(args)
        if len(rest) < 6 or len(rest) > 8:
            raise TypeError("Line expects ([comp,] x1, y1, z1, x2, y2, z2, stretch=1, r=5)")
        x1, y1, z1, x2, y2, z2 = rest[:6]
        stretch = rest[6] if len(rest) >= 7 else kwargs.get("stretch", 1)
        r = rest[7] if len(rest) == 8 else kwargs.get("r", 5)
        ArgsBase.__init__(self, comp, x1, y1, z1, x2, y2, z2, stretch, r)

    def draw(self):
        x1, y1, z1, x2, y2, z2, stretch, r = self.coords()
        length, angle, axis = self.polar([x2, y2, z2], stretch)
        _push_matrix()
        _translate(x1, y1, z1)
        _rotate(angle, *axis)
        _sync_gl_modelview()
        gluCylinder(self.q, r, r, length, 32, 1)

    def unapply(self):
        _pop_matrix()

HalLine = Line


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

def _draw_grid_lines(s):
    s_int = int(s)
    glBegin(GL_LINES)
    for i in range(-s_int, s_int + 10, 10):
        glVertex3f(-s_int, i, 0)
        glVertex3f(s_int, i, 0)
        glVertex3f(i, -s_int, 0)
        glVertex3f(i, s_int, 0)
    glEnd()

class Grid(ArgsBase):
    """
    Unifies legacy classes:
      - HalGrid([comp,] s=500)
      - HalGridFromNormal([comp,] x, y, z, vx, vy, vz, s=500)
      - HalGridFromNormalAndDirection([comp,] ox, oy, oz, xx, xy, xz, zx, zy, zz, s=500)
    """
    def __init__(self, *args, **kwargs):
        comp, rest = _split_comp(args)
        n = len(rest)

        if n in (0, 1):
            self._mode = "origin"
            s = rest[0] if n == 1 else kwargs.get("s", 500)
            ArgsBase.__init__(self, comp, s)
        elif n in (6, 7):
            self._mode = "normal"
            x, y, z, vx, vy, vz = rest[:6]
            s = rest[6] if n == 7 else kwargs.get("s", 500)
            ArgsBase.__init__(self, comp, x, y, z, vx, vy, vz, s)
        elif n in (9, 10):
            self._mode = "normal_dir"
            ox, oy, oz, xx, xy, xz, zx, zy, zz = rest[:9]
            s = rest[9] if n == 10 else kwargs.get("s", 500)
            ArgsBase.__init__(self, comp, ox, oy, oz, xx, xy, xz, zx, zy, zz, s)
        else:
            raise TypeError(
                "Grid expects 0-1, 6-7 (origin + normal), or "
                "9-10 (origin + X-dir + normal) arguments after optional comp"
            )

    def draw(self):
        if self._mode == "origin":
            (s,) = self.coords()
        elif self._mode == "normal":
            x, y, z, vx, vy, vz, s = self.coords()
            _apply_normal_or_basis((x, y, z), (vx, vy, vz))
        else:
            ox, oy, oz, xx, xy, xz, zx, zy, zz, s = self.coords()
            _apply_normal_or_basis((ox, oy, oz), (zx, zy, zz), (xx, xy, xz))

        _sync_gl_modelview()
        _draw_grid_lines(s)

    def unapply(self):
        if self._mode != "origin":
            _pop_matrix()


HalGrid = Grid
HalGridFromNormal = Grid
HalGridFromNormalAndDirection = Grid


class Plane(ArgsBase):
    """
    Replaces legacy class:
      - HalPlaneFromNormal([comp,] x, y, z, vx, vy, vz, s=500)
    and adds:
      - Plane([comp,] s=500)
      - Plane([comp,] ox, oy, oz, xx, xy, xz, zx, zy, zz, s=500)
    """
    def __init__(self, *args, **kwargs):
        comp, rest = _split_comp(args)
        n = len(rest)

        if n in (0, 1):
            self._mode = "origin"
            s = rest[0] if n == 1 else kwargs.get("s", 500)
            ArgsBase.__init__(self, comp, s)
        elif n in (6, 7):
            self._mode = "normal"
            x, y, z, vx, vy, vz = rest[:6]
            s = rest[6] if n == 7 else kwargs.get("s", 500)
            ArgsBase.__init__(self, comp, x, y, z, vx, vy, vz, s)
        elif n in (9, 10):
            self._mode = "normal_dir"
            ox, oy, oz, xx, xy, xz, zx, zy, zz = rest[:9]
            s = rest[9] if n == 10 else kwargs.get("s", 500)
            ArgsBase.__init__(self, comp, ox, oy, oz, xx, xy, xz, zx, zy, zz, s)
        else:
            raise TypeError("Plane expects 0-1, 6-7, or 9-10 arguments after optional comp")

    def draw(self):
        if self._mode == "origin":
            (s,) = self.coords()
            n = (0, 0, 1)
        elif self._mode == "normal":
            x, y, z, vx, vy, vz, s = self.coords()
            n = (vx, vy, vz)
            _apply_normal_or_basis((x, y, z), n)
        else:
            ox, oy, oz, xx, xy, xz, zx, zy, zz, s = self.coords()
            n = (zx, zy, zz)
            _apply_normal_or_basis((ox, oy, oz), n, (xx, xy, xz))

        _sync_gl_modelview()
        glPushAttrib(GL_ENABLE_BIT)
        glDisable(GL_CULL_FACE)
        glBegin(GL_QUADS)
        glNormal3f(*n)
        glVertex3f(s, s, 0)
        glVertex3f(-s, s, 0)
        glVertex3f(-s, -s, 0)
        glVertex3f(s, -s, 0)
        glEnd()
        glPopAttrib()

    def unapply(self):
        if self._mode != "origin":
            _pop_matrix()


HalPlaneFromNormal = Plane


class Coords(ArgsBase):
    """
    Replaces legacy class:
      - HalCoordsFromNormalAndDirection ([comp,] ox, oy, oz, xx, xy, xz, zx, zy, zz, stretch=1, r=5)
    and adds:
      - Coords([comp,] stretch=1, r=5)
      - Coords([comp,] ox, oy, oz, zx, zy, zz, stretch=1, r=5)
    """
    def __init__(self, *args, **kwargs):
        comp, rest = _split_comp(args)
        n = len(rest)

        if n <= 2:
            self._mode = "origin"
            stretch = rest[0] if n >= 1 else kwargs.get("stretch", 1)
            r = rest[1] if n == 2 else kwargs.get("r", 5)
            ArgsBase.__init__(self, comp, stretch, r)
        elif n in (6, 7, 8):
            self._mode = "normal"
            ox, oy, oz, zx, zy, zz = rest[:6]
            stretch = rest[6] if n >= 7 else kwargs.get("stretch", 1)
            r = rest[7] if n == 8 else kwargs.get("r", 5)
            ArgsBase.__init__(self, comp, ox, oy, oz, zx, zy, zz, stretch, r)
        elif n in (9, 10, 11):
            self._mode = "normal_dir"
            ox, oy, oz, xx, xy, xz, zx, zy, zz = rest[:9]
            stretch = rest[9] if n >= 10 else kwargs.get("stretch", 1)
            r = rest[10] if n == 11 else kwargs.get("r", 5)
            ArgsBase.__init__(self, comp, ox, oy, oz, xx, xy, xz, zx, zy, zz, stretch, r)
        else:
            raise TypeError("Coords expects 0-2, 6-8, or 9-11 arguments after optional comp")

    def draw_vector(self, r, stretch, color):
        _sync_gl_modelview()
        glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE, color)
        gluCylinder(self.q, r, r, 50 * stretch, 32, 1)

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

        glPushAttrib(GL_LIGHTING_BIT)
        self.draw_vector(r, stretch, [0, 0, 1, 1])
        _rotate(90, 0, 1, 0)
        self.draw_vector(r, stretch, [1, 0, 0, 1])
        _rotate(-90, 1, 0, 0)
        self.draw_vector(r, stretch, [0, 1, 0, 1])
        glPopAttrib()

    def unapply(self):
        _pop_matrix()


HalCoordsFromNormalAndDirection = Coords


class _CylinderAxis(ArgsBase):
    """Shared base class for axis-aligned capped cylinders (X, Y, or Z)."""
    _axis_rotation = None  # (angle_deg, x, y, z) or None for Z-axis

    def draw(self):
        p1, r1, p2, r2 = self.coords()
        if p1 > p2:
            p1, p2 = p2, p1
            r1, r2 = r2, r1

        _push_matrix()
        if self._axis_rotation is not None:
            _rotate(*self._axis_rotation)
        _translate(0, 0, p1)
        _sync_gl_modelview()
        gluCylinder(self.q, r1, r2, p2 - p1, 32, 1)

        # Bottom cap
        _rotate(180, 1, 0, 0)
        _sync_gl_modelview()
        gluDisk(self.q, 0, r1, 32, 1)
        _rotate(180, 1, 0, 0)

        # Top cap
        _push_matrix()
        _translate(0, 0, p2 - p1)
        _sync_gl_modelview()
        gluDisk(self.q, 0, r2, 32, 1)
        _pop_matrix()
        _pop_matrix()

    def volume(self):
        p1, r1, p2, r2 = self.coords()
        return (pi / 3.0) * abs(p1 - p2) * (r1 * r1 + r1 * r2 + r2 * r2)


class CylinderX(_CylinderAxis):
    _axis_rotation = (90, 0, 1, 0)


class CylinderY(_CylinderAxis):
    _axis_rotation = (-90, 1, 0, 0)


class CylinderZ(_CylinderAxis):
    _axis_rotation = None


# give center and radius
class Sphere(ArgsBase):
    def draw(self):
        x, y, z, r = self.coords()
        _push_matrix()
        _translate(x, y, z)
        _sync_gl_modelview()
        gluSphere(self.q, r, 32, 16)
        _pop_matrix()

    def volume(self):
        x, y, z, r = self.coords()
        vol = 1.3333333*3.1415927*r*r*r
        return vol


# triangular plate in XY plane
# specify the corners Z values for each side
class TriangleXY(ArgsBase):
    def draw(self):
        _sync_gl_modelview()
        x1, y1, x2, y2, x3, y3, z1, z2 = self.coords()
        x12 = x1-x2
        y12 = y1-y2
        x13 = x1-x3
        y13 = y1-y3
        cross = x12*y13 - x13*y12
        if cross < 0:
            tmp = x2
            x2 = x3
            x3 = tmp
            tmp = y2
            y2 = y3
            y3 = tmp
        if z1 > z2:
            tmp = z1
            z1 = z2
            z2 = tmp
        x12 = x1-x2
        y12 = y1-y2
        x23 = x2-x3
        y23 = y2-y3
        x31 = x3-x1
        y31 = y3-y1
        glBegin(GL_QUADS)
        # side 1-2
        h = hypot(x12,y12)
        glNormal3f(-y12/h,x12/h,0)
        glVertex3f(x1, y1, z1)
        glVertex3f(x2, y2, z1)
        glVertex3f(x2, y2, z2)
        glVertex3f(x1, y1, z2)
        # side 2-3
        h = hypot(x23,y23)
        glNormal3f(-y23/h,x23/h,0)
        glVertex3f(x2, y2, z1)
        glVertex3f(x3, y3, z1)
        glVertex3f(x3, y3, z2)
        glVertex3f(x2, y2, z2)
        # side 3-1
        h = hypot(x31,y31)
        glNormal3f(-y31/h,x31/h,0)
        glVertex3f(x3, y3, z1)
        glVertex3f(x1, y1, z1)
        glVertex3f(x1, y1, z2)
        glVertex3f(x3, y3, z2)
        glEnd()
        glBegin(GL_TRIANGLES)
        # upper face
        glNormal3f(0,0,1)
        glVertex3f(x1, y1, z2)
        glVertex3f(x2, y2, z2)
        glVertex3f(x3, y3, z2)
        # lower face
        glNormal3f(0,0,-1)
        glVertex3f(x1, y1, z1)
        glVertex3f(x3, y3, z1)
        glVertex3f(x2, y2, z1)
        glEnd()

    def volume(self):
        x1, y1, x2, y2, x3, y3, z1, z2 = self.coords()
        # compute pts 2 and 3 relative to 1 (puts pt1 at origin)
        x2 = x2-x1
        x3 = x3-x1
        y2 = y2-y1
        y3 = y3-y1
        # compute area of triangle
        area = 0.5*abs(x2*y3 - x3*y2)
        thk = abs(z1-z2)
        vol = area*thk
        return vol

# triangular plate in XZ plane
class TriangleXZ(TriangleXY):
    def coords(self):
        x1, z1, x2, z2, x3, z3, y1, y2 = TriangleXY.coords(self)
        return x1, z1, x2, z2, x3, z3, -y1, -y2
    
    def draw(self):
        _push_matrix()
        _rotate(90,1,0,0)
        # create the triangle in XY plane
        TriangleXY.draw(self)
        # bottom cap
        _pop_matrix()

    def volume(self):
        vol = TriangleXY.volume(self)
        return vol

# triangular plate in YZ plane
class TriangleYZ(TriangleXY):
    def coords(self):
        y1, z1, y2, z2, y3, z3, x1, x2 = TriangleXY.coords(self)
        return z1, y1, z2, y2, z3, y3, -x1, -x2
    
    def draw(self):
        _push_matrix()
        _rotate(90,0,-1,0)
        # create the triangle in XY plane
        TriangleXY.draw(self)
        # bottom cap
        _pop_matrix()

    def volume(self):
        vol = TriangleXY.volume(self)
        return vol


class ArcX(ArgsBase):
    def draw(self):
        _sync_gl_modelview()
        x1, x2, r1, r2, a1, a2, steps = self.coords()
        if x1 > x2:
            tmp = x1
            x1 = x2
            x2 = tmp
        if r1 > r2:
            tmp = r1
            r1 = r2
            r2 = tmp
        while a1 > a2:
            a2 = a2 + 360
        astep = ((a2-a1)/steps)*(pi/180)
        a1rads = a1 * (pi/180)
        # positive X end face
        glBegin(GL_QUAD_STRIP)
        glNormal3f(1,0,0)
        n = 0
        while n <= steps:
            angle = a1rads+n*astep
            s = sin(angle)
            c = cos(angle)
            glVertex3f(x2, r1*s, r1*c)
            glVertex3f(x2, r2*s, r2*c)
            n = n + 1

        glEnd()
        # negative X end face
        glBegin(GL_QUAD_STRIP)
        glNormal3f(-1,0,0)
        n = 0
        while n <= steps:
            angle = a1rads+n*astep
            s = sin(angle)
            c = cos(angle)
            glVertex3f(x1, r1*s, r1*c)
            glVertex3f(x1, r2*s, r2*c)
            n = n + 1
        glEnd()
        # inner diameter
        glBegin(GL_QUAD_STRIP)
        n = 0
        while n <= steps:
            angle = a1rads+n*astep
            s = sin(angle)
            c = cos(angle)
            glNormal3f(0,-s, -c)
            glVertex3f(x1, r1*s, r1*c)
            glVertex3f(x2, r1*s, r1*c)
            n = n + 1
        glEnd()
        # outer diameter
        glBegin(GL_QUAD_STRIP)
        n = 0
        while n <= steps:
            angle = a1rads+n*astep
            s = sin(angle)
            c = cos(angle)
            glNormal3f(0, s, c)
            glVertex3f(x1, r2*s, r2*c)
            glVertex3f(x2, r2*s, r2*c)
            n = n + 1
        glEnd()
        # end plates
        glBegin(GL_QUADS)
        # first end plate
        angle = a1 * (pi/180)
        s = sin(angle)
        c = cos(angle)
        glNormal3f(0, -c, s)
        glVertex3f(x1, r2*s, r2*c)
        glVertex3f(x2, r2*s, r2*c)
        glVertex3f(x2, r1*s, r1*c)
        glVertex3f(x1, r1*s, r1*c)
        # other end
        angle = a2 * (pi/180)        
        s = sin(angle)
        c = cos(angle)
        glNormal3f(0, c, -s)
        glVertex3f(x1, r2*s, r2*c)
        glVertex3f(x2, r2*s, r2*c)
        glVertex3f(x2, r1*s, r1*c)
        glVertex3f(x1, r1*s, r1*c)
        glEnd()

    def volume(self):
        x1, x2, r1, r2, a1, a2, steps = self.coords()
        if x1 > x2:
            tmp = x1
            x1 = x2
            x2 = tmp
        if r1 > r2:
            tmp = r1
            r1 = r2
            r2 = tmp
        while a1 > a2:
            a2 = a2 + 360
        height = x2 - x1
        angle = a2 - a1
        area = (angle/360.0)*pi*(r2*r2-r1*r1)
        vol = area * height
        return vol
        



# six coordinate version - specify each side of the box
class Box(ArgsBase):
    def draw(self):
        _sync_gl_modelview()
        x1, y1, z1, x2, y2, z2 = self.coords()
        if x1 > x2:
            tmp = x1
            x1 = x2
            x2 = tmp
        if y1 > y2:
            tmp = y1
            y1 = y2
            y2 = tmp
        if z1 > z2:
            tmp = z1
            z1 = z2
            z2 = tmp

        glBegin(GL_QUADS)
        # bottom face
        glNormal3f(0,0,-1)
        glVertex3f(x2, y1, z1)
        glVertex3f(x1, y1, z1)
        glVertex3f(x1, y2, z1)
        glVertex3f(x2, y2, z1)
        # positive X face
        glNormal3f(1,0,0)
        glVertex3f(x2, y1, z1)
        glVertex3f(x2, y2, z1)
        glVertex3f(x2, y2, z2)
        glVertex3f(x2, y1, z2)
        # positive Y face
        glNormal3f(0,1,0)
        glVertex3f(x1, y2, z1)
        glVertex3f(x1, y2, z2)
        glVertex3f(x2, y2, z2)
        glVertex3f(x2, y2, z1)
        # negative Y face
        glNormal3f(0,-1,0)
        glVertex3f(x2, y1, z2)
        glVertex3f(x1, y1, z2)
        glVertex3f(x1, y1, z1)
        glVertex3f(x2, y1, z1)
        # negative X face
        glNormal3f(-1,0,0)
        glVertex3f(x1, y1, z1)
        glVertex3f(x1, y1, z2)
        glVertex3f(x1, y2, z2)
        glVertex3f(x1, y2, z1)
        # top face
        glNormal3f(0,0,1)
        glVertex3f(x1, y2, z2)
        glVertex3f(x1, y1, z2)
        glVertex3f(x2, y1, z2)
        glVertex3f(x2, y2, z2)
        glEnd()

    def volume(self):
        x1, y1, z1, x2, y2, z2 = self.coords()
        vol = abs((x1-x2)*(y1-y2)*(z1-z2))
        return vol


# specify the width in X and Y, and the height in Z
# the box is centered on the origin
class BoxCentered(Box):
    def __init__(self, *args):
        comp, rest = _split_comp(args)
        if len(rest) == 0:
            ArgsBase.__init__(self, comp)
        elif len(rest) == 3:
            ArgsBase.__init__(self, comp, *rest)
        else:
            raise TypeError("BoxCentered expects ([prefix,] xw, yw, zw)")

    def coords(self):
        xw, yw, zw = ArgsBase.coords(self)
        return [-xw / 2.0, -yw / 2.0, -zw / 2.0, xw / 2.0, yw / 2.0, zw / 2.0]


# specify the width in X and Y, and the height in Z
# the box is centered in X and Y, and runs from Z=0 up
# (or down) to the specified Z value
class BoxCenteredXY(Box):
    def __init__(self, *args):
        comp, rest = _split_comp(args)
        if len(rest) == 0:
            ArgsBase.__init__(self, comp)
        elif len(rest) == 3:
            ArgsBase.__init__(self, comp, *rest)
        else:
            raise TypeError("BoxCenteredXY expects ([prefix,] xw, yw, zw)")

    def coords(self):
        xw, yw, zw = ArgsBase.coords(self)
        return [-xw / 2.0, -yw / 2.0, 0, xw / 2.0, yw / 2.0, zw]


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

class _MeshBase:
    """Shared base for reloadable STL and OBJ mesh loaders."""
    def __init__(self, filename=None, data=None):
        self._filename_tmpl = None
        if isinstance(filename, str) and ("{" in filename or "}" in filename):
            prefix_cache = _capture_caller_prefixes()
            self._filename_tmpl = _compile_hud_template(filename, prefix_cache)
            filename = self._resolve_dynamic_filename()

        self._filename = filename
        self._data = data
        self._source_stamp = None
        self.list = None
        self._stale_list = None
        self._reset_storage()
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
                self._reset_storage()
                if self.list is not None:
                    self._stale_list = self.list
                    self.list = None

    def _reset_storage(self):
        pass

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

        self._load(self._filename, self._data)
        self._source_stamp = new_stamp
        if self.list is not None:
            self._stale_list = self.list
            self.list = None
        return True

    def draw(self):
        self.sync_dynamic()
        _sync_gl_modelview()
        if self._stale_list is not None:
            glDeleteLists(self._stale_list, 1)
            self._stale_list = None
        if self._filename is None and self._data is None:
            return
        if self.list is None:
            # OpenGL isn't ready yet in __init__ so the display list
            # is created during the first draw
            new_list = glGenLists(1)
            glNewList(new_list, GL_COMPILE)
            try:
                self._emit_gl()
            finally:
                glEndList()
            self.list = new_list
            self._reset_storage()
        glCallList(self.list)


class STL(_MeshBase):
    """Loads both ASCII and Binary STL files or data buffers."""
    def _reset_storage(self):
        self.d = []

    def _load(self, filename=None, data=None):
        raw_bytes = None
        if data is None and filename is not None:
            with open(filename, "rb") as f:
                raw_bytes = f.read()
        elif isinstance(data, bytes):
            raw_bytes = data

        if raw_bytes is not None:
            # Binary STL: 80-byte header + uint32 triangle count + 50 bytes per triangle
            if len(raw_bytes) >= 84:
                tri_count = struct.unpack("<I", raw_bytes[80:84])[0]
                if 84 + tri_count * 50 == len(raw_bytes):
                    d = []
                    offset = 84
                    for _ in range(tri_count):
                        vals = struct.unpack("<12fH", raw_bytes[offset:offset + 50])
                        offset += 50
                        n = [vals[0], vals[1], vals[2]]
                        t = [
                            [vals[3], vals[4], vals[5]],
                            [vals[6], vals[7], vals[8]],
                            [vals[9], vals[10], vals[11]],
                        ]
                        if n == [0.0, 0.0, 0.0]:
                            n = _compute_tri_normal(t)
                        d.append((n, t))
                    self.d = d
                    return
            lines = raw_bytes.decode("utf-8", errors="replace").splitlines()
        else:
            lines = self._read_lines(filename, data)

        t = []
        n = [0, 0, 0]
        d = []
        for line in lines:
            sline = line.lstrip()
            if sline.startswith("facet normal"):
                line = sline.split()
                x, y, z = list(map(float, line[-3:]))
                n = [x, y, z]
            elif sline.startswith("vertex"):
                line = line.split()
                x, y, z = list(map(float, line[-3:]))
                t.append([x, y, z])
                if len(t) == 3:
                    if n == [0, 0, 0]:
                        n = _compute_tri_normal(t)
                    d.append((n, t))
                    t = []
                    n = [0, 0, 0]
        self.d = d

    def _emit_gl(self):
        glBegin(GL_TRIANGLES)
        for n, t in self.d:
            glNormal3f(*n)
            glVertex3f(*t[0])
            glVertex3f(*t[1])
            glVertex3f(*t[2])
        glEnd()


class OBJ(_MeshBase):
    """Loads Wavefront OBJ files or data buffers (triangles, quads, and convex polygons)."""
    def _reset_storage(self):
        self.v = []
        self.vn = []
        self.f = []

    def _load(self, filename=None, data=None):
        lines = self._read_lines(filename, data)
        self.v = v = []
        self.vn = vn = []
        self.f = f = []
        for line in lines:
            if line.startswith("#"):
                continue
            if line.startswith("vn"):
                vn.append([float(w) for w in line.split()[1:]])
            elif line.startswith("v "):
                v.append([float(w) for w in line.split()[1:4]])
            elif line.startswith("f "):
                verts = self.parse_face(line)
                # Fan-triangulate triangles, quads, and n-gon faces
                for k in range(1, len(verts) - 1):
                    f.append([verts[0], verts[k], verts[k + 1]])

    def parse_int(self, i):
        if i == '':
            return None
        return int(i)

    def parse_slash(self, word):
        return [self.parse_int(i) for i in word.split("/")]

    def parse_face(self, line):
        return [self.parse_slash(w) for w in line.split()[1:]]

    def _emit_gl(self):
        glPushAttrib(GL_ENABLE_BIT)
        glDisable(GL_CULL_FACE)
        glBegin(GL_TRIANGLES)
        for face in self.f:
            v0, v1, v2 = self.v[face[0][0] - 1], self.v[face[1][0] - 1], self.v[face[2][0] - 1]
            face_n = _compute_tri_normal((v0, v1, v2))
            for vert in face:
                v = vert[0]
                n = vert[2] if len(vert) >= 3 else None
                if n:
                    glNormal3f(*self.vn[n - 1])
                else:
                    glNormal3f(*face_n)
                glVertex3f(*self.v[v - 1])
        glEnd()
        glPopAttrib()


AsciiSTL = STL
AsciiOBJ = OBJ


# capture current transformation matrix
# note that this transforms from the current coordinate system
# to the viewport system, NOT to the world system
class Capture(object):
    def __init__(self):
        self.t = _mat4_to_rows(_IDENTITY_4X4)

    def capture(self):
        self.t = _mat4_to_rows(_current_matrix())

    def world_pos(self, world=None):
        if world is not None:
            m = matmul(self.t, invert(world.t))
            return [m[3][0], m[3][1], m[3][2]]
        return [self.t[3][0], self.t[3][1], self.t[3][2]]

    def volume(self):
        return 0.0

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
class Hud(object):
        def __init__(self, showme=1):
            self.app = []
            self.strs = []
            self.messages = []
            self.fontbase = []
            self.hud_lines = []
            self.show_tags = []
            self.hide_alls = []
            self.hud_rgba_r = 0
            self.hud_rgba_g = 0.2
            self.hud_rgba_b = 0
            self.hud_rgba_a = 0.5
            self.hud_text_rgb_r = 1
            self.hud_text_rgb_g = 0.8
            self.hud_text_rgb_b = 0.4
            self.hide_hud = showme == 0

        # legacy function, unconditionally hides the overlay
        def hide(self):
            self.hide_hud = True

        # legacy function, no longer supported, use add_txt() with a tag instead
        def clear(self):
            print("vismach.py, clear() deprecated, use add_txt() with a tag instead ")

        # legacy vismach models used this
        def show(self, string):
            self.hide_hud = False
            self.add_txt(string)

        # displays a string (supports '{prefix.attr}' expressions), optionally a tag or list of tags can be assigned
        def add_txt(self, string, tag=None):
            prefix_cache = _capture_caller_prefixes()
            self.hud_lines += [[_compile_hud_template(string, prefix_cache), None, tag]]

        # displays a formatted pin or expression value (can be embedded in a string)
        def add_pin(self, string, pin=None, tag=None):
            prefix_cache = _capture_caller_prefixes()
            pin_fn = _compile_hud_val(pin, prefix_cache) if pin is not None else None
            self.hud_lines += [[str(string), pin_fn, tag]]

        # shows all lines with the specified tag if the pin/expression value = val
        def show_tag_if_same(self, tag, pin, val=True):
            prefix_cache = _capture_caller_prefixes()
            self.show_tags += [[tag, _compile_hud_val(pin, prefix_cache), val]]

        # shows all lines with a tag equal to the pin/expression value + offset
        def show_tags_in_pin(self, pin, offs=0):
            prefix_cache = _capture_caller_prefixes()
            self.show_tags += [[_compile_hud_val(pin, prefix_cache), None, offs]]

        # hides the complete hud if the pin/expression value is equal to val
        def hide_all(self, pin, val=True):
            prefix_cache = _capture_caller_prefixes()
            self.hide_alls += [[_compile_hud_val(pin, prefix_cache), val]]

        # changes the hud color and transparency
        def set_hud_rgba(self, r, g, b, a):
            self.hud_rgba_r = r
            self.hud_rgba_g = g
            self.hud_rgba_b = b
            self.hud_rgba_a = a

        # changes the hud text color
        def set_hud_text_rgb(self, r, g, b):
            self.hud_text_rgb_r = r
            self.hud_text_rgb_g = g
            self.hud_text_rgb_b = b

        # update the lines in the hud using the lists created above
        def draw(self):
            messages = []
            show_list = [None]
            # check if hud should be hidden
            hide_hud_requested = False
            for a in self.hide_alls:
                cur_val = a[0]() if callable(a[0]) else hal.get_value(a[0])
                if cur_val == a[1]:
                    hide_hud_requested = True
            if not self.hide_hud and not hide_hud_requested:
                # create list of all line tags to be shown
                for b in self.show_tags:
                    tag = None
                    if b[1] == None: # _show_tags_in_pin
                        raw_val = b[0]() if callable(b[0]) else hal.get_value(b[0])
                        tag = int(raw_val + b[2])
                    else: # _show_tag_if_same
                        cur_val = b[1]() if callable(b[1]) else hal.get_value(b[1])
                        if cur_val == b[2]:
                            tag = b[0]
                    if not isinstance(tag, list):
                        tag = [tag]
                    if tag is not None:
                        show_list = show_list + tag
                # build the
                for c in self.hud_lines:
                    if not isinstance(c[2], list):
                        c[2] = [c[2]]
                    if any(item in c[2] for item in show_list):
                        if c[1] == None: # _txt
                            messages += [c[0]() if callable(c[0]) else c[0]]
                        else: # _pin
                            val = c[1]() if callable(c[1]) else hal.get_value(c[1])
                            messages += [c[0].format(val)]
                drawtext = self.strs + messages

                # draw head-up-display
                # see axis.py for more font/color configurability
                if len(drawtext) == 0:
                    return

                glMatrixMode(GL_PROJECTION)
                glPushMatrix()
                glLoadIdentity()

                if not self.fontbase:
                        self.fontbase = int(self.app.loadbitmapfont("9x15"))
                char_width, char_height = 9, 15
                xmargin, ymargin = 5, 5
                ypos = float(self.app.winfo_height())

                glOrtho(0.0, self.app.winfo_width(), 0.0, ypos, -1.0, 1.0)
                glMatrixMode(GL_MODELVIEW)
                glPushMatrix()
                glLoadIdentity()

                # draw the text box
                maxlen = max([len(p) for p in drawtext])
                box_width = maxlen * char_width
                glDepthFunc(GL_ALWAYS)
                glDepthMask(GL_FALSE)
                glDisable(GL_LIGHTING)
                glEnable(GL_BLEND)
                glEnable(GL_NORMALIZE)
                glBlendFunc(GL_ONE, GL_CONSTANT_ALPHA)
                # sets the color of the hud overlay
                glColor3f(self.hud_rgba_r, self.hud_rgba_g, self.hud_rgba_b)
                # rgba, sets the transparency of the overlay using the 'a' value
                glBlendColor(0,0,0,self.hud_rgba_a)
                glBegin(GL_QUADS)
                glVertex3f(0, ypos, 1) #upper left
                glVertex3f(0, ypos - 2*ymargin - char_height*len(drawtext), 1) #lower left
                glVertex3f(box_width+2*xmargin, ypos - 2*ymargin - char_height*len(drawtext), 1) #lower right
                glVertex3f(box_width+2*xmargin,  ypos , 1) #upper right
                glEnd()
                glDisable(GL_BLEND)
                glEnable(GL_LIGHTING)

                # fill the box with text
                maxlen = 0
                ypos -= char_height+ymargin
                i = 0
                glDisable(GL_LIGHTING)
                # sets the color of the text in the hud
                glColor3f(self.hud_text_rgb_r, self.hud_text_rgb_g, self.hud_text_rgb_b)
                for string in drawtext:
                        maxlen = max(maxlen, len(string))
                        glRasterPos2i(xmargin, int(ypos))
                        for char in string:
                                glCallList(self.fontbase + ord(char))
                        ypos -= char_height
                        i = i + 1
                glDepthFunc(GL_LESS)
                glDepthMask(GL_TRUE)
                glEnable(GL_LIGHTING)

                glPopMatrix()
                glMatrixMode(GL_PROJECTION)
                glPopMatrix()
                glMatrixMode(GL_MODELVIEW)


class O(rs274.OpenGLTk.Opengl):
    def __init__(self, *args, **kw):
        rs274.OpenGLTk.Opengl.__init__(self, *args, **kw)
        self.r_back = self.g_back = self.b_back = 0
        self.plotdata = []
        self.plotlen = 16000
        #does not show HUD by default
        self.hud = Hud()

    def basic_lighting(self):
        self.activate()
        glLightfv(GL_LIGHT0, GL_POSITION, (1, -1, .5, 0))
        glLightfv(GL_LIGHT0, GL_AMBIENT, (.2,.2,.2,0))
        glLightfv(GL_LIGHT0, GL_DIFFUSE, (.6,.6,.4,0))
        glLightfv(GL_LIGHT0+1, GL_POSITION, (-1, -1, .5, 0))
        glLightfv(GL_LIGHT0+1, GL_AMBIENT, (.0,.0,.0,0))
        glLightfv(GL_LIGHT0+1, GL_DIFFUSE, (.0,.0,.4,0))
        glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE, (1,1,1,0))
        glMaterialfv(GL_FRONT_AND_BACK, GL_EMISSION, (0.0, 0.0, 0.0, 1.0))
        glDisable(GL_CULL_FACE)
        glEnable(GL_LIGHTING)
        glEnable(GL_LIGHT0)
        glEnable(GL_LIGHT0+1)
        glDepthFunc(GL_LESS)
        glEnable(GL_DEPTH_TEST)
        glMatrixMode(GL_MODELVIEW)
        glLoadIdentity()

    def redraw(self, *args):
        global _stats_fresh, _render_pass, _has_transparent
        if self.winfo_width() == 1: return
        poll_all_stats()
        cam_mv = glGetFloatv(GL_MODELVIEW_MATRIX)
        _load_matrix([float(v) for row in cam_mv for v in row])

        # Pass 1: Opaque geometry (also updates all Capture() transforms)
        _render_pass = "opaque"
        _has_transparent = False
        glDepthMask(GL_TRUE)
        glDisable(GL_BLEND)
        self.model.traverse()

        # Pass 2: Translucent geometry (only if any alpha < 1.0 was seen)
        if _has_transparent:
            _render_pass = "transparent"
            glEnable(GL_BLEND)
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA)
            glDepthMask(GL_FALSE)
            glEnable(GL_CULL_FACE)
            glCullFace(GL_BACK)
            self.model.traverse()
            glDisable(GL_CULL_FACE)
            glDepthMask(GL_TRUE)
            glDisable(GL_BLEND)

        _render_pass = "opaque"
        _stats_fresh = False
        # current coords: world
        # the matrices tool2view, work2view, and world2view
        # transform from tool/work/world coords to viewport coords
        # if we want to draw in tool coords, we need to do
        # "tool -> view -> world" (since the current frame is world)
        # and if we want to draw in work coords, we need
        # "work -> view -> world".  For both, we need to invert
        # the world2view matrix to do the second step
        view2world = invert(self.world2view.t)
        # likewise, for backplot, we want to transform the tooltip
        # position from tool coords (where it is [0,0,0]) to work
        # coords, so we need tool -> view -> work
        # so lets also invert the work2view matrix
        view2work = invert(self.work2view.t)

        # since backplot lines only need vertices, not orientation,
        # and the tooltip is at the origin, getting the tool coords
        # is easy
        tx, ty, tz = self.tool2view.t[3][:3]
        # now we have to transform them to the work frame
        wx = tx*view2work[0][0]+ty*view2work[1][0]+tz*view2work[2][0]+view2work[3][0]
        wy = tx*view2work[0][1]+ty*view2work[1][1]+tz*view2work[2][1]+view2work[3][1]
        wz = tx*view2work[0][2]+ty*view2work[1][2]+tz*view2work[2][2]+view2work[3][2]
        # wx, wy, wz are the values to use for backplot
        # so we save them in a buffer
        if len(self.plotdata) == self.plotlen:
            del self.plotdata[:self.plotlen // 10]
        point = [ wx, wy, wz ]
        if not self.plotdata or point != self.plotdata[-1]:
            self.plotdata.append(point)

        # we can also draw in the work coord system
        _push_matrix()
        # "work -> view -> world"
        _mult_matrix(_rows_to_mat4(view2world))
        _mult_matrix(_rows_to_mat4(self.work2view.t))
        _sync_gl_modelview()

        #draw head up display
        if(hasattr(self.hud, "draw")):
                self.hud.draw()

        # draw backplot
        glDisable(GL_LIGHTING)
        glLineWidth(2)
        glColor3f(1.0,0.5,0.5)

        glBegin(GL_LINE_STRIP)
        for p in self.plotdata:
            glVertex3f(*p)
        glEnd()

        glEnable(GL_LIGHTING)
        glColor3f(1,1,1)
        glLineWidth(1)
        glDisable(GL_BLEND)
        glDepthFunc(GL_LESS)

        # back to world again
        _pop_matrix()

    def plotclear(self):
        del self.plotdata[:self.plotlen]


old_plotclear = False

def main(model, tool, work, size=10, hud=0, rotation_vectors=None, lat=0, lon=0, function=None):
    _check_stats_ready()
    app = tkinter.Tk()
    import nf
    hidpi = nf.init_hidpi(app)

    # Togl's default 400x400 is in device pixels; scale it for HiDPI.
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

    def update():
        global old_plotclear, _stats_fresh
        try:
            _stats_fresh = False
            poll_all_stats()
            if function:
                function()
            t.tkRedraw()
            new_plotclear = vcomp["plotclear"]
            if new_plotclear and not old_plotclear:
                t.plotclear()
            old_plotclear = new_plotclear
        except Exception as exc:
            sys.stderr.write("Vismach update warning: %s\n" % exc)
        finally:
            if t.winfo_exists():
                t.after(100, update)

    update()

    def quit(*args):
        raise SystemExit

    signal.signal(signal.SIGTERM, quit)
    signal.signal(signal.SIGINT, quit)

    app.mainloop()
