#!/usr/bin/env python3

import linuxcnc
import hal

import math
import time
import sys
import subprocess
import os
import signal
import glob
import re


retval = 0

# the G52 set from MDI below survives the abort unless the INI clears it
ini = linuxcnc.ini(os.environ['INI_FILE_NAME'])
persist = int(ini.find('RS274NGC', 'DISABLE_G92_PERSISTENCE') or 0) == 0
g52 = 7.0 if persist else 0.0
print("DISABLE_G92_PERSISTENCE = %d" % (0 if persist else 1))

def wait_for(cond, what, timeout=30):
    end = time.time() + timeout
    while time.time() < end:
        s.poll()
        if cond():
            return
        time.sleep(0.01)
    print("timed out waiting for %s: motion_line %d read_line %d" % (what, s.motion_line, s.read_line))
    sys.exit(1)


c = linuxcnc.command()
s = linuxcnc.stat()
e = linuxcnc.error_channel()

# a realtime host may report a late servo period; not this test's error
def poll():
    while True:
        m = e.poll()
        if not m or "Unexpected realtime delay" not in m[1]:
            return m

c.state(linuxcnc.STATE_ESTOP_RESET)
c.state(linuxcnc.STATE_ON)

c.mode(linuxcnc.MODE_AUTO)
c.program_open('test.ngc')

c.mode(linuxcnc.MODE_MDI)
c.mdi('G10 L2 P1 X0 Y0 Z-4 (Set G54)')
c.mdi('G10 L2 P2 X0 Y0 Z-5 (Set G55)')
c.mdi('G10 L2 P3 X0 Y0 Z-6 (Set G56)')
c.mdi('G54 (Use G54)')
c.mdi('G0 X0 Y0 Z0 (Move to 0,0,0)')
c.mdi('G52 X7 (the offset the machine has when the program runs)')
c.wait_complete()

c.mode(linuxcnc.MODE_AUTO)
c.auto(linuxcnc.AUTO_RUN, 0)

# abort in the slow move, once the read ahead has passed the G52 X3;
# status counts lines from 0
lines = open('test.ngc').read().splitlines()
slow = [i for i, l in enumerate(lines) if l.startswith('G1 ')][0]
buster = [i for i, l in enumerate(lines) if l.startswith('M66')][0]
wait_for(lambda: s.motion_line == slow and s.read_line >= buster, "the slow move")

c.abort()

c.wait_complete()
s.poll()

# The program was aborted in g55; check
if not 550 in s.gcodes:
    print("Current coordinate system is G%d, not G55" % \
        ([i/10 for i in s.gcodes if i >= 540 and i < 600] + [None])[0])
    retval = 1
else:
    print("Current coordinate system is G55")

# MDI G0 takes us to the programmed location in G54
c.mode(linuxcnc.MODE_MDI)
c.mdi('G0 X0 Y0 Z0 (Move to 0,0,0)')
c.wait_complete()
s.poll()

if math.fabs(s.position[0] - g52) > 0.000001:
    print("'G0 X0 Y0 Z0' took us to X=%.6f, should be %g" % (s.position[0], g52))
    retval = 1

if math.fabs(s.position[1]) > 0.000001:
    print("'G0 X0 Y0 Z0' took us to Y=%.6f, should be 0" % s.position[1])
    retval = 1

if math.fabs(s.position[2] + 5) > 0.000001:
    print("'G0 X0 Y0 Z0' took us to Z=%.6f, should be -5" % s.position[2])
    retval = 1

c.mdi('(debug,G53+#5220 ?= G55; Z#5422 ?= Z0.0)')
c.wait_complete()
err = poll()
print(err)

s.poll()
if s.g5x_index != 2:
    print("status has wrong g5x index: %d (expected 2)" % s.g5x_index)
    retval = 1
else:
    print("status has correct g5x index:  2")

if math.fabs(s.g5x_offset[0]) > 0.000001:
    print("g5x_offset.x is %.6f, should be 0" % s.g5x_offset[0])
    retval = 1

if math.fabs(s.g5x_offset[1]) > 0.000001:
    print("g5x_offset.y is %.6f, should be 0" % s.g5x_offset[1])
    retval = 1

if math.fabs(s.g5x_offset[2] + 5) > 0.000001:
    print("g5x_offset.z is %.6f, should be -5" % s.g5x_offset[2])
    retval = 1

# the G52 X3 the read ahead reached never ran
if math.fabs(s.g92_offset[0] - g52) > 0.000001:
    print("g92_offset.x is %.6f, should be %g" % (s.g92_offset[0], g52))
    retval = 1

c.mdi('(debug,#5211)')
c.wait_complete()
err = poll()
if not err or math.fabs(float(err[1]) - g52) > 0.000001:
    print("#5211 is %s, should be %g" % (err and err[1], g52))
    retval = 1

if retval == 0:
    print("Everything ok!")

sys.exit(retval)

