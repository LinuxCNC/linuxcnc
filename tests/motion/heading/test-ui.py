#!/usr/bin/env python3

import linuxcnc
import linuxcnc_util
import hal

import time
import sys
import os
import math


INTERPTIMEOUT = 5   # Max 5 seconds to wait for the interpreter
GCODETIMEOUT  = 120  # Max 60 seconds for the gcode file to run12

#
# Sample checks
#
# Fields: line-number, motion-type, feedrate, arc-radius, arc-center-x,
#         arc-center-y, arc-center-z, heading, normal-heading, iscircle,
#         x-pos-fb, y-pos-fb
#
# A blended corner (G64) makes the tool turn while the heading pin still
# shows the heading of one segment, and a few samples after a segment change
# do not match either. A check therefore fails only when it misses on more
# than MAXMISSES samples in a row.
MAXMISSES = 20
RADIUS_TOL = 0.001    # machine units
ANGLE_TOL = 0.001     # degrees, for values computed from the same position
TRAVEL_TOL = 0.5      # degrees, heading against the direction of travel

nsamples = 0
lastsample = None
failed = False
misses = {}

def angle_diff(a, b):
    d = abs(a - b) % 360
    return 360 - d if d > 180 else d

def check(name, ok, message):
    """Count a miss of check name; return False once it misses too often."""
    if ok:
        misses[name] = 0
        return True
    misses[name] = misses.get(name, 0) + 1
    if misses[name] == MAXMISSES + 1:
        print("FAIL {} for more than {} samples: {}".format(name, MAXMISSES, message))
        return False
    return True

def check_arc(sample):
    """Radius, normal and tangent of a G2/G3 against the position."""
    motion_type = sample[1]
    expected_radius = sample[3]
    cx, cy = sample[4], sample[5]
    heading, normal_heading = sample[7], sample[8]
    x, y = sample[10], sample[11]

    ok = True
    actual_radius = math.hypot(x - cx, y - cy)
    ok &= check("radius", abs(actual_radius - expected_radius) <= RADIUS_TOL,
                "expected {}, got {:.6f}".format(expected_radius, actual_radius))

    # The normal points from the tool to the center
    angle_to_center = math.degrees(math.atan2(cy - y, cx - x))
    ok &= check("normal", angle_diff(angle_to_center, normal_heading) <= ANGLE_TOL,
                "expected {:.4f}, got {:.4f}".format(angle_to_center, normal_heading))

    # G2: heading is normal + 90, G3: heading is normal - 90
    tangent = normal_heading + (90 if motion_type == 20 else -90)
    ok &= check("tangent", angle_diff(tangent, heading) <= ANGLE_TOL,
                "G{} heading {:.4f}, normal {:.4f}".format(motion_type // 10, heading, normal_heading))
    return ok

def check_travel(sample1, sample2):
    """The heading against the direction between two positions."""
    dx = sample2[10] - sample1[10]
    dy = sample2[11] - sample1[11]
    if math.hypot(dx, dy) < 1e-9:
        return True  # no movement, no direction
    travel = math.degrees(math.atan2(dy, dx))
    return check("heading", angle_diff(travel, sample2[7]) <= TRAVEL_TOL,
                 "line {} G{}: heading {:.4f}, travel {:.4f}".format(
                     sample2[0], sample2[1] // 10, sample2[7], travel))

def parse_sample(sample):
    """Check one sample against the one before it. Return False on failure."""
    print("{:6d} {}".format(nsamples, sample))
    if sample[1] not in (0, 10, 20, 30):
        return True
    ok = True
    if sample[1] in (20, 30):
        ok &= check_arc(sample)
    if lastsample is not None:
        ok &= check_travel(lastsample, sample)
    return ok

#
# Sample collection routine
#
def read_sample():
    global nsamples, lastsample, failed
    sample = sampler.read()
    if None == sample:
        print("Error: read_sample() read None (readable={}, depth={})".format(sampler.readable, sampler.depth))
        sys.exit(1)
    if sample != lastsample and 0 != sample[0]: # Don't handle duplicates and non-gcode
        if not parse_sample(sample):
            print("Test Failed at sample", nsamples)
            failed = True
        nsamples += 1
        lastsample = sample

#
# Test the command line arguments. It should have a .ngc file we can read
#
ngcfile = None
# Crudely parse command like args to find: -ngc file
for i in range(1, len(sys.argv)-1):
    if "-ngc" == sys.argv[i]:
        ngcfile = sys.argv[i+1]
        break

if not ngcfile:
    print("Missing NGC-file; run with: test-ui.py -ngc ngcfile.ngc")
    sys.exit(1)

if not os.path.exists(ngcfile):
    print("NGC-file '{}' does not exist".format(ngcfile))
    sys.exit(1)

#
# Setup a hal component and connect to the sampler stream
#
h = hal.component("python-ui")
sampler = hal.stream(h, hal.sampler_base, "ssfffffffbff")
h.ready()

#
# connect to LinuxCNC
#

c = linuxcnc.command()
s = linuxcnc.stat()
e = linuxcnc.error_channel()

l = linuxcnc_util.LinuxCNC(command=c, status=s, error=e)
# Enable machine
c.state(linuxcnc.STATE_ESTOP_RESET)
c.state(linuxcnc.STATE_ON)

# Home all joints
c.home(-1)
c.wait_complete()
l.wait_for_home([1, 1, 1, 0, 0, 0, 0, 0, 0])

#
# Setup to run GCode program
#
c.mode(linuxcnc.MODE_AUTO)
c.program_open(ngcfile)

# Enable sampling
hal.set_p("sampler.0.enable", "1")

# Start the GCode
c.auto(linuxcnc.AUTO_RUN, 1)

# Wait for the interpreter to start running the program
start = time.time()
while time.time() - start < INTERPTIMEOUT:
    s.poll()
    if s.interp_state != linuxcnc.INTERP_IDLE:
        print("Interpreter active...")
        break
    time.sleep(0.01)
if s.interp_state == linuxcnc.INTERP_IDLE:
    print("Timed out starting interpreter")
    sys.exit(1)

#
# Loop until the program finishes while collecting data
#
start = time.time()
s.poll()
while s.interp_state != linuxcnc.INTERP_IDLE and time.time() - start < GCODETIMEOUT:
    # Continuously drain the sampler buffer
    while sampler.readable:
        read_sample()
    time.sleep(0.01)
    s.poll()

if s.interp_state != linuxcnc.INTERP_IDLE:
    print("Timed out running the GCode program")
    sys.exit(1)

# Disable the sampler
hal.set_p("sampler.0.enable", "0")

# Give RT time to finalize the last sample(s)
time.sleep(0.01)

# Drain any remaining samples
while sampler.readable:
    read_sample()
if failed:
    sys.exit(1)
print("{} samples checked".format(nsamples))
sys.exit(0)

