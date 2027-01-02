#!/usr/bin/env python3
# Motion releases a joint (joint.N.release): the released joint's command
# is its feedback, no following error, the axes of it cannot be moved,
# a gantry's sides go together, and it is taken back where it stands.

import linuxcnc
import hal
import math
import os
import sys
import time

ini = sys.argv[sys.argv.index("-ini") + 1] if "-ini" in sys.argv else ""
kind = "corexy" if "corexy" in os.path.basename(ini) else "gantry"
h = hal.component("test-ui")
for j in range(4):
    h.newpin("hand-%d" % j, hal.Type.REAL, hal.Dir.OUT)
for p in ("release-0", "release-1", "release-2", "release-pair", "release-3", "go"):
    h.newpin(p, hal.Type.BOOL, hal.Dir.OUT)
h.ready()
os.system("halcmd source ./postgui.hal")

c = linuxcnc.command()
s = linuxcnc.stat()
e = linuxcnc.error_channel()


def fail(msg):
    print("FAIL (%s): %s" % (kind, msg))
    sys.exit(1)


def pin(name):
    return hal.get_value(name)


def wait(cond, what, timeout=5.0):
    t = time.time()
    while time.time() - t < timeout:
        if cond():
            return
        time.sleep(0.01)
    fail("timed out waiting for " + what)


def errors():
    out = []
    while True:
        m = e.poll()
        if not m:
            return out
        out.append(m[1])


def expect_error(text):
    t = time.time()
    got = []
    while time.time() - t < 3:
        got += errors()
        if any(text in g for g in got):
            return
        time.sleep(0.05)
    fail("no error containing %r (got %r)" % (text, got))


def near(a, b, eps=1e-6):
    return abs(a - b) < eps


def actual():
    s.poll()
    return s.actual_position


def machine_on():
    c.state(linuxcnc.STATE_ESTOP_RESET)
    c.state(linuxcnc.STATE_ON)
    wait(lambda: (s.poll(), s.task_state == linuxcnc.STATE_ON)[1], "machine on")


def mdi(cmd):
    c.mode(linuxcnc.MODE_MDI)
    c.wait_complete()
    c.mdi(cmd)
    c.wait_complete(10)


def release(j, on, hand=None, pinname=None):
    """request (or drop) joint j's release; the hand starts where it is"""
    if hand is None:
        hand = pin("joint.%d.motor-pos-fb" % j)
    h["hand-%d" % j] = hand
    h[pinname or "release-%d" % j] = on


def take_back(j, what):
    """drop the request: the joint stays where it stands, and motion's
    commanded point is that point"""
    s.poll()
    before = s.actual_position[:3]
    release(j, 0)
    wait(lambda: not pin("joint.%d.released" % j), what)
    time.sleep(0.05)
    s.poll()
    for a in range(3):
        if not near(s.actual_position[a], before[a], 1e-4):
            fail("%s: axis %d moved from %.6f to %.6f" % (what, a, before[a], s.actual_position[a]))
        if not near(s.position[a], s.actual_position[a], 1e-4):
            fail("%s: commanded axis %d %.6f, actual %.6f" % (what, a, s.position[a], s.actual_position[a]))


machine_on()
c.mode(linuxcnc.MODE_MANUAL)
c.wait_complete()
c.home(-1)
wait(lambda: (s.poll(), all(s.homed[:4]))[1], "homed")
c.teleop_enable(1)
c.wait_complete()
errors()

# --- joint 3 alone: released, its own axis blocked, taken back -----------
release(3, 1)
wait(lambda: pin("joint.3.released"), "joint 3 released")
c.jog(linuxcnc.JOG_INCREMENT, False, 3 if kind == "corexy" else 2, 5, 0.5)
expect_error("joint 3 is released.")
release(3, 0)
wait(lambda: not pin("joint.3.released"), "joint 3 taken back")
errors()

# --- release joint 0 and move it by hand --------------------------------
release(0, 1)
wait(lambda: pin("joint.0.released"), "joint 0 released")
for k in range(1, 51):
    h["hand-0"] = k * 0.03
    time.sleep(0.004)
time.sleep(0.1)
if not near(pin("joint.0.pos-cmd"), pin("joint.0.pos-fb")):
    fail("pos-cmd %.6f does not follow pos-fb %.6f" % (pin("joint.0.pos-cmd"), pin("joint.0.pos-fb")))
if not near(pin("joint.0.pos-fb"), 1.5):
    fail("joint 0 feedback %.6f, not the hand's 1.5" % pin("joint.0.pos-fb"))
if pin("joint.0.f-error") != 0.0 or pin("joint.0.f-errored"):
    fail("following error %.6f on a released joint" % pin("joint.0.f-error"))
pos = actual()
if kind == "gantry":
    if not near(pos[0], 1.5):
        fail("X is %.6f, not 1.5" % pos[0])
    affected, free = 0, 2          # X; Z is free
else:
    if not (near(pos[0], 0.75) and near(pos[1], 0.75)):
        fail("corexy X,Y are %.6f,%.6f, not 0.75,0.75" % (pos[0], pos[1]))
    affected, free = 1, 2          # Y depends on joint 0 too; Z is free

# --- the affected axis cannot be jogged, another one can -----------------
c.jog(linuxcnc.JOG_INCREMENT, False, affected, 5, 0.5)
expect_error("Can't jog axis %s: joint 0 is released." % "XYZ"[affected])
before = actual()[free]
c.jog(linuxcnc.JOG_INCREMENT, False, free, 5, 0.5)
wait(lambda: near(actual()[free], before + 0.5, 1e-4), "jog of a free axis")
if not pin("joint.0.released"):
    fail("joint 0 no longer released")

# --- take it back where it stands, then move relative from there ---------
take_back(0, "joint 0 taken back in teleop")
here = actual()
mdi("G91 G0 X0.1")
mdi("G90")
now = actual()
if kind == "gantry":
    if not near(now[0], here[0] + 0.1, 1e-4):
        fail("G91 X0.1 went from %.6f to %.6f" % (here[0], now[0]))
else:
    if not (near(now[0], here[0] + 0.1, 1e-4) and near(now[1], here[1], 1e-4)):
        fail("G91 X0.1 went from %r to %r" % (here[:2], now[:2]))
if pin("joint.0.f-errored"):
    fail("following error after the take-back")

# --- taken back in MDI (coordinated) mode, then a relative move at once ----
c.mode(linuxcnc.MODE_MDI)
c.wait_complete()
mdi("G90 G0 X1 Y1")
release(0, 1)
wait(lambda: pin("joint.0.released"), "joint 0 released in MDI")
h["hand-0"] = pin("joint.0.motor-pos-fb") + 0.8
time.sleep(0.1)
take_back(0, "joint 0 taken back in MDI")
# task synchs the interpreter at the take-back: a relative move of the
# axis that was moved starts from where it stands
here = actual()
c.mdi("G91 G0 X0.2")
c.wait_complete(10)
mdi("G90")
now = actual()
for a in range(3):
    want = here[a] + (0.2 if a == 0 else 0.0)
    if not near(now[a], want, 1e-4):
        fail("after the take-back in MDI, G91 X0.2 moved axis %d from %.6f to %.6f" % (a, here[a], now[a]))
if pin("joint.0.f-errored"):
    fail("following error after the take-back in MDI")

# --- taken back while a program waits at M66, then a relative move ---------
prog = os.path.join(os.environ.get("TMPDIR", "/tmp"), "joint-release-%d.ngc" % os.getpid())
with open(prog, "w") as f:
    f.write("G90 G0 X1 Y1\nM66 P0 L3 Q30\nG91 G0 X0.2\nG90\nM2\n")
h["go"] = 0
c.mode(linuxcnc.MODE_AUTO)
c.wait_complete()
c.program_open(prog)
c.auto(linuxcnc.AUTO_RUN, 0)
wait(lambda: near(actual()[0], 1.0, 1e-4) and near(actual()[1], 1.0, 1e-4), "the program at X1 Y1")
time.sleep(0.2)
release(0, 1)
wait(lambda: pin("joint.0.released"), "joint 0 released in the program")
h["hand-0"] = pin("joint.0.motor-pos-fb") + 0.5
time.sleep(0.1)
take_back(0, "joint 0 taken back in the program")
here = actual()
h["go"] = 1
wait(lambda: (s.poll(), s.interp_state == linuxcnc.INTERP_IDLE)[1], "the program ended", 10)
h["go"] = 0
os.unlink(prog)
now = actual()
if not near(now[0], here[0] + 0.2, 1e-4):
    fail("after the take-back at M66, G91 X0.2 moved X from %.6f to %.6f" % (here[0], now[0]))

# --- a gantry side alone is refused, the pair is released -----------------
if kind == "gantry":
    c.mode(linuxcnc.MODE_MANUAL)
    c.wait_complete()
    release(1, 1)
    expect_error("Can't release joint 1 without joint 2.")
    if pin("joint.1.released"):
        fail("joint 1 released without joint 2")
    release(1, 0)
    time.sleep(0.05)   # a refused request stays refused until it drops
    # RELEASE_WITH is in joint 1's section only: it holds both ways
    release(2, 1)
    expect_error("Can't release joint 2 without joint 1.")
    if pin("joint.2.released"):
        fail("joint 2 released without joint 1")
    release(2, 0)
    time.sleep(0.05)
    h["hand-1"] = pin("joint.1.motor-pos-fb")
    h["hand-2"] = pin("joint.2.motor-pos-fb")
    h["release-pair"] = 1
    wait(lambda: pin("joint.1.released") and pin("joint.2.released"), "the pair released")
    y0 = actual()[1]
    h["hand-1"] += 2.0
    h["hand-2"] += 2.0
    time.sleep(0.1)
    if not near(actual()[1], y0 + 2.0, 1e-4):
        fail("Y is %.6f after the pair moved 2 from %.6f" % (actual()[1], y0))
    h["release-pair"] = 0
    wait(lambda: not pin("joint.1.released") and not pin("joint.2.released"), "the pair taken back")

# --- a program moving an affected axis while released is an error ---------
c.mode(linuxcnc.MODE_MDI)
c.wait_complete()
release(0, 1)
wait(lambda: pin("joint.0.released"), "joint 0 released again")
errors()
c.mdi("G0 X5" if kind == "gantry" else "G0 Y5")
expect_error("Stopped: axis %s must not move while joint 0 is released." % ("X" if kind == "gantry" else "Y"))
release(0, 0)
wait(lambda: not pin("joint.0.released"), "joint 0 taken back after the error")
# taken back with the machine off: task synchs, and says nothing about the program
time.sleep(0.3)
if any("Program stopped" in m for m in errors()):
    fail("a take-back with the machine off stopped the program")
machine_on()

# --- the soft limit holds on the real position ----------------------------
c.mode(linuxcnc.MODE_MANUAL)
c.wait_complete()
release(0, 1)
wait(lambda: pin("joint.0.released"), "joint 0 released for the limit")
errors()
h["hand-0"] = 101.0
expect_error("soft limit")
release(0, 0)

print("PASS (%s)" % kind)
c.state(linuxcnc.STATE_OFF)
sys.exit(0)
