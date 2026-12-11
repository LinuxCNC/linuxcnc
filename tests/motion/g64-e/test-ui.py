#!/usr/bin/env python3
# G64 P- E-: at a corner from X to a pure A turn, and back, every point of
# the blend stays within P of X or within E of A of one point of the path,
# under the trapezoidal planner and the S-curve one.

import linuxcnc
import linuxcnc_util
import hal
import os
import sys
import time

P, E = 0.001, 0.01
SLACK = 1e-9
here = os.path.dirname(os.path.abspath(__file__))

h = hal.component("python-ui")
sampler = hal.stream(h, hal.sampler_base, "ff")
h.ready()

c = linuxcnc.command()
s = linuxcnc.stat()
e = linuxcnc.error_channel()
l = linuxcnc_util.LinuxCNC(command=c, status=s, error=e)
c.state(linuxcnc.STATE_ESTOP_RESET)
c.state(linuxcnc.STATE_ON)
c.home(-1)
c.wait_complete()
l.wait_for_home([1, 1, 1, 1, 0, 0, 0, 0, 0])

# a realtime host may report a late servo period; not this test's error
def poll():
    while True:
        m = e.poll()
        if not m or "Unexpected realtime delay" not in m[1]:
            return m

samples = []
def drain():
    while sampler.readable:
        samples.append(sampler.read())

def wait(cond, what, timeout=30):
    end = time.time() + timeout
    while time.time() < end:
        drain()
        s.poll()
        if cond():
            return
        time.sleep(0.01)
    print("timed out waiting for %s" % what)
    sys.exit(1)

# each program picks its planner in its first line, with nothing queued
c.mode(linuxcnc.MODE_AUTO)
c.wait_complete()
runs = {}
for planner in ("corner-r0.ngc", "corner-r1.ngc"):
    del samples[:]
    hal.set_p("sampler.0.enable", "1")
    c.program_open(os.path.join(here, planner))
    c.auto(linuxcnc.AUTO_RUN, 1)
    wait(lambda: s.interp_state != linuxcnc.INTERP_IDLE, "%s to start" % planner)
    wait(lambda: s.interp_state == linuxcnc.INTERP_IDLE and s.queue == 0 and s.inpos,
         "%s to end" % planner)
    err = poll()
    if err:
        print("%s: %s" % (planner, err[1]))
        sys.exit(1)
    hal.set_p("sampler.0.enable", "0")
    drain()
    runs[planner] = list(samples)

# a point off both legs of the corner at (5, 0): A turned while X short of 5
failed = False
for planner, run in runs.items():
    worst, overlap = 0.0, 0
    for x, a in run:
        short, turned = 5.0 - x, abs(a)
        if short > SLACK and turned > SLACK:
            overlap += 1
            if short > P + SLACK and turned > E + SLACK:
                worst = max(worst, min(short / P, turned / E))
                print("%s: X %.6f A %.6f, %.6f off X and %.6f off A" % (planner, x, a, short, turned))
    print("%s: %d samples, %d in a blend at the corner" % (planner, len(run), overlap))
    if worst > 0.0:
        print("%s: the blend left both tolerances, by %.2f times" % (planner, worst))
        failed = True
    if overlap == 0:
        print("%s: no blend at the corner at all" % planner)
        failed = True
sys.exit(1 if failed else 0)
