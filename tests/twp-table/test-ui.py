#!/usr/bin/env python3
# G53.1 P1 and P2 on the xyzac-trt sim: see README.

import linuxcnc
import linuxcnc_util
import sys
import os
import time
import math

JOINTS = 5
A, C = 3, 4

c = linuxcnc.command()
s = linuxcnc.stat()
e = linuxcnc.error_channel()

c.state(linuxcnc.STATE_ESTOP_RESET)
c.state(linuxcnc.STATE_ON)
linuxcnc_util.LinuxCNC(command=c, status=s).home_all()
c.mode(linuxcnc.MODE_MDI)

errors = 0

def error(msg):
    global errors
    errors += 1
    print("*** ERROR " + msg)

# a realtime host may report a late servo period; not this test's error
def poll():
    while True:
        m = e.poll()
        if not m or "Unexpected realtime delay" not in m[1]:
            return m

def drain():
    while True:
        m = poll()
        if not m:
            return
        print("channel:", m)
        if m[0] in (linuxcnc.NML_ERROR, linuxcnc.OPERATOR_ERROR):
            error("reported: %s" % m[1])

# what c.wait_complete() waits for, task done with the last command sent,
# looked at every 2 ms rather than every 10: a step of several commands
# pays that wait on each
def done(timeout=60):
    deadline = time.time() + timeout
    while time.time() < deadline:
        s.poll()
        if s.echo_serial_number >= c.serial and s.state != linuxcnc.RCS_EXEC:
            return
        time.sleep(0.002)
    error("timed out waiting for task")

# the move has ended when task has nothing left to run and motion is at
# rest; in position with an empty queue alone is also true before task has
# sent the move on.  Status is a copy task writes once a cycle, so it only
# counts from a copy written two task cycles after the command, and the
# joints only count as still over two copies a servo cycle or more apart
def settled():
    deadline = time.time() + 60
    s.poll()
    beat = s.taskbeat + 2
    last = None
    last_hb = None
    while time.time() < deadline:
        s.poll()
        if s.taskbeat >= beat:
            now = [s.joint_position[i] for i in range(JOINTS)]
            if (s.interp_state == linuxcnc.INTERP_IDLE and s.inpos and not s.queue
                    and now == last and s.heartbeat != last_hb):
                return now
            last = now
            last_hb = s.heartbeat
        time.sleep(0.002)
    error("timed out waiting for the move")
    return last

def mdi(*cmds):
    for cmd in cmds:
        c.mdi(cmd)
        done()
    j = settled()
    drain()
    return j

# the tool axis in the work frame, conventional-directions 0: the table
# turns C then A, so the tool is Rz(-C) Rx(-A) along Z seen from the part
def tool_axis(j):
    a, cc = math.radians(j[A]), math.radians(j[C])
    return (math.sin(cc)*math.sin(a), math.cos(cc)*math.sin(a), math.cos(a))

# the plane's Z for G68.2 I J with K0, Euler Z X Z
def normal(i, j):
    i, j = math.radians(i), math.radians(j)
    return (math.sin(i)*math.sin(j), -math.cos(i)*math.sin(j), math.cos(j))

def angle(u, v):
    return math.degrees(math.acos(max(-1.0, min(1.0, sum(p*q for p, q in zip(u, v))))))

def travel(j, start):
    return abs(j[A] - start[0]) + abs(j[C] - start[1])

mdi("G12.1 P1", "G0 X0 Y0 Z60 A0 C0")

# Each case starts the rotaries where it says, with one joint-space move to
# the slides: G53.1 chooses its pose from the rotaries alone, and a G0 of
# the tip would swing the slides around the table's pivot to get there.
START = "G69 G53.5 G0 X0 Y0 Z60 A%g C%g"

# twp-table-one-sided: A tilts one way only, its [AXIS_A] travel 0 to 100 while
# [JOINT_3] runs on to 9999, so a pose turned whole turns along to fit the
# joint must still fit the axis: each side plane goes to A90, C carrying it
one_sided = linuxcnc.ini(os.environ["INI_FILE_NAME"]).find("AXIS_A", "MIN_LIMIT") == "0"
if one_sided:
    for i in (0, 90, -90, 180):
        mdi(START % (0, 0), "G68.2 X0 Y0 Z0 I%g J90 K0" % i)
        j = mdi("G53.1")
        off = angle(tool_axis(j), normal(i, 90))
        if off > 1e-6 or abs(j[A] - 90.0) > 1e-6:
            error("G53.1 on I%g J90 went to A%.3f C%.3f, %.6f degrees off the normal"
                  % (i, j[A], j[C], off))
        print("I%g J90 G53.1 on the one-sided A: A%.3f C%.3f" % (i, j[A], j[C]))

# a plane in general position, one with J negative, which flips the sign of
# the A that reaches it, and one whose C sits near the +-180 wrap
planes = [] if one_sided else [(60, 30), (45, -30), (150, 20)]
starts = [(0, 0), (-40, 200), (40, -100)]
for i, jj in planes:
    poses = {}
    for word, sign in (("", 0), ("P1", 1), ("P2", -1)):
        landed = poses[word] = []
        for start in starts:
            mdi(START % start, "G68.2 X0 Y0 Z0 I%g J%g K0" % (i, jj))
            j = mdi("G53.1 %s" % word)
            off = angle(tool_axis(j), normal(i, jj))
            if off > 1e-6:
                error("G53.1 %s on I%g J%g from A%g C%g left the tool %.6f degrees off the normal"
                      % (word, i, jj, start[0], start[1], off))
            if sign and j[A] * sign <= 0:
                error("G53.1 %s on I%g J%g from A%g C%g put A at %.4f"
                      % (word, i, jj, start[0], start[1], j[A]))
            landed.append(j)
        if sign:
            # one pose, C on whichever turn is nearest the start
            for j in landed[1:]:
                d = (j[C] - landed[0][C]) % 360.0
                if abs(j[A] - landed[0][A]) > 1e-6 or min(d, 360.0 - d) > 1e-6:
                    error("G53.1 %s on I%g J%g landed on different poses: %s and %s"
                          % (word, i, jj, landed[0], j))
        print("I%g J%g G53.1 %s: %s" % (i, jj, word,
              ", ".join("A%.3f C%.3f" % (j[A], j[C]) for j in landed)))
    # no P: the nearer of the two poses, by rotary travel, against the
    # other one P1 or P2 gave from the same start
    for j, start, p1, p2 in zip(poses[""], starts, poses["P1"], poses["P2"]):
        other = p2 if j[A] > 0 else p1
        if travel(other, start) < travel(j, start) - 1e-6:
            error("G53.1 on I%g J%g from A%g C%g went to A%.3f C%.3f, A%.3f C%.3f is nearer"
                  % (i, jj, start[0], start[1], j[A], j[C], other[A], other[C]))

# the coordinate system's turn, G10 L2 I J K: Rz(K) Ry(J) Rx(I)
def turned(g, v):
    a, b, k = (math.radians(q) for q in g)
    x, y, z = v
    y, z = y*math.cos(a) - z*math.sin(a), y*math.sin(a) + z*math.cos(a)
    x, z = x*math.cos(b) + z*math.sin(b), z*math.cos(b) - x*math.sin(b)
    return (x*math.cos(k) - y*math.sin(k), x*math.sin(k) + y*math.cos(k), z)

# after the turn, a move in the plane ends where the plane puts it; the
# last plane sits on a coordinate system turned about X, Y and Z, which
# turns the plane with it
turns = () if one_sided else ((60, 30, "P1", (0, 0, 0)), (60, 30, "P2", (0, 0, 0)),
                              (-90, 45, "P1", (20, -15, 30)))
for i, jj, word, g in turns:
    mdi("G69", "G0 X0 Y0 Z60 A0 C0", "G10 L2 P1 I%g J%g K%g" % g, "G54",
        "G68.2 X0 Y0 Z0 I%g J%g K0" % (i, jj),
        "G53.1 %s" % word, "G0 X10 Y5 Z20", "G1 X-10 F60000")
    s.poll()
    off = angle(tool_axis(s.joint_position), turned(g, normal(i, jj)))
    if off > 1e-6:
        error("G53.1 %s on I%g J%g on a system turned %s left the tool %.6f degrees off the normal"
              % (word, i, jj, g, off))
    ri, rj = math.radians(i), math.radians(jj)
    px, py, pz = -10.0, 5.0, 20.0
    y1 = py*math.cos(rj) - pz*math.sin(rj)
    z1 = py*math.sin(rj) + pz*math.cos(rj)
    want = turned(g, (px*math.cos(ri) - y1*math.sin(ri), px*math.sin(ri) + y1*math.cos(ri), z1))
    got = s.position[:3]
    if max(abs(p - q) for p, q in zip(got, want)) > 1e-6:
        error("after G53.1 %s on I%g J%g on a system turned %s the tip is at %s, the plane puts it at %s"
              % (word, i, jj, g, got, want))
mdi("G69", "G10 L2 P1 I0 J0 K0")

mdi("G69", "G0 X0 Y0 Z60 A0 C0")

for f in ("sim.var", "sim.var.bak"):
    try:
        os.unlink(f)
    except OSError:
        pass

print("Exiting with %d errors" % errors)
sys.exit(1 if errors else 0)
