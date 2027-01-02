#!/usr/bin/env python3
# A continuous jog asked again at a lower speed while it runs: see README.
import hal
import linuxcnc
import linuxcnc_util
import os
import sys
import time

FAST = 80.0
SLOW = 10.0
LOG = "samples.log"
SERVO = 0.001

ini = linuxcnc.ini(sys.argv[2] if len(sys.argv) > 2 else "test.ini")
ACC = float(ini.find("JOINT_0", "MAX_ACCELERATION"))
JERK = float(ini.find("JOINT_0", "MAX_JERK") or 0)      # S-curve run only

c = linuxcnc.command()
s = linuxcnc.stat()
e = linuxcnc.error_channel()

errors = 0

def error(what):
    global errors
    errors += 1
    print("*** ERROR %s" % what)

def drain():
    while True:
        m = e.poll()
        if not m:
            break
        print("channel:", m)
        # a realtime host may report a late servo period; not this test's error
        if "Unexpected realtime delay" in m[1]:
            continue
        if m[0] in (linuxcnc.NML_ERROR, linuxcnc.OPERATOR_ERROR):
            error("reported: %s" % m[1].strip())

def wait_for(what, test, timeout=30):
    deadline = time.time() + timeout
    while time.time() < deadline:
        s.poll()
        if test():
            return True
        time.sleep(0.05)
    error("timed out waiting for %s" % what)
    return False

def settled():
    wait_for("the machine to stop",
             lambda: s.inpos and not hal.get_value("motion.jog-is-active")
             and hal.get_value("joint.0.vel-cmd") == 0
             and hal.get_value("axis.x.teleop-vel-cmd") == 0)

def slow_down(jjog, what):
    # FAST, then the same jog again at SLOW while it still runs
    c.jog(linuxcnc.JOG_CONTINUOUS, jjog, 0, FAST)
    time.sleep(0.5)
    c.jog(linuxcnc.JOG_CONTINUOUS, jjog, 0, SLOW)
    time.sleep(0.5)
    s.poll()
    v = abs(s.joint[0]["velocity"])
    print("%s: %.3f after the slow down" % (what, v))
    if abs(v - SLOW) > 0.01:
        error("%s runs at %.3f, not %.3f" % (what, v, SLOW))
    c.jog(linuxcnc.JOG_STOP, jjog, 0)
    settled()
    drain()

def step(jjog, what):
    # an incremental jog of 5, in the same direction as the others; the
    # position read from HAL, live like the speeds settled() waits on
    before = hal.get_value("joint.0.pos-cmd")
    c.jog(linuxcnc.JOG_INCREMENT, jjog, 0, FAST, 5)
    wait_for("%s to start" % what, lambda: hal.get_value("motion.jog-is-active"), timeout=5)
    settled()
    moved = hal.get_value("joint.0.pos-cmd") - before
    print("%s: an incremental jog of 5 moved %.9f" % (what, moved))
    if abs(moved - 5) > 1e-5:
        error("%s: an incremental jog of 5 moved %.9f" % (what, moved))
    drain()

def ends(joint, by):
    # an incremental jog that has to end at all, near enough to its target
    before = hal.get_value("joint.%d.pos-cmd" % joint)
    c.jog(linuxcnc.JOG_INCREMENT, True, joint, FAST, by)
    wait_for("joint %d to start" % joint, lambda: hal.get_value("motion.jog-is-active"), timeout=5)
    wait_for("the jog of joint %d by %g to end" % (joint, by),
             lambda: not hal.get_value("motion.jog-is-active"), timeout=10)
    moved = hal.get_value("joint.%d.pos-cmd" % joint) - before
    print("joint %d: an incremental jog of %g moved %.9f" % (joint, by, moved))
    if abs(moved - by) > 1e-5:
        error("joint %d: an incremental jog of %g moved %.9f" % (joint, by, moved))
    c.jog(linuxcnc.JOG_STOP, True, joint)
    settled()
    drain()

def leave(what, switch, mode):
    # let go of a world jog and leave teleop at once: the axis brakes first,
    # and wait_complete() returns with the new mode in
    c.jog(linuxcnc.JOG_CONTINUOUS, False, 0, FAST)
    wait_for("axis X at speed", lambda: hal.get_value("axis.x.teleop-vel-cmd") == FAST)
    c.jog(linuxcnc.JOG_STOP, False, 0)
    switch()
    c.wait_complete(30)
    s.poll()
    print("%s: motion mode %d" % (what, s.motion_mode))
    if s.motion_mode != mode:
        error("%s: motion mode %d, not %d" % (what, s.motion_mode, mode))
        wait_for(what, lambda: s.motion_mode == mode)
    settled()
    drain()

h = hal.component("test-ui")
h.ready()

c.state(linuxcnc.STATE_ESTOP_RESET)
c.state(linuxcnc.STATE_ON)
c.mode(linuxcnc.MODE_MANUAL)
c.wait_complete(30)
linuxcnc_util.LinuxCNC(command=c, status=s).home_all()
drain()

# a joint jog in free mode
c.teleop_enable(0)
c.wait_complete(30)
wait_for("free mode", lambda: s.motion_mode == linuxcnc.TRAJ_MODE_FREE)
slow_down(True, "joint 0")
step(True, "joint 0")
# from 0 at these limits, the S-curve planner never ended this one: it stood
# 2 um short of the end, still active
ends(1, 3.16)

# a world jog in teleop mode
c.teleop_enable(1)
c.wait_complete(30)
wait_for("teleop mode", lambda: s.motion_mode == linuxcnc.TRAJ_MODE_TELEOP)
slow_down(False, "axis X")
step(False, "axis X")
# up to the soft limit: it ends there, short of it by less than 1 nm
limit = float(ini.find("AXIS_Z", "MAX_LIMIT"))
c.jog(linuxcnc.JOG_CONTINUOUS, False, 2, FAST)
wait_for("axis Z to start", lambda: hal.get_value("motion.jog-is-active"), timeout=5)
# the joint follows the axis through the cubic, a few cycles later
wait_for("axis Z to end on its limit",
         lambda: not hal.get_value("motion.jog-is-active")
         and abs(limit - hal.get_value("joint.2.pos-cmd")) <= 1e-6, timeout=10)
print("axis Z: stopped %.3g from its limit" % (limit - hal.get_value("joint.2.pos-cmd")))
drain()

# out of teleop while the axis still brakes; the samples show a sudden stop
leave("teleop to joint mode", lambda: c.teleop_enable(0), linuxcnc.TRAJ_MODE_FREE)
c.teleop_enable(1)
c.wait_complete(30)
wait_for("teleop mode", lambda: s.motion_mode == linuxcnc.TRAJ_MODE_TELEOP)
leave("teleop to MDI", lambda: c.mode(linuxcnc.MODE_MDI), linuxcnc.TRAJ_MODE_COORD)

# every servo cycle: the speed comes down to SLOW within the acceleration
# limit, it does not drop at once; and every jog runs one way, so a speed
# the other way is a jog going back and forth over its end
time.sleep(0.5)
with open(LOG) as f:
    lines = f.read().split("\n")
samples = []
for line in lines[:-1]:
    v = line.split()
    if len(v) == 5:
        samples.append([float(x) for x in v[1:]])
print("%d samples" % len(samples))
for i, what in enumerate(("joint 0", "axis X")):
    vpeak = max(abs(v[i]) for v in samples) if samples else 0.0
    apeak = max((abs(samples[k][i] - samples[k - 1][i]) / SERVO
                 for k in range(1, len(samples))), default=0.0)
    jpeak = max((abs(samples[k][i] - 2 * samples[k - 1][i] + samples[k - 2][i]) / SERVO ** 2
                 for k in range(2, len(samples))), default=0.0)
    print("%s: velocity peak %.3f of %.3f, acceleration peak %.2f of %.2f, jerk peak %.0f"
          % (what, vpeak, FAST, apeak, ACC, jpeak))
    if vpeak > FAST * 1.001:
        error("%s ran at %.3f, over the %.3f asked" % (what, vpeak, FAST))
    if apeak > ACC * 1.001:
        error("%s accelerated at %.2f, over its limit of %.2f" % (what, apeak, ACC))
    if JERK and jpeak > JERK * 1.01:
        error("%s had a jerk of %.0f, over its limit of %.0f" % (what, jpeak, JERK))
    # the joint's own planner runs in free mode only
    back = sum(1 for v in samples if v[i] < 0 and (i == 1 or not v[2]))
    if back:
        error("%s ran backwards in %d servo cycles" % (what, back))
# in free mode joint.0.acc-cmd is the change of the speed; the S-curve planner
# gives the acceleration at the end of the cycle, not its mean
off = max((abs(b[3] - (b[0] - a[0]) / SERVO)
           for a, b in zip(samples, samples[1:]) if not a[2] and not b[2]), default=0.0)
print("joint 0: acc-cmd within %.3f of the change of the speed" % off)
if off > JERK * SERVO + 0.01:
    error("joint.0.acc-cmd is off by %.2f from the change of the speed" % off)
if not samples:
    error("no samples")
overruns = int(hal.get_value("sampler.0.overruns"))
if overruns:
    error("the sampler lost %d samples" % overruns)
if not errors:
    os.unlink(LOG)

print("Exiting with %d errors" % errors)
sys.exit(1 if errors else 0)
