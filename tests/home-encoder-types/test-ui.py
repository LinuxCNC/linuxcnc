#!/usr/bin/env python3

import linuxcnc
import hal

import sys
import time

# the switch is seen up to two cycles late at HOME_LATCH_VEL = 1
SWITCH_TOLERANCE = 0.005
TOLERANCE = 1e-6

SWITCH_POS = 5.0

failures = []


def machine_pos(j):
    return hal.get_value("machine-pos-%d" % j)


def index_pos(j):
    return hal.get_value("index-pos-%d" % j)


# joint: (name, machine position of the reference, joint position there,
#         HOME or None without a final move, tolerance)
# A reference of None is the place where the joint stood before homing.
JOINTS = {
    0: ("immediate", None, 4.0, 2.0, TOLERANCE),
    1: ("switch", lambda: SWITCH_POS, 30.0, 28.0, SWITCH_TOLERANCE),
    2: ("switch and index, reset", lambda: index_pos(2), -20.0, -18.0, TOLERANCE),
    3: ("switch and index, no reset", lambda: index_pos(3), 12.0, 11.0, TOLERANCE),
    4: ("index only", lambda: index_pos(4), -8.0, -6.0, TOLERANCE),
    5: ("absolute", lambda: -40.0, -35.0, 3.0, TOLERANCE),
    6: ("absolute, no final move", lambda: -12.0, 7.0, None, TOLERANCE),
}


def fail(msg):
    print("FAIL " + msg)
    failures.append(msg)


def check_errors():
    while True:
        error = e.poll()
        if not error:
            return
        if "Unexpected realtime delay" not in error[1]:
            fail("linuxcnc error: " + error[1])


def wait_for(what, cond, timeout=30.0):
    end = time.time() + timeout
    while time.time() < end:
        s.poll()
        if cond():
            return
        time.sleep(0.01)
    check_errors()
    print("FAIL timeout waiting for " + what)
    for j in JOINTS:
        print("  joint %d homed=%d home-state=%s" % (
            j, s.homed[j], hal.get_value("joint.%d.home-state" % j)))
    sys.exit(1)


def all_homed():
    return all(s.homed[j] for j in JOINTS)


def at_rest():
    return s.inpos and not any(hal.get_value("joint.%d.homing" % j) for j in JOINTS)


def home_and_check(label):
    before = {j: machine_pos(j) for j in JOINTS}
    c.teleop_enable(0)
    c.wait_complete()
    c.home(-1)
    c.wait_complete()
    wait_for("homing", lambda: all_homed() and at_rest())
    for j, (name, ref, offset, home, tolerance) in JOINTS.items():
        ref_pos = before[j] if ref is None else ref()
        expected = machine_pos(j) - ref_pos + offset
        actual = hal.get_value("joint.%d.pos-fb" % j)
        print("%s: joint %d (%s) machine=%.6f reference=%.6f position=%.6f expected=%.6f" % (
            label, j, name, machine_pos(j), ref_pos, actual, expected))
        if abs(actual - expected) > tolerance:
            fail("%s: joint %d (%s) is at %.6f, expected %.6f" % (label, j, name, actual, expected))
        if home is None:
            if abs(machine_pos(j) - before[j]) > TOLERANCE:
                fail("%s: joint %d (%s) moved" % (label, j, name))
        elif abs(actual - home) > TOLERANCE:
            fail("%s: joint %d (%s) is at %.6f, HOME is %.6f" % (label, j, name, actual, home))
    check_errors()
    sys.stdout.flush()


h = hal.component("test-ui")
h.ready()

c = linuxcnc.command()
s = linuxcnc.stat()
e = linuxcnc.error_channel()

c.state(linuxcnc.STATE_ESTOP_RESET)
c.wait_complete()
c.state(linuxcnc.STATE_ON)
c.wait_complete()
wait_for("machine on", lambda: s.task_state == linuxcnc.STATE_ON)
c.mode(linuxcnc.MODE_MANUAL)
c.wait_complete()

home_and_check("first")

# move every joint; joint 1 to 3 end up on their switch
s.poll()
moved = {j: machine_pos(j) + 4.0 for j in JOINTS}
c.mode(linuxcnc.MODE_MDI)
c.wait_complete()
c.mdi("G91 G0 " + " ".join("%s4" % a for a in "XYZUVWABC"[:len(JOINTS)]))
wait_for("the move", lambda: all(abs(machine_pos(j) - moved[j]) < 1e-4 for j in JOINTS) and s.inpos)
c.mode(linuxcnc.MODE_MANUAL)
c.wait_complete()
c.teleop_enable(0)
c.wait_complete()
c.unhome(-1)
c.wait_complete()
wait_for("unhome", lambda: not any(s.homed[j] for j in JOINTS))

home_and_check("again")

if failures:
    print("%d failure(s)" % len(failures))
sys.exit(1 if failures else 0)
