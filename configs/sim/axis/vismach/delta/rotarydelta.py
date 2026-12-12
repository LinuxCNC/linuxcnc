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
import rotarydeltakins
import sys

# allow overriding variables here, using the command line, like:
# loadusr rotarydelta SOMENAME=123
for setting in sys.argv[1:]: exec(setting)

c = hal.component("rotarydelta")
c.newpin("joint0", hal.Type.REAL, hal.Dir.IN)
c.newpin("joint1", hal.Type.REAL, hal.Dir.IN)
c.newpin("joint2", hal.Type.REAL, hal.Dir.IN)
c.newpin("pfr", hal.Type.REAL, hal.Dir.IN)
c.newpin("tl", hal.Type.REAL, hal.Dir.IN)
c.newpin("sl", hal.Type.REAL, hal.Dir.IN)
c.newpin("fr", hal.Type.REAL, hal.Dir.IN)
c['pfr'], c['tl'], c['sl'], c['fr'] = rotarydeltakins.get_geometry()
c.ready()

class DeltaTranslate(Translate):
    """Computes forward rotary delta kinematics and feeds Translate."""
    def __init__(self, parts, comp):
        self.comp = comp
        self.parts = parts
        self.x = self.y = self.z = 0.0

    def coords(self):
        rotarydeltakins.set_geometry(
            self.comp["pfr"], self.comp["tl"], self.comp["sl"], self.comp["fr"]
        )
        f = rotarydeltakins.forward(
            self.comp["joint0"], self.comp["joint1"], self.comp["joint2"]
        )
        if f is not None:
            self.x, self.y, self.z = f[0], f[1], f[2]
        return [1, self.x, self.y, self.z]


def build_hex_prism_z(z0, z1, apothem=1.0):
    """Builds a regular hexagonal prism along Z from 6 TriangleXY wedges."""
    r = apothem / cos(pi / 6.0)
    wedges = []
    for i in range(6):
        a1 = (2.0 * pi / 6.0) * i
        a2 = (2.0 * pi / 6.0) * (i + 1)
        wedges.append(
            TriangleXY(
                0.0, 0.0,
                r * cos(a1), r * sin(a1),
                r * cos(a2), r * sin(a2),
                z0, z1,
            )
        )
    return Collection(wedges)


def build_joint(angle, joint, arm_left, arm_right):
    """Builds a rotary delta shoulder pivot, upper arm, and elbow Capture anchors."""
    return Rotate([
        Translate([
            CylinderY(-1, 1, 6, 1),
            Rotate([
                CylinderX(c, 0, 0.5, "tl", 0.5),
                Translate([
                    Translate([arm_left], c, 0, "fr", 0, 0.2),
                    Translate([arm_right], c, 0, "fr", 0, -0.2),
                ], c, "tl", 1, 0, 0),
            ], c, joint, 1, 0, 1, 0),
        ], c, "pfr", 1, 0, 0),
    ], angle, 0, 0, 1)


def build_strut_pair(plat_left, plat_right, arm_left, arm_right, world_cap):
    """Connects two effector platform anchors to two upper-arm elbow anchors."""
    return Collection([
        Track([CylinderZ(c, 0, 0.5, "sl", 0.5)], plat_left, arm_left, world_cap),
        Track([CylinderZ(c, 0, 0.5, "sl", 0.5)], plat_right, arm_right, world_cap),
    ])


world = Capture()
tooltip = Capture()

plat0_l, plat0_r = Capture(), Capture()
plat1_l, plat1_r = Capture(), Capture()
plat2_l, plat2_r = Capture(), Capture()

effector_anchors = Collection([
    Rotate([
        Translate([
            Translate([plat0_l], c, 0, "fr", 0, 0.2),
            Translate([plat0_r], c, 0, "fr", 0, -0.2),
        ], c, "fr", 1, 0, 0),
    ], -90, 0, 0, 1),
    Rotate([
        Translate([
            Translate([plat1_l], c, 0, "fr", 0, 0.2),
            Translate([plat1_r], c, 0, "fr", 0, -0.2),
        ], c, "fr", 1, 0, 0),
    ], 30, 0, 0, 1),
    Rotate([
        Translate([
            Translate([plat2_l], c, 0, "fr", 0, 0.2),
            Translate([plat2_r], c, 0, "fr", 0, -0.2),
        ], c, "fr", 1, 0, 0),
    ], 150, 0, 0, 1),
])

# Unit-apothem hex prism scaled dynamically in X and Y by c["fr"] (Z stays 0..0.5)
hex_plate = Scale([
    Translate([build_hex_prism_z(0, 1, 1.0)], 0, 0, 0)
], c, 1, 1, 0.5, "fr")
# Note: Scale multiplies all 3 axes by "fr", so we counter-scale Z via a wrapper or keep Z=0.5/fr:
hex_plate = Translate([
    Scale([build_hex_prism_z(0, 0.5, 1.0)], c, 1, 1, 0, "fr"),
], 0, 0, 0)

tool = DeltaTranslate([
    effector_anchors,
    Translate([
        Color((0.5, 0.5, 0.5, 0), [
            Translate([tooltip], 0, 0, -2),
            # Dynamic XY scaling by "fr" while keeping thickness fixed at 0.5
            Translate([
                Scale([build_hex_prism_z(0, 0.5, 1.0)], c, 1, 1, 0, "fr")
            ], 0, 0, 0),
            CylinderZ(-2, 0, -1.5, 0.25),
            CylinderZ(-1.5, 0.25, 1, 0.25),
        ])
    ], 0, 0, -0.5),
], c)

red = (1, 0.5, 0.5, 0)
green = (0.5, 1, 0.5, 0)
blue = (0.5, 0.5, 1, 0)

arm0_l, arm0_r = Capture(), Capture()
arm1_l, arm1_r = Capture(), Capture()
arm2_l, arm2_r = Capture(), Capture()

joint0 = Color(red, [build_joint(-90, "joint0", arm0_l, arm0_r)])
joint1 = Color(green, [build_joint(30, "joint1", arm1_l, arm1_r)])
joint2 = Color(blue, [build_joint(150, "joint2", arm2_l, arm2_r)])

strut0 = Color(red, [build_strut_pair(plat0_l, plat0_r, arm0_l, arm0_r, world)])
strut1 = Color(green, [build_strut_pair(plat1_l, plat1_r, arm1_l, arm1_r, world)])
strut2 = Color(blue, [build_strut_pair(plat2_l, plat2_r, arm2_l, arm2_r, world)])

work = Capture()

table = Collection([
    CylinderZ(-22, 8, -21, 8),
    Translate([
        CylinderZ(7, c["pfr"] + 3.5, 8, c["pfr"] + 3.5),
        Rotate([Box(1, -c["pfr"] + 3, 1, 5, -c["pfr"] - 2, 8)], 0, 0, 0, 1),
        Rotate([Box(1, -c["pfr"] + 3, 1, 5, -c["pfr"] - 2, 8)], 120, 0, 0, 1),
        Rotate([Box(1, -c["pfr"] + 3, 1, 5, -c["pfr"] - 2, 8)], 240, 0, 0, 1),
    ], 0, 0, -3),
])

model = Collection([table, joint0, joint1, joint2, tool, strut0, strut1, strut2, work, world])
main(model, tooltip, work, 60)
