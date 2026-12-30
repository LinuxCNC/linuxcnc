#!/usr/bin/env python3
#
# Runs sync.ngc with PLANNER_TYPE = 1 and samples Z against the spindle, and Y,
# then tries the inhibit pins, see README.

import linuxcnc
import linuxcnc_util
import hal

import os
import sys
import time

GCODETIMEOUT = 120   # Max seconds for the gcode program to run

PITCH = 1.5          # K word of the synchronized moves, mm/rev
JERK = 30000.0       # [TRAJ]MAX_LINEAR_JERK, mm/s^3
DT = 0.0005          # [EMCMOT]SERVO_PERIOD, s
VMAX = 500.0         # [AXIS_Y]MAX_VELOCITY, mm/s
AMAX = 1500.0        # [AXIS_Y]MAX_ACCELERATION, mm/s^2

# line numbers in sync.ngc
L_G1, L_G33, L_TAP = 5, 7, 9
L_Y = (13, 14, 15)   # short moves of Y, which has no MAX_JERK

# sampler field order, see sample.hal
LINE, REVS, ZPOS, YPOS = range(4)

VEL_RIPPLE_MAX = 1.0     # mm/s, Z velocity spread while tracking a steady spindle
TRACKING_MAX = 0.01      # mm, spread of Z against the spindle mid move
JERK_MARGIN = 3.0        # a trapezoidal G1 would exceed this by orders of magnitude
LIMIT_MARGIN = 1.05      # on the Y limits; master went 50x over them

failures = []


def check(what, cond, detail=""):
    print(("ok   " if cond else "FAIL ") + what + (": " + str(detail) if detail else ""))
    if not cond:
        failures.append(what)


def moving_part(data, line):
    """The samples of a motion line, without the rest after Z stopped."""
    part = [d for d in data if d[LINE] == line]
    while len(part) > 1 and part[-1][ZPOS] == part[-2][ZPOS]:
        part.pop()
    while len(part) > 1 and part[0][ZPOS] == part[1][ZPOS]:
        part.pop(0)
    return part


def velocity_ripple(part):
    """Spread of Z velocity in the middle of a move, averaged over 5 ms."""
    mid = part[len(part) // 4: -(len(part) // 4)]
    n = 10
    vel = [(mid[i + n][ZPOS] - mid[i][ZPOS]) / (n * DT) for i in range(len(mid) - n)]
    return max(vel) - min(vel)


def tracking_span(part):
    """Spread of Z against 'Z advances PITCH per revolution', mid move."""
    mid = part[len(part) // 4: -(len(part) // 4)]
    err = [m[ZPOS] + PITCH * m[REVS] for m in mid]
    return max(err) - min(err)


def max_jerk(part):
    z = [p[ZPOS] for p in part]
    return max(abs(z[i + 3] - 3 * z[i + 2] + 3 * z[i + 1] - z[i]) / DT ** 3
               for i in range(len(z) - 3))


ngcfile = None
for i in range(1, len(sys.argv) - 1):
    if sys.argv[i] == "-ngc":
        ngcfile = sys.argv[i + 1]
if not ngcfile or not os.path.exists(ngcfile):
    print("Missing NGC-file; run with: test-ui.py -ngc ngcfile.ngc")
    sys.exit(1)

h = hal.component("python-ui")
sampler = hal.stream(h, hal.sampler_base, "sfff")
h.ready()

c = linuxcnc.command()
s = linuxcnc.stat()
e = linuxcnc.error_channel()

l = linuxcnc_util.LinuxCNC(command=c, status=s, error=e)
c.state(linuxcnc.STATE_ESTOP_RESET)
c.state(linuxcnc.STATE_ON)
c.home(-1)
c.wait_complete()
l.wait_for_home([1, 1, 1, 0, 0, 0, 0, 0, 0])

c.mode(linuxcnc.MODE_AUTO)
c.program_open(ngcfile)
hal.set_p("sampler.0.enable", "1")
c.auto(linuxcnc.AUTO_RUN, 1)

samples = []
messages = []


def drain():
    while sampler.readable:
        samples.append(sampler.read())
    err = e.poll()
    if err:
        messages.append(err[1])


# wait for the program to leave idle first: on a busy machine it may not
# have started yet, and the loop below would end at once with no samples
start = time.time()
while True:
    drain()
    s.poll()
    if s.interp_state != linuxcnc.INTERP_IDLE:
        break
    if time.time() - start > GCODETIMEOUT:
        print("Timeout waiting for the program to start")
        sys.exit(1)
    time.sleep(0.005)

while True:
    drain()
    s.poll()
    if s.interp_state == linuxcnc.INTERP_IDLE and s.queue == 0:
        break
    if time.time() - start > GCODETIMEOUT:
        print("Timeout waiting for the program to finish")
        sys.exit(1)
    time.sleep(0.005)
time.sleep(0.2)
drain()
hal.set_p("sampler.0.enable", "0")

overruns = hal.get_value("sampler.0.overruns")
print("{} samples, overruns {}".format(len(samples), overruns))
for m in messages[:5]:
    print("message: " + m.strip())

# a dropped sample is a jump in Z between two samples, which the checks
# below would read as velocity ripple or jerk
check("no sampler overruns", overruns == 0, "{} overruns".format(overruns))

NO_JERK = "segment max jerk < 1"   # Y falls back to trapezoidal, as it should
check("no Ruckig limit errors", not any("invalid limits" in m for m in messages),
      "{} messages".format(len(messages)))
check("no other errors", all("invalid limits" in m or "realtime delay" in m or NO_JERK in m
                             for m in messages))

for name, line in (("G33", L_G33), ("G33.1", L_TAP)):
    part = moving_part(samples, line)
    if len(part) < 200:
        check(name + " ran", False, "{} samples".format(len(part)))
        continue
    # the line of a rigid tap also holds the reversal and the retract
    bottom = min(range(len(part)), key=lambda i: part[i][ZPOS])
    part = part[:bottom]
    ripple = velocity_ripple(part)
    check("{} Z velocity ripple < {} mm/s".format(name, VEL_RIPPLE_MAX),
          ripple < VEL_RIPPLE_MAX, "{:.3f} mm/s".format(ripple))
    span = tracking_span(part)
    check("{} Z tracks the spindle within {} mm".format(name, TRACKING_MAX),
          span < TRACKING_MAX, "{:.4f} mm".format(span))

part = moving_part(samples, L_G1)
if len(part) < 200:
    check("G1 ran", False, "{} samples".format(len(part)))
else:
    jerk = max_jerk(part)
    check("G1 is still jerk limited", jerk < JERK_MARGIN * JERK, "{:.0f} mm/s^3".format(jerk))

# Y has no jerk limit, so its segments run trapezoidal under PLANNER_TYPE = 1;
# the split into the next segment must not take an S-curve end from them
y = [d[YPOS] for d in samples if d[LINE] in L_Y]
if len(y) < 20:
    check("Y moves ran", False, "{} samples".format(len(y)))
else:
    vel = [(y[i + 1] - y[i]) / DT for i in range(len(y) - 1)]
    acc = [(vel[i + 1] - vel[i]) / DT for i in range(len(vel) - 1)]
    vmax = max(abs(v) for v in vel)
    amax = max(abs(a) for a in acc)
    check("Y velocity within its limit", vmax < LIMIT_MARGIN * VMAX, "{:.1f} mm/s".format(vmax))
    check("Y acceleration within its limit", amax < LIMIT_MARGIN * AMAX, "{:.0f} mm/s^2".format(amax))

# The inhibit pins, with the overrides on and off: they stop a plain move and the
# spindle, but a thread or a tap that has started is finished first.
FEED, SPINDLE = "motion.feed-inhibit", "spindle.0.inhibit"
Z_THREAD = -15.0


def zpos():
    return hal.get_value("joint.2.motor-pos-cmd")


def speed():
    return hal.get_value("spindle.0.speed-out")


def wait_for(what, cond, timeout=30):
    start = time.time()
    while not cond():
        if time.time() - start > timeout:
            check(what, False, "timeout, Z {:.3f} spindle {:.0f}".format(zpos(), speed()))
            return False
        time.sleep(0.002)
    return True


def mdi(*cmds):
    for cmd in cmds:
        c.mdi(cmd)
        c.wait_complete(30)


def setup(override):
    hal.set_p(FEED, "0")
    hal.set_p(SPINDLE, "0")
    c.abort()
    c.wait_complete()
    c.mode(linuxcnc.MODE_MDI)
    c.wait_complete()
    mdi("g21 g18 g90 g8 g94 g80", "m48", override, "m3 s600", "g0 x10 z5")
    wait_for("spindle at speed", lambda: hal.get_value("spindle.0.at-speed"))


def inhibit_mid_thread(name, cmd, pin):
    """Raise the pin during a thread; it must be cut to the end at speed."""
    c.mdi(cmd)
    if not wait_for(name + " starts", lambda: zpos() < 0):
        return
    hal.set_p(pin, "1")
    stopped = []

    def at_bottom():
        rpm = speed()
        if rpm == 0 and zpos() > Z_THREAD + 1:
            stopped.append(zpos())
        return stopped or zpos() < Z_THREAD + 0.05
    if wait_for(name + " reaches the bottom", at_bottom):
        check(name + " is finished", not stopped, stopped)


for override in ("m48", "m49", "m50 p0", "m51 p0"):
    setup(override)
    c.mdi("g1 z-400 f600")
    wait_for(override + " G1 starts", lambda: zpos() < 4)
    hal.set_p(FEED, "1")
    if wait_for(override + " feed-inhibit stops G1",
                lambda: hal.get_value("motion.current-vel") == 0):
        check(override + " feed-inhibit stops G1", zpos() > -399, zpos())
    hal.set_p(SPINDLE, "1")
    if wait_for(override + " inhibit stops the spindle", lambda: speed() == 0):
        check(override + " inhibit stops the spindle", True)

for override in ("m48", "m49"):
    for pin in (FEED, SPINDLE):
        name = "{} {} ".format(override, pin)
        setup(override)
        inhibit_mid_thread(name + "G33", "g33 z-15 k1.5", pin)
        setup(override)
        inhibit_mid_thread(name + "G76", "g76 p1.5 z-15 i-1 j0.4 k0.8 r1 q0 h0 e0 l0", pin)
        # the retract is not part of the thread; the spindle stops after it
        if pin == SPINDLE:
            wait_for(name + "stops the spindle after a G76 pass", lambda: speed() == 0)
        else:
            wait_for(name + "holds the G76 retract",
                     lambda: hal.get_value("motion.current-vel") == 0)
            check(name + "holds the G76 retract", zpos() < Z_THREAD + 0.05, zpos())
        for tap in ("g33.1 z-15 k1.5", "g17 g84 x10 y0 z-15 r5 f900"):
            setup(override)
            inhibit_mid_thread(name + tap, tap, pin)
            # back out again, with the spindle in reverse
            if wait_for(name + tap + " reverses", lambda: speed() < 0):
                wait_for(name + tap + " backs out", lambda: zpos() > 4.9)

    # a pin that is up before the thread holds the thread
    for pin in (FEED, SPINDLE):
        setup(override)
        hal.set_p(pin, "1")
        if pin == SPINDLE:
            wait_for(override + " spindle stops", lambda: speed() == 0)
        c.mdi("g33 z-15 k1.5")
        start = time.time()
        while time.time() - start < 1:
            if zpos() < 0:
                break
            time.sleep(0.002)
        check("{} {} holds a G33 not started".format(override, pin), zpos() > 0, zpos())
        hal.set_p(pin, "0")
        wait_for("{} G33 runs after {}".format(override, pin), lambda: zpos() < Z_THREAD + 0.05)

# G1 in feed per revolution right behind a thread is not a thread
setup("m48")
c.mode(linuxcnc.MODE_AUTO)
c.wait_complete()
c.program_open("g95.ngc")
c.auto(linuxcnc.AUTO_RUN, 0)
wait_for("G95 G1 starts", lambda: zpos() < -1)
hal.set_p(SPINDLE, "1")
if wait_for("inhibit stops the spindle in G95", lambda: speed() == 0):
    check("inhibit stops the spindle in G95", True)

# the jog stop pins, with the overrides on and off
for override in ("m48", "m49", "m51 p0"):
    for pin in ("motion.jog-stop", "motion.jog-stop-immediate"):
        name = "{} {} stops a jog".format(override, pin)
        setup(override)
        c.mode(linuxcnc.MODE_MANUAL)
        c.wait_complete()
        c.teleop_enable(1)
        c.wait_complete()
        c.jog(linuxcnc.JOG_CONTINUOUS, 0, 0, 20)
        if wait_for(name + ": jog starts", lambda: hal.get_value("joint.0.vel-cmd") > 19):
            hal.set_p(pin, "1")
            if wait_for(name, lambda: hal.get_value("joint.0.vel-cmd") == 0, 5):
                check(name, not hal.get_value("motion.jog-is-active"))
        hal.set_p(pin, "0")
        c.jog(linuxcnc.JOG_STOP, 0, 0)
        c.wait_complete()
setup("m48")

if failures:
    print("Test Failed")
    sys.exit(1)

print("Completed successfully")
sys.exit(0)
