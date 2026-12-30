#!/usr/bin/env python3

import linuxcnc
import os
import sys
import time

c = linuxcnc.command()
s = linuxcnc.stat()
e = linuxcnc.error_channel()

failures = []


def finish():
    for msg in failures:
        sys.stderr.write("error: " + msg + chr(10))
    sys.exit(1 if failures else 0)


def wait(what, done, timeout=60):
    start = time.time()
    while True:
        s.poll()
        if done():
            return
        if time.time() - start > timeout:
            failures.append("timeout waiting for " + what)
            finish()
        time.sleep(0.01)


def drain():
    errors = []
    while True:
        err = e.poll()
        if not err:
            return errors
        if "Unexpected realtime delay" not in err[1]:
            errors.append(err[1])


def start(lines, from_line=0):
    """home the axes to X0 Y0, then run a program of these lines"""
    c.mode(linuxcnc.MODE_MDI)
    c.wait_complete(60)
    c.mdi("G20 G90 G64 G80 G0 X0 Y0 Z0")
    c.wait_complete(60)
    wait("X0", lambda: abs(s.position[0]) < 1e-6 and abs(s.position[1]) < 1e-6)
    drain()
    with open("test.ngc", "w") as f:
        f.write("\n".join(lines) + "\n")
    c.mode(linuxcnc.MODE_AUTO)
    c.wait_complete(60)
    c.program_open("test.ngc")
    c.auto(linuxcnc.AUTO_RUN, from_line)


def check(name, lines, x, y=0, min_time=0, from_line=0):
    """run the lines: task must report an error and end with the interpreter
    idle, the spindle off and the machine at x, y"""
    start(lines, from_line)
    errors = []

    def reported():
        errors.extend(drain())
        return errors
    wait("the error of " + name, reported)
    reported_at = time.time()
    wait("the end of " + name,
         lambda: s.interp_state == linuxcnc.INTERP_IDLE)
    took = time.time() - reported_at
    if abs(s.position[0] - x) > 1e-6 or abs(s.position[1] - y) > 1e-6:
        failures.append("%s: ended at X%.4f Y%.4f, before X%g Y%g" % (
            name, s.position[0], s.position[1], x, y))
    # a move that should not run would start within a few servo periods
    idle_at = s.heartbeat
    wait("the servo thread", lambda: s.heartbeat >= idle_at + 10)
    if abs(s.position[0] - x) > 1e-6 or abs(s.position[1] - y) > 1e-6:
        failures.append("%s: at X%.4f Y%.4f, not X%g Y%g" % (
            name, s.position[0], s.position[1], x, y))
    if s.spindle[0]["enabled"]:
        failures.append("%s: the spindle is on" % name)
        c.abort()
        c.wait_complete(60)
    if took < min_time:
        failures.append("%s: ended %.2f s after the error, not %g s" % (
            name, took, min_time))


c.state(linuxcnc.STATE_ESTOP_RESET)
c.wait_complete(60)
c.state(linuxcnc.STATE_ON)
c.wait_complete(60)
for joint in range(3):
    c.home(joint)
    wait("joint %d to home" % joint, lambda: s.homed[joint]
         and not any(j["homing"] for j in s.joint[:3]))

read_error = "G4"
exec_error = "G83 X0 Y0 Z-1 R0 Q0"
# each directory runs this with its own kind of bad line
kind, bad = {
    "read": ("read", read_error),
    "exec": ("exec", exec_error),
    # its F word flushes the move canon holds back
    "exec-f-word": ("exec, F word", exec_error + " F20"),
    # nothing before the error flushes it
    "exec-arc": ("exec, arc", "G2 X9 Y0 I0.1 J0"),
}[os.path.basename(os.getcwd())]

# slow moves: an abort stops each joint first, a period for each, and a
# fast move is over before the abort gets to it
for name, good, x, y in (
        ("G0", ["G0 X1"], 1, 0),
        ("G1", ["G1 X0.25 F30"], 0.25, 0),
        # in line: canon holds both back as one move
        ("joined G1", ["G1 X0.1 F30", "G1 X0.25"], 0.25, 0),
        ("corner G1", ["G1 X0.25 F30", "G1 Y0.25"], 0.25, 0.25),
        ("dwell, G1", ["G4 P0.2", "G1 X0.25 F30"], 0.25, 0)):
    check(kind + " error after " + name,
          ["G20 G90 G64 P0.01", "M3 S100"] + good + [bad, "G0 X3", "M2"],
          x, y)
# the dwell runs to its end
check(kind + " error after a dwell",
      ["G20 G90", "M3 S100", "G0 X1", "G4 P0.5", bad, "G0 X3", "M2"],
      1, 0, min_time=0.25)
check(kind + " error, no move before it",
      ["G20 G90", "M3 S100", bad, "G0 X3", "M2"], 0)

if kind in ("read", "exec"):
    # Run from line 7: lines 1 to 6 are skipped, so the G1 canon holds back
    # when the error is found must not run.
    check(kind + " error in the lines skipped",
          ["G20 G90 G64 P0.01", "F300", "G1 X1", bad, "G4 P0", "G4 P0",
           "G0 X3", "M2"], 0, from_line=7)
    # the same in a subroutine, where task does not clear what is queued
    check(kind + " error in a subroutine skipped",
          ["o100 sub", bad, "o100 endsub", "G20 G90 G64 P0.01", "F300",
           "G1 X1", "o100 call", "G4 P0", "G4 P0", "G0 X3", "M2"],
          0, from_line=10)
    check(kind + " error after a move in a subroutine skipped",
          ["o100 sub", "G1 X1", bad, "o100 endsub", "G20 G90 G64 P0.01",
           "F300", "o100 call", "G4 P0", "G4 P0", "G0 X3", "M2"],
          0, from_line=10)
    check(kind + " error after a G0 in a subroutine skipped",
          ["o100 sub", "G0 X1", bad, "o100 endsub", "G20 G90 G64 P0.01",
           "F300", "o100 call", "G4 P0", "G4 P0", "G0 X3", "M2"],
          0, from_line=10)

    # in a file of its own, the line numbers are past the line to run from
    for name, move in (("G0", "G0 X1"), ("G1", "G1 X1 F300")):
        with open("isub.ngc", "w") as f:
            f.write("\n".join(["o<isub> sub"] + ["G4 P0"] * 20
                              + [move, bad, "o<isub> endsub", "M2"]) + "\n")
        check("%s error after %s in a file skipped" % (kind, name),
              ["G20 G90 G64 P0.01", "o<isub> call", "G4 P0", "G4 P0",
               "G0 X3", "M2"], 0, from_line=5)

if kind == "read":
    # The pending error goes with an abort: the next program runs to its end.
    start(["G20 G90", "G1 X1 F10", read_error, "M2"])
    wait("the move", lambda: s.position[0] > 0.05)
    c.abort()
    c.wait_complete(60)
    start(["G20 G90", "G1 X2 F300", "M2"])
    wait("X2", lambda: abs(s.position[0] - 2) < 1e-6)
    wait("the program", lambda: s.interp_state == linuxcnc.INTERP_IDLE)
    if abs(s.position[0] - 2) > 1e-6:
        failures.append("after an abort: at X%.4f, not X2" % s.position[0])
    failures += ["after an abort: " + err for err in drain()]

finish()
