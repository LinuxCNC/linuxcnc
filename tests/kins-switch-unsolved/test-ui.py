#!/usr/bin/env python3
# The hexapod forward after a failure, and a kinematics switch the new
# forward cannot solve.  Motion must find the platform where it is, not on
# another pose with the same struts; and on the switch keep the position
# it knows, say so, abort, and take a switch back afterwards.
import hal
import linuxcnc
import sys
import time

c = linuxcnc.command()
s = linuxcnc.stat()
e = linuxcnc.error_channel()

errors = 0

def error(what):
    global errors
    errors += 1
    print("*** ERROR %s" % what)

def kins_type():
    return int(hal.get_value("motion.kins-type"))

def position():
    s.poll()
    return tuple(round(v, 6) for v in s.position[:6])

def joints():
    s.poll()
    return tuple(round(v, 6) for v in s.joint_position[:6])

def off(pose, want):
    return max(abs(a - b) for a, b in zip(pose[:6], want))

def wait_for(what, done, timeout=30):
    deadline = time.time() + timeout
    while time.time() < deadline:
        s.poll()
        if done():
            return True
        time.sleep(0.05)
    error("timed out waiting for %s" % what)
    return False

def fresh():
    # a status written after everything so far, by motion and by task:
    # both heartbeats count cycles, and new values were copied after this
    # call.  Task passes motion's reports on to the error channel in its
    # cycle, so after two task cycles they are all there.
    s.poll()
    beat, taskbeat = s.heartbeat, s.taskbeat
    wait_for("a new status", lambda: s.heartbeat != beat and s.taskbeat > taskbeat + 1)

# a realtime host may report a late servo period; not this test's error
def drain():
    said = []
    while True:
        m = e.poll()
        if not m:
            return said
        if "Unexpected realtime delay" not in m[1]:
            said.append(m[1])

def wait_said(text):
    # the report comes through task; wait for it, and return all that came
    said = []
    def seen():
        said.extend(drain())
        return any(text in m for m in said)
    wait_for("the report '%s'" % text, seen)
    fresh()
    return said + drain()

def mdi_mode():
    c.mode(linuxcnc.MODE_MDI)
    c.wait_complete(30)
    wait_for("MDI mode", lambda: s.task_mode == linuxcnc.MODE_MDI)

def mdi(cmd):
    c.mdi(cmd)
    c.wait_complete(30)
    wait_for("the interpreter to be idle", lambda: s.interp_state == linuxcnc.INTERP_IDLE
             and not s.queue and s.inpos)
    fresh()

def glitch():
    # no iteration allowed: the forward fails, then solves again from
    # whatever guess motion gives it
    hal.set_p("genhexkins.limit-iterations", "0")
    wait_for("the forward to fail", lambda: hal.get_value("genhexkins.fwd-kins-fail"))
    hal.set_p("genhexkins.limit-iterations", "120")
    wait_for("the forward to solve again", lambda: not hal.get_value("genhexkins.fwd-kins-fail"))
    fresh()

c.state(linuxcnc.STATE_ESTOP_RESET)
c.state(linuxcnc.STATE_ON)
c.wait_complete(30)
wait_for("machine on", lambda: s.task_state == linuxcnc.STATE_ON)
c.home(-1)
wait_for("all joints homed", lambda: all(s.homed[:6]))
mdi_mode()
fresh()
drain()

if kins_type() != 0:
    error("starts in kinematics type %d, expected the hexapod (0)" % kins_type())

# One failed forward far from home (0 0 20 0 0 0), yet on the way the
# forward follows the platform cycle by cycle; started from home, it
# converges to a platform pose with the same six struts near
# X-14.69 Y-14.81 Z31.67 A28.6 B18.2 C97.1
target = (-15, -15, 32, 30, 15, 90)
mdi("G0 X-15 Y-15 Z32 A30 B15 C90")
if off(s.actual_position, target) > 1e-6:
    error("feedback position %s before the failure, expected %s" % (s.actual_position[:6], target))
glitch()
if off(s.actual_position, target) > 1e-6:
    error("feedback position %s after a failed forward, expected %s" % (s.actual_position[:6], target))

# in joint mode motion also runs the forward on the commanded joints
c.mode(linuxcnc.MODE_MANUAL)
c.wait_complete(30)
c.teleop_enable(0)
c.wait_complete(30)
wait_for("joint mode", lambda: s.motion_mode == linuxcnc.TRAJ_MODE_FREE)
glitch()
if off(s.position, target) > 1e-6:
    error("commanded position %s in joint mode after a failed forward, expected %s"
          % (s.position[:6], target))

# to identity, where joints and coordinates are the same thing
mdi_mode()
mdi("G12.1 P1")
if kins_type() != 1:
    error("kinematics type %d after G12.1 P1, expected identity (1)" % kins_type())
if position() != joints():
    error("position %s after the switch to identity, expected the joints %s"
          % (position(), joints()))
drain()

# a known position
mdi("G0 X1 Y2 Z3 A4 B5 C6")
before = position()
if before != (1, 2, 3, 4, 5, 6):
    error("position before the switch is %s, expected (1, 2, 3, 4, 5, 6)" % (before,))
drain()

# the switch the hexapod forward cannot solve: six struts of a few units
# are no platform position.  Nothing may change but the report.
mdi("G12.1 P0")
said = wait_said("kinematicsForward failed")
if not any("kinematicsForward failed" in m for m in said):
    error("no report of the failed forward kinematics, got %s" % said)
if kins_type() != 1:
    error("kinematics type %d after the failed switch, expected 1 still" % kins_type())
if position() != before:
    error("position after the failed switch is %s, expected %s unchanged" % (position(), before))
if joints() != before:
    error("joints after the failed switch are %s, expected %s unchanged" % (joints(), before))
s.poll()
if s.task_state != linuxcnc.STATE_ON:
    error("task state %d after the failed switch, expected still ON" % s.task_state)

# motion goes on working in the kinematics it kept, and the module is
# back in it too: the joints follow the identity inverse, not the hexapod's
mdi_mode()
mdi("G0 X30 Y30 Z30 A30 B30 C30")
if joints() != (30, 30, 30, 30, 30, 30):
    error("joints after the move are %s, expected all 30" % (joints(),))
said = drain()
if said:
    error("unexpected messages after the failed switch: %s" % said)

# G13.1 cancels to the identity the module declares, already in force:
# nothing to do
mdi("G13.1")
if kins_type() != 1:
    error("kinematics type %d after G13.1, expected identity (1)" % kins_type())
if position() != (30, 30, 30, 30, 30, 30):
    error("position after G13.1 is %s, expected all 30" % (position(),))
said = drain()
if said:
    error("unexpected messages after the switch back: %s" % said)

print("Exiting with %d errors" % errors)
c.state(linuxcnc.STATE_ESTOP)
sys.exit(1 if errors else 0)
