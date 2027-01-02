#!/usr/bin/env python3
# Joint release with switchable kinematics (xyzac-trt-kins identityfirst:
# type 0 identity, type 1 tool centre point).  Released in identity, C
# (joint 4) blocks only C; after G12.1 P1, off the C centre, it blocks X
# and Y too.  The switch itself moves no axis of a planner's: no error.

import linuxcnc
import hal
import os
import sys
import time

h = hal.component("test-switch")
h.newpin("hand-4", hal.Type.REAL, hal.Dir.OUT)
h.newpin("release-4", hal.Type.BOOL, hal.Dir.OUT)
h.ready()
os.system("halcmd source ./trt-postgui.hal")

c = linuxcnc.command()
s = linuxcnc.stat()
e = linuxcnc.error_channel()


def fail(msg):
    print("FAIL (trt): %s" % msg)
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


def mdi(cmd):
    c.mode(linuxcnc.MODE_MDI)
    c.wait_complete()
    c.mdi(cmd)
    c.wait_complete(10)


def jog_x():
    c.mode(linuxcnc.MODE_MANUAL)
    c.wait_complete()
    c.teleop_enable(1)
    c.wait_complete()
    c.jog(linuxcnc.JOG_INCREMENT, False, 0, 5, 0.5)


c.state(linuxcnc.STATE_ESTOP_RESET)
c.state(linuxcnc.STATE_ON)
wait(lambda: (s.poll(), s.task_state == linuxcnc.STATE_ON)[1], "machine on")
c.mode(linuxcnc.MODE_MANUAL)
c.wait_complete()
c.home(-1)
wait(lambda: (s.poll(), all(s.homed[:5]))[1], "homed")
mdi("G13.1")
mdi("G0 X10")
wait(lambda: (s.poll(), abs(s.actual_position[0] - 10) < 1e-6)[1], "X at 10")
errors()

# --- identity: C released blocks C alone, X can be jogged ---------------
h["hand-4"] = pin("joint.4.motor-pos-fb")
h["release-4"] = 1
wait(lambda: pin("joint.4.released"), "joint 4 released")
for k in range(1, 31):
    h["hand-4"] = k * 1.0
    time.sleep(0.004)
time.sleep(0.1)
jog_x()
wait(lambda: (s.poll(), abs(s.actual_position[0] - 10.5) < 1e-4)[1], "X jogged in identity")
if any("is released" in m for m in errors()):
    fail("X refused in identity while only C is released")

# --- G12.1: the point is read again, nothing a planner moved -------------
mdi("G12.1 P1")
time.sleep(0.3)
got = errors()
if any("must not move" in m for m in got):
    fail("the kinematics switch stopped motion: %r" % got)
s.poll()
if not s.enabled:
    fail("motion went off at the kinematics switch (%r)" % got)

# --- tool centre point, off the C centre: X is blocked now ---------------
jog_x()
expect_error("Can't jog axis X: joint 4 is released.")

# --- taken back, back to identity -----------------------------------------
h["release-4"] = 0
wait(lambda: not pin("joint.4.released"), "joint 4 taken back")
mdi("G13.1")
errors()
print("PASS (trt)")
c.state(linuxcnc.STATE_OFF)
sys.exit(0)
