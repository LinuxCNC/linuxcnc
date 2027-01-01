#!/usr/bin/env python3
#
# G33 synchronized to spindle 1 with no F word ever programmed, see README.

import linuxcnc
import linuxcnc_util
import hal

import sys
import time

TIMEOUT = 30         # seconds for one MDI line to finish

c = linuxcnc.command()
s = linuxcnc.stat()
e = linuxcnc.error_channel()
l = linuxcnc_util.LinuxCNC(command=c, status=s, error=e)


# a realtime host may report a late servo period; not this test's error
def poll():
    while True:
        m = e.poll()
        if not m or "Unexpected realtime delay" not in m[1]:
            return m


c.state(linuxcnc.STATE_ESTOP_RESET)
c.state(linuxcnc.STATE_ON)
c.home(-1)
c.wait_complete()
l.wait_for_home([1, 1, 1, 0, 0, 0, 0, 0, 0])

c.mode(linuxcnc.MODE_MDI)
c.wait_complete()


def mdi(cmd):
    c.mdi(cmd)
    c.wait_complete()
    end = time.time() + TIMEOUT
    while time.time() < end:
        s.poll()
        if s.interp_state == linuxcnc.INTERP_IDLE and s.queue == 0 and s.inpos:
            break
        time.sleep(0.01)
    else:
        print("FAIL: '{}' did not finish".format(cmd))
        sys.exit(1)
    err = poll()
    if err:
        print("FAIL: '{}' raised: {}".format(cmd, err[1].strip()))
        sys.exit(1)


for cmd in ("G21 G90", "M3 $1 S600", "G0 Z5"):
    mdi(cmd)

mdi("G33 Z-5 K1 $1")
s.poll()
z = s.position[2]
revs = hal.get_value("spindle.1.revs")
print("after G33 $1: Z={:.4f} spindle.1.revs={:.3f}".format(z, revs))
if abs(z + 5) > 1e-6:
    print("FAIL: G33 $1 with no F word ended at Z={:.4f}, expected -5".format(z))
    sys.exit(1)
# the index reset zeroes revs when the move starts; K1 over 10 mm is 10 revs
if revs < 10:
    print("FAIL: spindle 1 turned {:.3f} revs since the index, expected 10 or more".format(revs))
    sys.exit(1)

mdi("M5 $1")
print("Completed successfully")
sys.exit(0)
