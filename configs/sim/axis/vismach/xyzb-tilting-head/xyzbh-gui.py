#!/usr/bin/env python3
# vismach model for xyzbh-kins: a 4 axis mill with a cross table (X, Y),
# a head on a fixed column (Z) and a spindle that tilts about Y (B).
#
# Settings may be given as arguments, for example
#   loadusr -W ./xyzbh-gui.py pivot_len=200 conventional_directions=1
# pivot_len and conventional_directions must agree with the xyzbh-kins pins
# (pivot_len is exported on a pin and connected in xyzbh-gui.hal).

from vismach import *
import hal
import sys

pivot_len = 150     # spindle nose to the B pivot, default of xyzbh-kins
conventional_directions = 0     # xyzbh-kins.conventional-directions

for setting in sys.argv[1:]:
    exec(setting)

b_direction = -1 if conventional_directions else 1


class HalToolCylinder(CylinderZ):
    def __init__(self, comp, *args):
        CylinderZ.__init__(self, *args)
        self.comp = comp

    def coords(self):
        r = 5  # default when the hal pin is not set
        if self.comp.tool_diam > 0:
            r = self.comp.tool_diam / 2
        return -self.comp.tool_length, r, 0, r


c = hal.component("xyzbh-gui")
c.newpin("jx", hal.Type.REAL, hal.Dir.IN)
c.newpin("jy", hal.Type.REAL, hal.Dir.IN)
c.newpin("jz", hal.Type.REAL, hal.Dir.IN)
c.newpin("jb", hal.Type.REAL, hal.Dir.IN)
c.newpin("tool_length", hal.Type.REAL, hal.Dir.IN)
c.newpin("tool_diam", hal.Type.REAL, hal.Dir.IN)
c.newpin("pivot_len", hal.Type.REAL, hal.Dir.OUT)
c["pivot_len"] = pivot_len
c.ready()

# spindle with the tool, drawn with the gauge line (spindle nose) at z = 0
tooltip = Capture()
spindle = Collection([
    HalTranslate([tooltip], c, "tool_length", 0, 0, -1),
    Color([1, 0.2, 0.2, 0], [HalToolCylinder(c)]),
    CylinderZ(0, 30, 40, 45),
    Box(-60, -60, 40, 60, 60, pivot_len - 40),
])
# move the pivot to the origin, tilt, then put it back on the head
spindle = Translate([spindle], 0, 0, -pivot_len)
spindle = Collection([
    spindle,
    Color([0.6, 0.6, 0.65, 0], [CylinderY(-90, 55, 90, 55)]),
])
spindle = HalRotate([spindle], c, "jb", b_direction, 0, -1, 0)
head = Collection([
    spindle,
    Box(-80, 90, -50, 80, 140, 120),          # fork arm behind the pivot
    Box(-80, -140, -50, 80, -90, 120),        # fork arm in front
    Box(-100, -140, 120, 100, 300, 260),      # head housing
])
head = Translate([head], 0, 0, pivot_len)
head = HalTranslate([head], c, "jz", 0, 0, 1)
column = Collection([
    head,
    Color([0.3, 0.4, 0.55, 0], [Box(-200, 300, -400, 200, 600, 900)]),
])

# work on the table, the table moves under the fixed column
work = Capture()
table = Collection([
    work,
    Color([0.5, 0.5, 0.5, 0], [Box(-400, -200, -60, 400, 200, -10)]),
])
table = HalTranslate([table], c, "jx", -1, 0, 0)
table = HalTranslate([Collection([table, Box(-450, -220, -110, 450, 220, -60)])], c, "jy", 0, -1, 0)
bed = Color([0.3, 0.4, 0.55, 0], [Box(-500, -500, -400, 500, 500, -110)])

model = Collection([column, table, bed])
hud = Hud()
hud.show("xyzbh-kins: M428 tcp, M429 identity")
main(model, tooltip, work, size=1500, hud=hud, lat=-65, lon=-35)
