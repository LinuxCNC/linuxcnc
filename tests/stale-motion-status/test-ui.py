#!/usr/bin/env python3

import linuxcnc
import hal

import time
import sys
import os

c = linuxcnc.command()
s = linuxcnc.stat()
e = linuxcnc.error_channel()

h = hal.component("test-ui")
h.newpin("finished", hal.Type.REAL, hal.Dir.IN)
h.ready()
os.system("halcmd source ./postgui.hal")

failures = []

def settle(what, done):
    """wait_complete() must not return before the command took effect;
    note it if it did, then wait for it so the rest still runs"""
    s.poll()
    if done():
        return
    failures.append("wait_complete() returned before " + what)
    start = time.time()
    while not done():
        if time.time() - start > 60:
            sys.stderr.write("timeout waiting for %s\n" % what)
            sys.exit(1)
        time.sleep(0.05)
        s.poll()

c.state(linuxcnc.STATE_ESTOP_RESET)
c.wait_complete(60)
# slow-controller: task is up, from now on the controller takes most of
# the servo period
if hal.component_exists("slowkins"):
    hal.set_p("slowkins.wait-ns", "700000")
c.state(linuxcnc.STATE_ON)
c.wait_complete(60)
settle("the machine was on", lambda: s.task_state == linuxcnc.STATE_ON)

# one joint at a time: a home command while another joint homes is refused
for joint in range(3):
    c.home(joint)
    start = time.time()
    while True:
        s.poll()
        if s.homed[joint] and not any(j["homing"] for j in s.joint[:3]):
            break
        if time.time() - start > 60:
            sys.stderr.write("timeout homing joint %d\n" % joint)
            sys.exit(1)
        time.sleep(0.05)

c.mode(linuxcnc.MODE_AUTO)
c.wait_complete(60)
settle("auto mode was on", lambda: s.task_mode == linuxcnc.MODE_AUTO
       and s.motion_mode == linuxcnc.TRAJ_MODE_COORD)

c.program_open('test.ngc')
c.auto(linuxcnc.AUTO_RUN, 0)

start = time.time()
while True:
    s.poll()
    if s.interp_state != linuxcnc.INTERP_IDLE:
        break
    if time.time() - start > 60:
        sys.stderr.write("timeout waiting for the program to start\n")
        sys.exit(1)
    time.sleep(0.001)

# slowkins busy waits most of a servo period, so a realtime host may
# report a late period; only the other errors count.
def error(err):
    if err and "Unexpected realtime delay" not in err[1]:
        errors.append(err[1])

errors = []
while True:
    err = e.poll()
    error(err)
    s.poll()
    if s.interp_state == linuxcnc.INTERP_IDLE:
        break
    if time.time() - start > 600:
        sys.stderr.write("timeout waiting for the program to finish\n")
        sys.exit(1)
    time.sleep(0.05)

# An MDI move: the interpreter must not read idle before the move is done.
c.mode(linuxcnc.MODE_MDI)
c.wait_complete(60)
for x in (1, 0, 1, 0):
    c.mdi("G0 X%d" % x)
    start = time.time()
    while True:
        s.poll()
        if s.interp_state == linuxcnc.INTERP_IDLE:
            break
        if time.time() - start > 60:
            sys.stderr.write("timeout waiting for the MDI move to finish\n")
            sys.exit(1)
        time.sleep(0.001)
    if abs(s.position[0] - x) > 1e-6:
        failures.append("interpreter idle with G0 X%d at X%.4f" % (x, s.position[0]))
        c.wait_complete(60)

err = e.poll()
while err:
    error(err)
    err = e.poll()

# slow-controller: a probe that ends without contact makes task abort, once.
# Once task has seen the probe fail and aborted, slowkins makes nearly every
# status read by task fail for a while, so its copy from before the abort,
# still in error, is all it has; it must not abort again on it, nor abort
# the move sent as soon as wait_complete() returns. on_abort.ngc counts the
# aborts in #4000.
def aborts():
    c.mdi("(debug,aborts #4000)")
    c.wait_complete(60)
    start = time.time()
    while True:
        err = e.poll()
        if err and err[1].startswith("aborts "):
            return int(float(err[1].split()[1]))
        if time.time() - start > 60:
            sys.stderr.write("timeout reading the abort count\n")
            sys.exit(1)
        time.sleep(0.01)

if hal.component_exists("slowkins"):
    c.mode(linuxcnc.MODE_MDI)
    c.wait_complete(60)
    settle("MDI mode was on", lambda: s.task_mode == linuxcnc.MODE_MDI)
    # The abort clears the motion error, so task shows RCS_ERROR for one
    # cycle only. wait_complete() must still return it, and failed_serial
    # must name the command.
    for n in range(3):
        c.mdi("G38.2 Z-0.01 F6")
        probe = c.serial
        if c.wait_complete(60) != linuxcnc.RCS_ERROR:
            failures.append("wait_complete() did not report probe %d without contact as failed" % n)
        s.poll()
        if s.failed_serial != probe:
            failures.append("failed_serial %d after probe %d, want %d" % (s.failed_serial, n, probe))
        c.mdi("G0 Z0")
        if c.wait_complete(60) != linuxcnc.RCS_DONE:
            failures.append("wait_complete() did not report the move after probe %d as done" % n)
        s.poll()
        if s.failed_serial != probe:
            failures.append("the move after probe %d changed failed_serial to %d" % (n, s.failed_serial))

    before = aborts()
    hal.set_p("slowkins.burst-ns", "995000")
    hal.set_p("slowkins.burst-delay", "20")
    hal.set_p("slowkins.burst-periods", "200")
    for n in range(5):
        c.mdi("G38.2 Z-0.01 F6")
        c.wait_complete(60)
        c.mdi("G0 Z0")
        c.wait_complete(60)
        start = time.time()
        while True:
            s.poll()
            if s.state == linuxcnc.RCS_DONE and s.interp_state == linuxcnc.INTERP_IDLE:
                break
            if time.time() - start > 60:
                sys.stderr.write("timeout waiting for the move after probe %d\n" % n)
                sys.exit(1)
            time.sleep(0.05)
        if abs(s.position[2]) > 1e-6:
            failures.append("the move after probe %d was lost, Z%.4f" % (n, s.position[2]))
            break
        count = aborts() - before
        if count != n + 1:
            failures.append("%d aborts after probe %d, want %d" % (count, n, n + 1))
            break
    hal.set_p("slowkins.burst-periods", "0")

for msg in failures + errors:
    sys.stderr.write("error: %s\n" % msg)
if h["finished"] != 1:
    sys.stderr.write("the program did not finish\n")
sys.exit(1 if failures or errors or h["finished"] != 1 else 0)
