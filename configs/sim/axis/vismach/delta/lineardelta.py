#!/usr/bin/env python3
#    Copyright 2013 Jeff Epler <jepler@unpythonic.net>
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

from vismach import *
import hal
import lineardeltakins
import sys

EFFECTOR_OFFSET = CARRIAGE_OFFSET = 30
MIN_JOINT = -375
MAX_JOINT = 0

for setting in sys.argv[1:]: exec(setting)

c = hal.component("lineardelta")
c.newpin("joint0", hal.Type.REAL, hal.Dir.IN)
c.newpin("joint1", hal.Type.REAL, hal.Dir.IN)
c.newpin("joint2", hal.Type.REAL, hal.Dir.IN)
c.newpin("joint3", hal.Type.REAL, hal.Dir.IN)
c.newpin("R", hal.Type.REAL, hal.Dir.IN)
c.newpin("L", hal.Type.REAL, hal.Dir.IN)
c['R'], c['L'] = lineardeltakins.get_geometry()
c.ready()

class DeltaTranslate(Translate):
    """Computes forward linear delta kinematics and feeds Translate."""
    def __init__(self, parts, comp):
        self.comp = comp
        self.parts = parts
        self.x = self.y = self.z = 0.0

    def coords(self):
        lineardeltakins.set_geometry(self.comp["R"], self.comp["L"])
        f = lineardeltakins.forward(
            self.comp["joint0"], self.comp["joint1"], self.comp["joint2"]
        )
        if f is not None:
            self.x, self.y, self.z = f[0], f[1], f[2]
        return [1, self.x, self.y, self.z]


def build_triangular_prism_z(z0, z1, h):
    """Builds an equilateral triangular prism along Z using TriangleXY."""
    x0 = 0.0
    x1 = -h * sin(pi / 3.0)
    x2 = h * sin(pi / 3.0)
    y0 = h
    y1 = y2 = -h * cos(pi / 3.0)
    return TriangleXY(x0, y0, x1, y1, x2, y2, z0, z1)


def build_joint(angle, joint, carr_left, carr_right):
    """Builds a vertical rail, sliding carriage, and two strut Capture anchors."""
    oo = 0.4 * CARRIAGE_OFFSET
    return Rotate([
        Translate([
            Translate([
                CylinderZ(MIN_JOINT, 5, MAX_JOINT, 5),
                Translate([
                    Box(-CARRIAGE_OFFSET, -20, -20, 0, 20, 20),
                    Translate([carr_left], -CARRIAGE_OFFSET, oo, 0),
                    Translate([carr_right], -CARRIAGE_OFFSET, -oo, 0),
                ], c, joint, 0, 0, 1),
            ], c, "R", 1, 0, 0),
        ], EFFECTOR_OFFSET + CARRIAGE_OFFSET, 0, 0),
    ], angle, 0, 0, 1)


def build_strut_pair(plat_left, plat_right, carr_left, carr_right, world_cap):
    """Connects two platform anchors to two carriage anchors with capped CylinderZ rods."""
    return Collection([
        Track([CylinderZ(c, 0, 5, "L", 5)], plat_left, carr_left, world_cap),
        Track([CylinderZ(c, 0, 5, "L", 5)], plat_right, carr_right, world_cap),
    ])



world = Capture()
tooltip = Capture()

oo = 0.4 * CARRIAGE_OFFSET
plat0_l, plat0_r = Capture(), Capture()
plat1_l, plat1_r = Capture(), Capture()
plat2_l, plat2_r = Capture(), Capture()

effector_anchors = Collection([
    Rotate([
        Translate([plat0_l], CARRIAGE_OFFSET, oo, 0),
        Translate([plat0_r], CARRIAGE_OFFSET, -oo, 0),
    ], 90, 0, 0, 1),
    Rotate([
        Translate([plat1_l], CARRIAGE_OFFSET, oo, 0),
        Translate([plat1_r], CARRIAGE_OFFSET, -oo, 0),
    ], 210, 0, 0, 1),
    Rotate([
        Translate([plat2_l], CARRIAGE_OFFSET, oo, 0),
        Translate([plat2_r], CARRIAGE_OFFSET, -oo, 0),
    ], 330, 0, 0, 1),
])

tool = DeltaTranslate([
    effector_anchors,
    Translate([
        Color((0.5, 0.5, 0.5, 0), [
            Translate([tooltip], 0, 0, -40),
            Rotate([build_triangular_prism_z(0, 5, EFFECTOR_OFFSET * 2)], 180, 0, 0, 1),
            CylinderZ(-40, 0, -30, 10),
            CylinderZ(-30, 10, 10, 10),
        ])
    ], 0, 0, -5),
], c)

red = (1, 0.5, 0.5, 0)
green = (0.5, 1, 0.5, 0)
blue = (0.5, 0.5, 1, 0)

carr0_l, carr0_r = Capture(), Capture()
carr1_l, carr1_r = Capture(), Capture()
carr2_l, carr2_r = Capture(), Capture()

joint0 = Color(red, [build_joint(90, "joint0", carr0_l, carr0_r)])
joint1 = Color(green, [build_joint(210, "joint1", carr1_l, carr1_r)])
joint2 = Color(blue, [build_joint(330, "joint2", carr2_l, carr2_r)])

strut0 = Color(red, [build_strut_pair(plat0_l, plat0_r, carr0_l, carr0_r, world)])
strut1 = Color(green, [build_strut_pair(plat1_l, plat1_r, carr1_l, carr1_r, world)])
strut2 = Color(blue, [build_strut_pair(plat2_l, plat2_r, carr2_l, carr2_r, world)])

work = Capture()
table = CylinderZ(MIN_JOINT - 5, 300, MIN_JOINT, 300)

model = Collection([table, joint0, joint1, joint2, tool, strut0, strut1, strut2, work, world])
main(model, tooltip, work, 1500)
