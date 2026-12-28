#!/usr/bin/env python3
# The point-to-point moves on a machine whose slides do not line up with its
# frame: see README.

import linuxcnc
import linuxcnc_util
import hal
import gcode
import preview_helpers
import sys
import os
import time
import math
import threading
import numpy as np
from rs274 import glcanon_bake
from rs274.interpret import StatMixin

JOINTS = 5
SLANT = math.radians(30.0)
TOOL = 50.0                     # T1 in tool.tbl

c = linuxcnc.command()
s = linuxcnc.stat()
e = linuxcnc.error_channel()

c.state(linuxcnc.STATE_ESTOP_RESET)
c.state(linuxcnc.STATE_ON)
linuxcnc_util.LinuxCNC(command=c, status=s).home_all()
c.mode(linuxcnc.MODE_MDI)

errors = 0

def error(msg):
    global errors
    errors += 1
    print("*** ERROR " + msg)

# a realtime host may report a late servo period; not this test's error
def poll():
    while True:
        m = e.poll()
        if not m or "Unexpected realtime delay" not in m[1]:
            return m

def drain():
    while True:
        m = poll()
        if not m:
            return
        print("channel:", m)
        if m[0] in (linuxcnc.NML_ERROR, linuxcnc.OPERATOR_ERROR):
            error("reported: %s" % m[1])

# what c.wait_complete() waits for, task done with the last command sent,
# looked at every 2 ms rather than every 10: a step of several commands
# pays that wait on each
def done(timeout=60):
    deadline = time.time() + timeout
    while time.time() < deadline:
        s.poll()
        if s.echo_serial_number >= c.serial and s.state != linuxcnc.RCS_EXEC:
            return
        time.sleep(0.002)
    error("timed out waiting for task")

# the move has ended when task has nothing left to run and motion is at
# rest; in position with an empty queue alone is also true before task has
# sent the move on.  Status is a copy task writes once a cycle, so it only
# counts from a copy written two task cycles after the command, and the
# joints only count as still over two copies a servo cycle or more apart
def settled():
    deadline = time.time() + 60
    s.poll()
    beat = s.taskbeat + 2
    last = None
    last_hb = None
    while time.time() < deadline:
        s.poll()
        if s.taskbeat >= beat:
            now = [s.joint_position[i] for i in range(JOINTS)]
            if (s.interp_state == linuxcnc.INTERP_IDLE and s.inpos and not s.queue
                    and now == last and s.heartbeat != last_hb):
                return now
            last = now
            last_hb = s.heartbeat
        time.sleep(0.002)
    error("timed out waiting for the move")
    return last

def mdi(*cmds):
    for cmd in cmds:
        c.mdi(cmd)
        done(60)
    return settled()

def kins_type():
    return int(hal.get_value("motion.kins-type"))

def show(what, j):
    print("%-34s %s" % (what, " ".join("%.4f" % v for v in j)))

def expect(what, j, want, tol=1e-4):
    show(what, j)
    if max(abs(a - b) for a, b in zip(j, want)) > tol:
        error("%s: expected %s" % (what, " ".join("%.4f" % v for v in want)))

# the joints of a carriage position: joint 1 is the slanted slide
def carriage(x, y, z, b=0.0, cc=0.0):
    j1 = y / math.sin(SLANT)
    return [x - j1 * math.cos(SLANT), j1, z, b, cc]

def expect_type(what, want):
    k = kins_type()
    print("%-34s kins-type %d" % (what, k))
    if k != want:
        error("%s: kins-type %d, expected %d" % (what, k, want))

# --- G13.1 and G49 select the machine frame type, not the identity ---------
mdi("G12.1 P2")
expect_type("G12.1 P2, the plain identity", 2)
mdi("G13.1")
expect_type("G13.1", 0)
mdi("G43.4 H1")
expect_type("G43.4", 1)
mdi("G49")
expect_type("G49", 0)
mdi("G12.1 P1", "G13.1")
expect_type("G12.1 P1 then G13.1", 0)

# --- two primary types: G43.4 keeps the head G12.1 selected ------------------
mdi("G12.1 P3", "G43.4 H1")
expect_type("G12.1 P3 then G43.4, the second head", 3)
mdi("G49")
expect_type("G49 from the second head", 0)
mdi("G12.1 P2", "G43.4 H1")
expect_type("G43.4 from the identity, the lowest", 1)
mdi("G12.1 P3", "G43.4 H1")
expect_type("G43.4 again after G12.1 P3", 3)
mdi("G49")
drain()

# --- G53.5 is the machine frame, not the slides ------------------------------
# on the machine frame type G53 and G53.5 agree, and a Y word alone moves
# both slides: X is held, which the slanted slide would otherwise pull
j = mdi("G53 G0 X5 Y0 Z0 B0 C0")
expect("G53 to (5, 0, 0)", j, carriage(5, 0, 0))
j = mdi("G53.5 G0 Y10")
expect("G53.5 Y10 holds machine X", j, carriage(5, 10, 0))
j = mdi("G53.5 G0 X0")
expect("G53.5 X0 holds machine Y", j, carriage(0, 10, 0))

# under the tip kinematics with the head tilted and a tool on, G53.5 still
# means the carriage: the tilt and the tool length are left out.  The tilt
# holds the tip, so the carriage has moved by the tool's swing, and that is
# where X is held
mdi("G43.4 H1")
j = mdi("G0 B30")
expect_type("G43.4 with the head at B30", 1)
swing_x = TOOL * math.sin(math.radians(30))
swing_z = TOOL * (1 - math.cos(math.radians(30)))
expect("the tilt holds the tip", j, carriage(swing_x, 10, -swing_z, 30))
j = mdi("G53.5 G0 Y0 Z0")
expect("G53.5 Y0 Z0 under the tip, tilted", j, carriage(swing_x, 0, 0, 30))
j = mdi("G53.5 G0 X20 Y10 Z-5")
expect("G53.5 X20 Y10 Z-5 under the tip", j, carriage(20, 10, -5, 30))
j = mdi("G53.5 G0 B0")
expect("G53.5 B0 is the joint", j, carriage(20, 10, -5, 0))
# and the config reads machine moves in the machine frame: under the tip G53
# is G53.5, the carriage at the words whatever the tilt and the tool, where
# the tip's G53 would take the tool length off along machine Z
mdi("G0 B30")
j = mdi("G53 G0 X0 Y0 Z0")
expect("G53 X0 Y0 Z0 under the tip, tilted", j, carriage(0, 0, 0, 30))
j = mdi("G53 G0 Y10")
expect("G53 Y10 under the tip holds machine X", j, carriage(0, 10, 0, 30))
# G28.1 stores where the carriage stands and G28 and G30 go back to it the
# same way, after a plain move under the tip has taken the carriage along
j = mdi("G53 G0 X20 Y10 Z-5", "G28.1", "G30.1", "G0 X0 Y0 Z10")
j = mdi("G28")
expect("G28 under the tip, tilted", j, carriage(20, 10, -5, 30))
b = mdi("G0 X0 Y0 Z10")
j = mdi("G30 Y0")
expect("G30 Y0, Y alone back to the store", j,
       carriage(b[0] + b[1] * math.cos(SLANT), 10, b[2], 30))
# the plain identity is not the machine frame type either: its letters name
# the joints, where the machine frame holds machine X as Y moves
mdi("G49", "G0 B0", "G12.1 P2")
j = mdi("G53 G0 X5 Y0 Z0 B0 C0")
expect("G53 to (5, 0, 0) on the plain identity", j, carriage(5, 0, 0))
j = mdi("G53 G0 Y10")
expect("G53 Y10 on the plain identity holds X", j, carriage(5, 10, 0))
mdi("G13.1")
drain()

# --- G28.5 goes to a machine frame position stored on the machine frame ----
# with no words every letter goes, B to its stored zero included; with words
# the machine passes through that machine frame point and only those
# letters go on to the stored position.  Under G43.4 a program Z is the
# tool length above the carriage, the offset the interpreter carries, so the
# waypoint's Z is 10 + 50
mdi("G49", "G53 G0 X20 Y10 Z0 B0 C0", "G28.1")
mdi("G43.4 H1", "G0 B30", "G0 X0 Y0 Z10")
j = mdi("G28.5")
expect("G28.5 with the head tilted", j, carriage(20, 10, 0, 0))
mdi("G0 X0 Y0 Z10")
j = mdi("G28.5 X40")
expect("G28.5 X40, through X then to X only", j, carriage(20, 0, 10 + TOOL, 0))
mdi("G49", "G0 B0", "G53 G0 X0 Y0 Z0")
drain()

# --- the program position agrees with the move ------------------------------
# the interpreter reports the tip where the joints put it, so a plain move
# after a machine frame move starts from the right place
mdi("G43.4 H1", "G0 B30", "G53.5 G0 X20 Y10 Z0")
s.poll()
before = list(s.position[:3])
j = mdi("G91 G0 X1", "G90")
after = carriage(20, 10, 0, 30)
after[0] += 1.0
expect("G91 X1 after G53.5", j, after)
s.poll()
d = [s.position[i] - before[i] for i in range(3)]
print("%-34s dx %.4f dy %.4f dz %.4f" % ("the tip moved", d[0], d[1], d[2]))
if abs(d[0] - 1.0) > 1e-4 or abs(d[1]) > 1e-4 or abs(d[2]) > 1e-4:
    error("the tip did not move by X1 alone")
mdi("G49", "G0 B0", "G53 G0 X0 Y0 Z0")
drain()

# --- the tool on the part under the machine frame type ----------------------
# the machine frame type's work frame is the machine's, so that its machine
# jog stays on the slides; the tool frame in status, which a display draws
# the tool on the part with, is still the primary type's, turned with the
# table: transpose(table) * head, entry (a, b) column a of the one dotted
# with column b of the other
def tool_on_part(b, cc):
    rb, rc = math.radians(b), math.radians(cc)
    table = [(math.cos(rc), math.sin(rc), 0), (-math.sin(rc), math.cos(rc), 0), (0, 0, 1)]
    head = [(math.cos(rb), 0, -math.sin(rb)), (0, 1, 0), (math.sin(rb), 0, math.cos(rb))]
    return [sum(table[a][k] * head[n][k] for k in range(3)) for a in range(3) for n in range(3)]

def expect_tool_frame(what, want):
    s.poll()
    got = s.tool_frame
    print("%-34s %s" % (what, " ".join("%.4f" % v for v in got) if got else got))
    if got is None or max(abs(p - q) for p, q in zip(got, want)) > 1e-9:
        error("%s: expected %s" % (what, " ".join("%.4f" % v for v in want)))

mdi("G49", "G53 G0 X0 Y0 Z0 B30 C90")
expect_type("G49 with the head and table turned", 0)
expect_tool_frame("tool frame under G13.1", tool_on_part(30, 90))
mdi("G43.4 H1")
expect_tool_frame("tool frame under the tip", tool_on_part(30, 90))
mdi("G49", "G53 G0 X0 Y0 Z0 B0 C0")
drain()

# --- an abort part way through a joint interpolated move --------------------
# under the tip with B turning, the joints run on a line in joint space
# while the tip leaves the chord between the ends; stopped part way, the
# joints stay on their line, where the inverse of the chord point would put
# X some 3 mm off at 40 percent
start = mdi("G43.4 H1", "G0 X0 Y0 Z0 B0")
end = mdi("G53.4 G0 X100 B60")
mdi("G53.4 G0 X0 B0")
c.mdi("G53.4 G1 X100 B60 F6000")
deadline = time.time() + 10
while time.time() < deadline:
    s.poll()
    if s.joint_position[3] >= 24.0:
        break
    time.sleep(0.001)
c.abort()
done()
j = settled()
f = (j[3] - start[3]) / (end[3] - start[3])
expect("aborted at %.0f percent of the move" % (100 * f), j,
       [a + f * (b - a) for a, b in zip(start, end)], 1e-3)
c.mode(linuxcnc.MODE_MDI)
done()
mdi("G49", "G0 B0", "G53 G0 X0 Y0 Z0")
drain()

# --- the max velocity slider caps a joint interpolated move ----------------
# by the chord the tool takes between the ends, as a straight move: 100 mm
# at 100 mm/s takes a second, where the joints alone could do it in a tenth
c.maxvel(100.0)
done()
t = time.time()
mdi("G53.4 G0 X100")
t = time.time() - t
print("%-34s %.3f s" % ("G53.4 over 100 mm at 100 mm/s", t))
if not 0.95 < t < 1.5:
    error("G53.4 under the slider took %.3f s, not about 1 s" % t)
c.maxvel(10000.0)
done()
mdi("G53 G0 X0 Y0 Z0")
drain()

# --- the preview reads the codes on the type the machine is on -------------
# the status buffer says which type that is and what each type is; a GUI
# restates where the machine stands with G53 ahead of the program, in the
# world of the type in force, which the flag leaves alone, and the program
# after it reads G53 as running it would, through the switches it makes.
# The list is built here as AXIS used to; the other form is the preamble
# every GUI builds now, preview_helpers.preview_initcodes.
class PreviewCanon(StatMixin):
    # Stay on the per-event canon protocol: the catch-all below would
    # otherwise answer gcode.parse's probe for the move-batch one.
    use_move_batches = False

    def __init__(self, stat, parameter):
        StatMixin.__init__(self, stat, False)
        self.parameter_file = parameter
        self.end = None

    # where the last move ends, in the program's terms
    def straight_traverse(self, *args):
        self.end = args[-9:]

    def __getattr__(self, name):
        if name.startswith("_"):
            raise AttributeError(name)
        return lambda *args, **kwargs: None

def preview(program, listed):
    ini = linuxcnc.ini(os.environ["INI_FILE_NAME"])
    s.poll()
    canon = PreviewCanon(s, ini.getstring("RS274NGC", "PARAMETER_FILE"))
    if listed:
        # as AXIS builds them: the tool, the position, the modal codes, and
        # the offset in force, which under the tip the kinematics evaluates
        axes = [i for i in range(9) if s.axis_mask & (1 << i)]
        codes = ["G21", "G90", "T%d M6" % s.tool_in_spindle]
        codes += ["G53 G0 %s%.8f" % ("XYZABCUVW"[i], s.position[i]) for i in axes]
        codes += ["G%.1f" % (g * .1) for i, g in enumerate(s.gcodes)
                  if i not in (0, 1, 2, 12) and g != -1]
        codes.append("G43.1 " + " ".join("%s%.8f" % ("XYZABCUVW"[i], s.tool_offset[i]) for i in axes))
        result, line = gcode.parse(program, canon, codes, "")
    else:
        result, line = gcode.parse(program, canon, preview_helpers.preview_initcodes(s, ini))
    if result > gcode.MIN_ERROR:
        return line, gcode.strerror(result), None
    return None, None, canon.end

# The program's G53 ends where G53.5 to the same words ends, in each form,
# a list or an init code; line 0 is the codes ahead of the program
def far(a, b):
    return a is None or b is None or max(abs(x - y) for x, y in zip(a, b)) > 1e-9

def expect_preview(what, program, same):
    for listed in (True, False):
        form = "list" if listed else "init code"
        line, why, end = preview(program, listed)
        print("%-34s %s" % ("%s, %s" % (what, form),
                            "line %d: %s" % (line, why) if why else "accepted"))
        if why:
            error("%s: the preview refused line %d" % (what, line))
        line, why, want = preview(same, listed)
        if why or far(end, want):
            error("%s, %s: the preview ends at %s, %s at %s" % (what, form, end, same, want))

# The restating G53 is the type in force's, never read in the machine frame:
# a move that goes nowhere ends on the position the machine reports.  Both
# forms restate the tool offset after the position, which moves it, so
# they are checked only where no offset is in force.
def expect_restated(what, forms):
    s.poll()
    want = [v if i in (3, 4, 5) else v / 25.4 for i, v in enumerate(s.position)]
    for listed in forms:
        line, why, end = preview("here.ngc", listed)
        if why or far(end, want):
            error("%s, %s: the restated position reads %s, not %s" %
                  (what, "list" if listed else "init code", end, want))

# and running it ends there too: with no tool offset in force the restated
# position after the run is where the program's preview ended
def expect_run(what, program, *lines):
    ends = [preview(program, listed)[2] for listed in (True, False)]
    here = mdi()
    mdi(*lines)
    for listed, end in zip((True, False), ends):
        there = preview("here.ngc", listed)[2]
        if far(end, there):
            error("%s, %s: the preview ends at %s, running it at %s" %
                  (what, "list" if listed else "init code", end, there))
    mdi("G53.7 G0 " + " ".join("J%d=%.9f" % (j, v) for j, v in enumerate(here)))

mdi("G13.1")
s.poll()
flags = s.kins_type_flags
print("%-34s kins_type %d, flags %s" % ("the status buffer", s.kins_type, flags))
if s.kins_type != kins_type():
    error("stat.kins_type %d, motion.kins-type %d" % (s.kins_type, kins_type()))
if (flags[0] & (linuxcnc.KINSTYPE_MACHINE | linuxcnc.KINSTYPE_IDENTITY) != linuxcnc.KINSTYPE_MACHINE
        or not flags[1] & linuxcnc.KINSTYPE_PRIMARY
        or not flags[2] & linuxcnc.KINSTYPE_IDENTITY or flags[-1] != -1):
    error("stat.kins_type_flags does not say what slantkins declares")
mdi("G53 G0 X5 Y10 Z0")
expect_preview("G53 on the machine frame type", "g53.ngc", "g535.ngc")
expect_restated("on the machine frame type", (True, False))
mdi("G43.4 H1", "G0 B30")
expect_type("G43.4 for the preview", 1)
expect_preview("G53 under the tip, tilted", "g53.ngc", "g535.ngc")
expect_preview("G13.1 then G53 under the tip", "g13-g53.ngc", "g13-g535.ngc")
mdi("G49", "G0 B0", "G12.1 P2")
expect_type("G12.1 P2 for the preview", 2)
expect_preview("G53 on the plain identity", "g53.ngc", "g535.ngc")
expect_restated("on the plain identity", (True, False))
expect_run("G53 on the plain identity", "g53.ngc", "G53 G0 X0")
mdi("G13.1")
drain()

# --- the preview draws the tool on the part whatever type is in force --------
# the live plot, at whose end a display draws the tool, against status
plot = linuxcnc.positionlogger(linuxcnc.stat(), *[(255, 255, 255, 255)] * 6, "XYZ", 0)
sampler = threading.Thread(target=plot.start, args=(0.002,), daemon=True)
sampler.start()

def tool_at(what):
    # the plot once it has caught up with the tool on the part in status
    deadline = time.time() + 5
    while True:
        s.poll()
        part = [s.part_position[i] - s.tool_offset[i] for i in range(3)]
        got = plot.last(0)[:3]
        if max(abs(a - b) for a, b in zip(part, got)) < 1e-4:
            return part
        if time.time() > deadline:
            error("%s: the live plot is at %s, status has the tool on the part at %s" % (what, got, part))
            return part
        time.sleep(0.002)

def plotted():
    raw, n, _ = plot.points()
    return np.frombuffer(raw, dtype=glcanon_bake.LOGGER_DTYPE, count=n)['pos'].copy()

def expect_tool(what, got, want, tol=1e-6):
    print("%-34s %s" % (what, " ".join("%.4f" % v for v in got)))
    if max(abs(a - b) for a, b in zip(got, want)) > tol:
        error("%s: expected the tool at %s" % (what, " ".join("%.4f" % v for v in want)))

# the program as the renderer hands it to a display, with no display
class Rendered(StatMixin, gcode.RendererCanon):
    def __init__(self):
        StatMixin.__init__(self, s, 0)
        self.program_geometry = glcanon_bake.ProgramGeometry(geometry="XYZ")
        self.program_geometry.configure(want_axis_positions=True)
        self.parameter_file = "sim.var"
    def adopt_geometry(self, program):
        self.program_geometry.adopt(program, {"dwell": (1, 0, 0, 1), "m1xx": (0, 0, 1, 1)})
    def comment(self, text): pass
    def message(self, text): pass
    def check_abort(self): return False
    def next_line(self, state): pass
    def change_tool(self, pocket): pass

turn = ["G43 H1", "G0 B30 C20", "G1 X10 Y5 Z20 F60000", "G1 C60"]
s.poll()
drawn = Rendered()
with open("turn.ngc", "w") as f:
    f.write("\n".join(turn) + "\nM2\n")
result, line = gcode.parse("turn.ngc", drawn, preview_helpers.preview_initcodes(
    s, linuxcnc.ini(os.environ["INI_FILE_NAME"])))
os.unlink("turn.ngc")
if result > gcode.MIN_ERROR:
    error("the preview stops at line %d: %s" % (line, gcode.strerror(result)))

mdi(*turn[:-1], "G1 C40")
half = tool_at("half way round")
s.poll()
if max(abs(s.position[i] - s.part_position[i]) for i in range(3)) < 1:
    error("the slides and the tool on the part read the same, this checks nothing")
# a switch moves the numbers and not the tool: the same place as the tip
# kinematics has it, and nothing drawn on the way there and back
before = len(plotted())
mdi("G12.1 P1")
s.poll()
expect_tool("on the part under the tip", [s.position[i] - s.tool_offset[i] for i in range(3)], half)
expect_tool("the live plot after the switch", tool_at("after the switch"), half)
mdi("G13.1", "G12.1 P1", "G13.1")
expect_tool("and after some more", tool_at("after some more"), half)
strays = np.abs(plotted()[max(before - 1, 0):] - np.array(half)).max(axis=1)
if strays.max() > 1e-3:
    error("the switches drew a line of %.3f in the live plot" % strays.max())
# and the program was drawn through the points the machine passes, the
# turn of the table included
mdi(turn[-1])
end = tool_at("at the end")
geometry = drawn.program_geometry
for angle, want in ((40, half), (60, end)):
    at = np.nonzero(np.abs(geometry.axis_position("C") - angle) < 1e-4)[0]
    if not len(at):
        error("the preview draws no point at C%d" % angle)
        continue
    expect_tool("the preview at C%d" % angle, geometry.positions()[at[-1]] * 25.4, want, 1e-3)
plot.stop()
sampler.join(5)
mdi("G49", "G0 B0 C0", "G53 G0 X0 Y0 Z0")
drain()

for f in ("sim.var", "sim.var.bak"):
    try:
        os.unlink(f)
    except OSError:
        pass

print("Exiting with %d errors" % errors)
sys.exit(1 if errors else 0)
