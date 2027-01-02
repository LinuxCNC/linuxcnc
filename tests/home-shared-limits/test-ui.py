#!/usr/bin/env python3
# Joints 0 and 2 share one input for home and limit switches.  With
# HOME_IGNORE_LIMITS and HOME_IS_SHARED on both, homing one joint must
# not trip the other's limit; once homed the limits are live again.

import linuxcnc
import hal

import subprocess
import sys
import time

failures = []


def fail(msg):
    print("FAIL " + msg)
    failures.append(msg)


def wait_for(cond, timeout):
    t0 = time.time()
    while time.time() - t0 < timeout:
        s.poll()
        if cond():
            return True
        time.sleep(0.01)
    s.poll()
    return cond()


# a realtime host may report a late servo period; not this test's error
def poll():
    while True:
        m = e.poll()
        if not m or "Unexpected realtime delay" not in m[1]:
            return m


def errors():
    out = []
    while True:
        m = poll()
        if not m:
            return out
        print("linuxcnc error: %s" % m[1])
        out.append(m[1])


def sets(name, value):
    subprocess.run(["halcmd", "sets", name, str(value)], check=True)


def home(joint, joints, label):
    errors()
    c.teleop_enable(0)
    c.wait_complete()
    c.home(joint)
    c.wait_complete()
    ok = wait_for(lambda: all(s.homed[j] for j in joints)
                  and not any(s.joint[j]["homing"] for j in joints)
                  or s.task_state != linuxcnc.STATE_ON, 30.0)
    msgs = errors()
    if not ok or s.task_state != linuxcnc.STATE_ON or msgs:
        fail("%s: homed=%s on=%s" % (label, s.homed[:3], s.task_state == linuxcnc.STATE_ON))
    else:
        print("%-24s homed" % label)


h = hal.component("test-ui")
h.ready()
c = linuxcnc.command()
s = linuxcnc.stat()
e = linuxcnc.error_channel()

c.state(linuxcnc.STATE_ESTOP_RESET)
c.wait_complete()
c.state(linuxcnc.STATE_ON)
c.wait_complete()
c.mode(linuxcnc.MODE_MANUAL)
c.wait_complete()

# Home all, joint 2 first then joint 0: each presses the switch while
# the other stands still.
home(-1, [0, 1, 2], "home all")

# A shared joint cannot join while another homes: Z would close the
# switch X is searching for.
errors()
sets("xswpos", -171)
c.teleop_enable(0)
c.wait_complete()
c.unhome(-1)
c.wait_complete()
c.home(0)
if not wait_for(lambda: s.joint[0]["homing"], 5.0):
    fail("shared join: joint 0 did not start")
c.home(2)
c.wait_complete()
wait_for(lambda: s.homed[0] and not s.joint[0]["homing"], 30.0)
msgs = errors()
if not any("Homing not possible" in m for m in msgs):
    fail("shared join: joint 2 not refused")
elif s.homed[2] or len(msgs) != 1 or not s.homed[0]:
    fail("shared join: homed=%s msgs=%s" % (s.homed[:3], msgs))
else:
    print("%-24s refused" % "shared join")
home(2, [0, 2], "home joint 2")

# Homed: the limit is live again.
errors()
sets("xswpos", 1)
if not wait_for(lambda: s.task_state != linuxcnc.STATE_ON, 5.0):
    fail("limit after homing: machine still on")
elif not any("limit switch error" in m for m in errors()):
    fail("limit after homing: no limit switch error")
else:
    print("%-24s tripped" % "limit after homing")

if failures:
    print("%d failure(s):" % len(failures))
    for msg in failures:
        print("    " + msg)
    sys.exit(1)
print("success")
sys.exit(0)
