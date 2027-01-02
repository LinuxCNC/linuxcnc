#!/usr/bin/env python3
#
# Tries the inhibit and jog stop pins with the overrides on and off, see README.
# The directory it runs in selects the cases.

import linuxcnc
import linuxcnc_util
import hal

import os
import sys
import time

FEED, SPINDLE = "motion.feed-inhibit", "spindle.0.inhibit"
Z_START = 5.0
Z_THREAD = -5.0      # bottom of the threads

failures = []


def check(what, cond, detail=""):
    print(("ok   " if cond else "FAIL ") + what + (": " + str(detail) if detail else ""))
    if not cond:
        failures.append(what)


def status():
    s.poll()
    return s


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


def wait_periods(n):
    """Let n servo periods pass, so that something wrong gets to move."""
    end = status().heartbeat + n
    wait_for("servo periods", lambda: status().heartbeat >= end)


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
    mdi("g21 g18 g90 g8 g94 g80", "m48", override, "m3 s1200", "g0 x10 z5")
    wait_for("spindle at speed", lambda: hal.get_value("spindle.0.at-speed"))


def inhibit_mid_thread(name, cmd, pin):
    """Raise the pin during a thread; it must be cut to the end at speed."""
    c.mdi(cmd)
    if not wait_for(name + " starts", lambda: zpos() < Z_START - 0.2):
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


def test_move():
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


def test_thread():
    for override in ("m48", "m49"):
        for pin in (FEED, SPINDLE):
            name = "{} {} ".format(override, pin)
            setup(override)
            inhibit_mid_thread(name + "G33", "g33 z-5 k1.5", pin)
            setup(override)
            inhibit_mid_thread(name + "G76", "g76 p1.5 z-5 i-1 j0.4 k0.8 r1 q0 h0 e0 l0", pin)
            # the retract is not part of the thread; the spindle stops after it
            if pin == SPINDLE:
                wait_for(name + "stops the spindle after a G76 pass", lambda: speed() == 0)
            else:
                wait_for(name + "holds the G76 retract",
                         lambda: hal.get_value("motion.current-vel") == 0)
                # the velocity is also zero for a moment at the corners of the pass
                wait_periods(600)
                check(name + "holds the G76 retract", zpos() < Z_THREAD + 0.05, zpos())

        # a pin that is up before the thread holds the thread
        for pin in (FEED, SPINDLE):
            setup(override)
            hal.set_p(pin, "1")
            if pin == SPINDLE:
                wait_for(override + " spindle stops", lambda: speed() == 0)
            c.mdi("g33 z-5 k1.5")
            # queued and held for 600 servo periods, 6 turns of the spindle
            wait_for(override + " G33 is queued", lambda: status().queue > 0)
            wait_periods(600)
            check("{} {} holds a G33 not started".format(override, pin),
                  abs(zpos() - Z_START) < 1e-6, zpos())
            hal.set_p(pin, "0")
            wait_for("{} G33 runs after {}".format(override, pin), lambda: zpos() < Z_THREAD + 0.05)


def test_tap():
    for override in ("m48", "m49"):
        for pin in (FEED, SPINDLE):
            name = "{} {} ".format(override, pin)
            for tap in ("g33.1 z-5 k1.5", "g17 g84 x10 y0 z-5 r5 f1800"):
                setup(override)
                inhibit_mid_thread(name + tap, tap, pin)
                # back out again, with the spindle in reverse
                if wait_for(name + tap + " reverses", lambda: speed() < 0):
                    wait_for(name + tap + " backs out", lambda: zpos() > 4.9)


def test_disable():
    c.mode(linuxcnc.MODE_MDI)
    c.wait_complete()
    mdi("m3 s1200")
    h["hold"] = True
    # not by MDI: c.mdi() would wait for the answer of the busy task
    c.mode(linuxcnc.MODE_AUTO)
    c.wait_complete()
    c.program_open("../hold.ngc")
    c.auto(linuxcnc.AUTO_RUN, 0)
    if wait_for("the sub runs", lambda: h["holding"] and hal.get_value("spindle.0.on")):
        hal.set_p("joint.0.pos-lim-sw-in", "1")
        wait_for("the limit switch stops the machine",
                 lambda: not hal.get_value("motion.motion-enabled"))
        if wait_for("the limit switch stops the spindle",
                    lambda: not hal.get_value("spindle.0.on"), 1):
            check("the limit switch stops the spindle",
                  speed() == 0 and hal.get_value("spindle.0.brake"))
        check("task is still busy", h["holding"])
    h["hold"] = False


c = linuxcnc.command()
s = linuxcnc.stat()
e = linuxcnc.error_channel()

h = hal.component("python-ui")
h.newpin("hold", hal.Type.BOOL, hal.Dir.OUT)
h.newpin("holding", hal.Type.BOOL, hal.Dir.IN)
h.ready()

l = linuxcnc_util.LinuxCNC(command=c, status=s, error=e)
c.state(linuxcnc.STATE_ESTOP_RESET)
c.state(linuxcnc.STATE_ON)
l.home_all()

{"move": test_move, "thread": test_thread, "tap": test_tap,
 "disable": test_disable}[os.path.basename(os.getcwd())]()

sys.exit(1 if failures else 0)
