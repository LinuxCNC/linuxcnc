#!/usr/bin/env python3
# A turn of the head under the tool centre point must not run a slide past
# its own limits: see README.
import hal
import linuxcnc
import linuxcnc_util
import os
import sys
import time

JOINTS = 6
LOG = "samples.log"
SERVO = 0.001

ini = linuxcnc.ini(os.environ["INI_FILE_NAME"])
LEAN = ini.find("KINS", "KINEMATICS").split()[0] == "leankins"
# the runs of the leaning head that test.sh makes of pole.ini: with the
# S-curve planner, with no blend arcs, and with C's travel short
SCURVE = int(ini.find("TRAJ", "PLANNER_TYPE") or 0) == 1
NOBLEND = (ini.find("TRAJ", "ARC_BLEND_ENABLE") or "1") == "0"
TRAVEL = float(ini.find("JOINT_4", "MAX_LIMIT")) < 1000
# and the run steered through the pole within [KINS] POLE_LIMIT
STEER = float(ini.find("KINS", "POLE_LIMIT") or 0) > 0
WHOLE = not (SCURVE or NOBLEND or TRAVEL or STEER)
VEL = [float(ini.find("JOINT_%d" % j, "MAX_VELOCITY")) for j in range(JOINTS)]
ACC = [float(ini.find("JOINT_%d" % j, "MAX_ACCELERATION")) for j in range(JOINTS)]

c = linuxcnc.command()
s = linuxcnc.stat()
e = linuxcnc.error_channel()

errors = 0

def error(what):
    global errors
    errors += 1
    print("*** ERROR %s" % what)

def joints():
    s.poll()
    return [s.joint_position[i] for i in range(JOINTS)]

def drain():
    said = []
    while True:
        m = e.poll()
        if not m:
            return said
        said.append(m)

def settled():
    deadline = time.time() + 60
    last = None
    while time.time() < deadline:
        now = joints()
        if s.inpos and not s.queue and now == last:
            return now
        last = now
        time.sleep(0.01)
    error("timed out waiting for the move")
    return last

def mdi(cmd):
    c.mdi(cmd)
    c.wait_complete(60)
    return settled()

def log_samples():
    with open(LOG) as f:
        lines = f.read().split("\n")
    out = []
    for line in lines[:-1]:
        v = line.split()
        if len(v) != 1 + 2 * JOINTS:
            continue
        v = [float(x) for x in v[1:]]
        out.append((v[:JOINTS], v[JOINTS:]))
    return out

c.state(linuxcnc.STATE_ESTOP_RESET)
c.state(linuxcnc.STATE_ON)
c.wait_complete(30)
linuxcnc_util.LinuxCNC(command=c, status=s).home_all()
c.mode(linuxcnc.MODE_MDI)
c.wait_complete(30)
drain()

def catch_up(where):
    # the log is block buffered: wait until it has caught up with the
    # machine at rest before marking where the next move starts in it
    deadline = time.time() + 10
    while True:
        samples = log_samples()
        if samples and max(abs(a - b) for a, b in zip(samples[-1][0], where)) < 2e-6:
            return len(samples)
        if time.time() > deadline:
            error("the sampler log did not catch up with the machine")
            return len(samples)
        time.sleep(0.02)

def program(path):
    # the whole file through the planner as one queue, the way a moves
    # behind one another are planned before the first has run
    c.mode(linuxcnc.MODE_AUTO)
    c.wait_complete(30)
    c.program_open(os.path.abspath(path))
    c.auto(linuxcnc.AUTO_RUN, 0)
    c.wait_complete(30)
    wait_for("%s to end" % path, lambda: s.interp_state == linuxcnc.INTERP_IDLE, 60)

def wait_for(what, done, timeout=30):
    deadline = time.time() + timeout
    while time.time() < deadline:
        s.poll()
        if done():
            return True
        time.sleep(0.005)
    error("timed out waiting for %s: line %d, interp %d, velocity %g, at %s"
          % (what, s.motion_line, s.interp_state, s.current_vel,
             " ".join("%.4f" % v for v in s.position[:6])))
    return False

def swing(cmd, n0, quiet=False, within=None, run=None):
    if run:
        run()
    elif cmd.endswith(".ngc"):
        program(cmd)
    else:
        c.mdi(cmd)
        c.wait_complete(60)
    end = settled()
    catch_up(end)
    said = drain()
    samples = log_samples()[n0:]
    for m in said:
        print("channel:", m)
    faults = [m for m in said if "following error" in m[1]]
    if faults:
        error("%s tripped a following error: %s" % (cmd, faults[0][1].strip()))
    if quiet and said:
        error("%s said: %s" % (cmd, said[0][1].strip()))
    s.poll()
    if s.task_state != linuxcnc.STATE_ON:
        error("the machine is not on after %s (task state %d)" % (cmd, s.task_state))
    # the commanded velocity and acceleration of every joint against its
    # own INI limit, every servo cycle; a joint over its limit is what the
    # drive could not follow.  A fault freezes the command in one cycle,
    # which is not an acceleration the planner asked for: the samples stop
    # at the last moving one
    last = max((k for k in range(len(samples)) if any(abs(v) > 0 for v in samples[k][1])), default=-1)
    samples = samples[:last + 1]
    print("%d samples through %s" % (len(samples), cmd))
    # how long the joints moved for, first motion to last, against a
    # bound well short of a crawl
    first = min((k for k in range(len(samples)) if any(abs(v) > 0 for v in samples[k][1])), default=0)
    took = len(samples[first:]) * SERVO
    print("%s took %.3f s" % (cmd, took))
    if within is not None and took > within:
        error("%s took %.3f s, more than %g" % (cmd, took, within))
    for j in range(JOINTS):
        vpeak = max(abs(v[j]) for p, v in samples) if samples else 0.0
        apeak = 0.0
        for k in range(1, len(samples)):
            apeak = max(apeak, abs(samples[k][1][j] - samples[k - 1][1][j]) / SERVO)
        print("joint %d: velocity peak %8.3f of %8.3f (%.2fx), acceleration peak %9.2f of %9.2f (%.2fx)"
              % (j, vpeak, VEL[j], vpeak / VEL[j], apeak, ACC[j], apeak / ACC[j]))
        if vpeak > VEL[j] * 1.001:
            error("joint %d was commanded at %.3f, over its limit of %.3f" % (j, vpeak, VEL[j]))
        if apeak > ACC[j] * 1.01:
            error("joint %d was commanded at %.2f, over its acceleration limit of %.2f" % (j, apeak, ACC[j]))
    return end

def tip_held(what):
    s.poll()
    after = list(s.position[:3])
    if max(abs(a - b) for a, b in zip(after, tip)) > 1e-3:
        error("the tip moved from %s to %s through %s" % (tip, after, what))

def expect_axes(what, b, cc):
    s.poll()
    if abs(s.position[4] - b) > 1e-6 or abs(s.position[5] - cc) > 1e-6:
        error("%s ended at B%.6f C%.6f, not B%.6f C%.6f" % (what, s.position[4], s.position[5], b, cc))

if LEAN:
    # the head leans: its pole, where C turns the tool about itself, is at
    # joint B0 and the vertical tool is joint B-0.2
    mdi("G12.1 P0")

if LEAN and WHOLE:
    # standing on the pole with C at 72, the vertical tool: the pose there
    # names no turn, the move away from it wants C at 0, and C has to get
    # there first, turned on the pole with the tool still
    start = mdi("G53.7 G0 J0=0 J1=0 J2=0 J3=0 J4=72 J5=0")
    s.poll()
    tip = list(s.position[:3])
    drain()
    end = swing("G0 B0 C0", catch_up(start), quiet=True)
    if abs(end[3] + 0.2) > 1e-6 or abs(end[4]) > 1e-6:
        error("the joints ended at B%.6f C%.6f, not B-0.2 C0" % (end[3], end[4]))
    expect_axes("G0 B0 C0", 0.0, 0.0)
    tip_held("G0 B0 C0")

    # past the pole 0.0035 degrees to its side: C swings half a turn over
    # a few thousandths of a degree of the move, and the head's own
    # solutions change sides there, ahead of the joints the planner
    # guessed it would end on
    start = mdi("G0 B-20 C1")
    s.poll()
    tip = list(s.position[:3])
    drain()
    end = swing("G0 B20 C1", catch_up(start), quiet=True, within=1)
    expect_axes("G0 B20 C1", 20.0, 1.0)
    tip_held("G0 B20 C1")

    # a program run backwards into a joint move stops at its end, which
    # cannot be run backwards, and runs on forwards from there
    mdi("G0 B0 C0")
    c.mode(linuxcnc.MODE_AUTO)
    c.wait_complete(30)
    c.program_open(os.path.abspath("reverse.ngc"))
    # the run is complete when the program is: not waited on here
    c.auto(linuxcnc.AUTO_RUN, 0)
    wait_for("the cut", lambda: abs(s.joint_position[3] - 10) < 1e-9 and s.current_vel > 0)
    x0 = s.position[0]
    wait_for("the cut to go 20", lambda: s.position[0] > x0 + 20)
    # none of these is complete before the program is: each is waited on
    # by what it does
    c.auto(linuxcnc.AUTO_PAUSE)
    wait_for("the pause", lambda: s.paused and s.current_vel == 0)
    c.auto(linuxcnc.AUTO_REVERSE)
    c.auto(linuxcnc.AUTO_RESUME)
    back = [None]
    def still_back():
        here = s.position[0]
        done = (s.current_vel == 0 and here < x0 and back[0] is not None
                and abs(here - back[0]) < 1e-9)
        back[0] = here
        return done
    wait_for("the cut run backwards", still_back)
    xb = s.position[0]
    print("ran backwards to X%.6f" % xb)
    c.auto(linuxcnc.AUTO_FORWARD)
    wait_for("reverse.ngc to end", lambda: s.interp_state == linuxcnc.INTERP_IDLE, 60)
    end = settled()
    catch_up(end)
    for m in drain():
        error("reverse.ngc said: %s" % m[1].strip())
    s.poll()
    if s.task_state != linuxcnc.STATE_ON:
        error("the machine is not on after reverse.ngc (task state %d)" % s.task_state)
    if abs(s.position[0] - 50 - xb) > 1e-6:
        error("ran backwards to X%.6f, not to the start of the cut, 50 short of X%.6f"
              % (xb, s.position[0]))
    c.mode(linuxcnc.MODE_MDI)
    c.wait_complete(30)

    # off the pole and back onto it, C turning as the move goes: on the
    # pole any C is the same pose, so the joints' C there says nothing of
    # how fast C turns along the move, and neither way crawls
    start = mdi("G53.7 G0 J3=0 J4=0")
    s.poll()
    tip = list(s.position[:3])
    drain()
    end = swing("G0 B-20 C90", catch_up(start), quiet=True, within=1)
    expect_axes("G0 B-20 C90", -20.0, 90.0)
    tip_held("G0 B-20 C90")
    end = swing("G0 B0.2 C0", catch_up(end), quiet=True, within=1)
    expect_axes("G0 B0.2 C0", 0.2, 0.0)
    tip_held("G0 B0.2 C0")

    # from just past the pole, where the move passes it a hair to the side
    # and C swings half a turn at once, and back to end there: the swing
    # is run by C's angle from where the move starts, or to where it ends
    start = mdi("G0 B0.2005 C0")
    drain()
    end = swing("G0 B-20 C90", catch_up(start), within=1)
    expect_axes("G0 B-20 C90 from beside the pole", -20.0, 90.0)
    tip_held("G0 B-20 C90 from beside the pole")
    end = swing("G0 B0.2005 C0", catch_up(end), within=1)
    expect_axes("G0 B0.2005 C0 to beside the pole", 0.2005, 0.0)
    tip_held("G0 B0.2005 C0 to beside the pole")

    # from beside the pole where C is already part of the way round its
    # swing, and back: the part of the swing there is, by C's angle
    start = mdi("G0 B0.2 C30")
    drain()
    end = swing("G0 B10 C120", catch_up(start), quiet=True, within=0.5)
    expect_axes("G0 B10 C120", 10.0, 120.0)
    tip_held("G0 B10 C120")
    end = swing("G0 B0.2 C30", catch_up(end), quiet=True, within=0.5)
    expect_axes("G0 B0.2 C30", 0.2, 30.0)
    tip_held("G0 B0.2 C30")

    # from 0.19 degrees past the pole, back past it 0.0003 degrees to its
    # side, closer than canon's samples along the move are apart: the move
    # is cut where it passes closest, so that C swings at its own limits
    # rather than at once
    start = mdi("G53.7 G0 J3=0.19 J4=0.15")
    drain()
    end = swing("G0 B-20 C0.15", catch_up(start), quiet=True, within=1)
    expect_axes("G0 B-20 C0.15 from 0.19 past the pole", -20.0, 0.15)

if LEAN and TRAVEL:
    # C's travel is 200 either way.  A pass beside the pole at B-0.2 C-180
    # with C turning half a turn along the move: joint C gets to -175,
    # swings back to 0 and ends at -87.  Motion solves each piece's end
    # from the joints the piece before it ended on, and of the two
    # solutions takes the nearer: the swing is cut so that no piece of it
    # turns C far enough for the nearer one to be the one that does not
    # swing, which goes on to -270 and has the move refused
    start = mdi("G0 B-5.2 C-90")
    s.poll()
    tip = list(s.position[:3])
    drain()
    end = swing("G0 B4.8 C-269.7", catch_up(start), quiet=True, within=2)
    expect_axes("G0 B4.8 C-269.7", 4.8, -269.7)
    tip_held("G0 B4.8 C-269.7")
    if abs(end[4] + 87.32) > 0.01:
        error("joint C ended at %.4f, not -87.32" % end[4])
    end = swing("G0 B-5.2 C-90", catch_up(end), quiet=True, within=2)
    expect_axes("G0 B-5.2 C-90", -5.2, -90.0)
    tip_held("G0 B-5.2 C-90")
    # far from the pole, C half a turn each way: the lean turns joint C a
    # hair more than half a turn, and motion, solving the end from the
    # start, would find the other way round, past C's travel
    start = mdi("G0 B-100 C-100")
    end = swing("G0 C80", catch_up(start), quiet=True)
    expect_axes("G0 C80", -100.0, 80.0)
    end = swing("G0 C-100", catch_up(end), quiet=True)
    expect_axes("G0 C-100", -100.0, -100.0)
    # C across 0 at a feed with the tool laid over to B-119.8000005, the
    # carriage lifted clear of its own travel: joint B gets to -120.0000005
    # halfway, past its travel by more than motion lets a command go, and
    # the move is refused before it starts
    mdi("G0 Z200")
    mdi("G0 B-119.8000005 C-5")
    c.mdi("G1 C5 F600")
    c.wait_complete(60)
    settled()
    said = drain()
    if not any("joint 3 past its limit" in m[1] for m in said):
        error("G1 C5 at B-119.8000005 was not refused: %s" % said)
    expect_axes("the refused G1 C5", -119.8000005, -5.0)

if LEAN and STEER:
    # POLE_LIMIT 0.005 degrees.  Past the pole 0.0005 degrees to its side
    # the move is steered through it: B and C go straight from joint to
    # joint, C turning a hair, the tool within 0.0005 degrees of where the
    # move points it, the tip on the line, and no swing to slow it
    start = mdi("G0 B-20 C0.15")
    s.poll()
    tip = list(s.position[:3])
    drain()
    n0 = catch_up(start)
    end = swing("G0 B20 C0.15", n0, quiet=True, within=0.35)
    expect_axes("G0 B20 C0.15 steered", 20.0, 0.15)
    tip_held("G0 B20 C0.15 steered")
    turned = max(abs(p[4] - start[4]) for p, v in log_samples()[n0:])
    print("joint C turned %.4f at most steered" % turned)
    if turned > 0.01:
        error("joint C turned %.4f through the steered pass" % turned)

    # the same pass on half circles of radius 5 in XY, back and out: the
    # chord past the pole is steered, and C turns no more than the arc
    # about it makes it, a tenth of a degree, not half a turn
    mdi("G91")
    for cmd, b in (("G2 X0 Y-10 I0 J-5 B-40 F6000", -20.0), ("G3 X0 Y10 I0 J5 B40 F6000", 20.0)):
        n0 = catch_up(end)
        c0 = end[4]
        end = swing(cmd, n0, quiet=True, within=0.5)
        expect_axes(cmd + " steered", b, 0.15)
        turned = max(abs(p[4] - c0) for p, v in log_samples()[n0:])
        print("joint C turned %.4f at most on the steered arc" % turned)
        if turned > 1:
            error("joint C turned %.4f through the steered arc %s" % (turned, cmd))
    mdi("G90")
    tip_held("the steered arcs")

    # 0.0105 degrees beside it is past the limit: C swings as without one
    start = mdi("G0 B-20 C3")
    drain()
    n0 = catch_up(start)
    end = swing("G0 B20 C3", n0, quiet=True, within=1)
    expect_axes("G0 B20 C3", 20.0, 3.0)
    turned = max(abs(p[4] - start[4]) for p, v in log_samples()[n0:])
    if turned < 90:
        error("joint C turned %.4f at most past the limit, not half a turn" % turned)

    # paused in the steered pass and resumed, and the same pass aborted
    # next to the pole: the machine stops on the steered joints.  The move
    # back from there passes the pole closer than canon's samples along it
    # are apart, and is cut where it passes closest, so that C swings at
    # its own limits rather than at once; each within the joints' limits
    for stop in ("pause", "abort"):
        start = mdi("G0 B-20 C0.15")
        drain()
        n0 = catch_up(start)
        def stopped():
            c.mode(linuxcnc.MODE_AUTO)
            c.wait_complete(30)
            c.program_open(os.path.abspath("steer.ngc"))
            # the run is complete when the program is: not waited on here
            c.auto(linuxcnc.AUTO_RUN, 0)
            # joint B at the pole, or just past it, from either side
            wait_for("B at the pole", lambda: s.joint_position[3] * start[3] <= 0
                     or abs(s.joint_position[3]) < 0.05, 30)
            if stop == "pause":
                c.auto(linuxcnc.AUTO_PAUSE)
                wait_for("the pause", lambda: s.paused and s.current_vel == 0)
                c.auto(linuxcnc.AUTO_RESUME)
                wait_for("steer.ngc to end", lambda: s.interp_state == linuxcnc.INTERP_IDLE, 30)
            else:
                c.abort()
                wait_for("the abort", lambda: s.interp_state == linuxcnc.INTERP_IDLE and s.current_vel == 0)
            c.mode(linuxcnc.MODE_MDI)
            c.wait_complete(30)
        end = swing("steer.ngc " + stop, n0, quiet=True, run=stopped)
        print("stopped with joints B%.6f C%.6f" % (end[3], end[4]))
        if stop == "abort" and abs(end[3]) > 1:
            error("aborted with joint B at %.4f, not next to the pole" % end[3])
        if stop == "pause":
            expect_axes("steer.ngc paused", 20.0, 0.15)
        elif abs(end[4] - start[4]) > 0.01:
            error("aborted with joint C at %.4f, %.4f from where it started" % (end[4], end[4] - start[4]))
        end = swing("G0 B-20 C0.15", catch_up(end), quiet=True, within=1)
        expect_axes("G0 B-20 C0.15 after the " + stop, -20.0, 0.15)
        tip_held("G0 B-20 C0.15 after the " + stop)

if LEAN and not TRAVEL and not STEER:
    # past the pole 0.0005 degrees to its side: C swings half a turn over
    # a few ten thousandths of a degree, and no joint may go faster than
    # it can for it; the swing is run by C's angle, at C's own limits.
    # The same with the S-curve planner, which says where it falls back to
    # the trapezoid, and with no blend arcs, where the pieces run on into
    # one another all the same
    start = mdi("G0 B-20 C0.15")
    s.poll()
    tip = list(s.position[:3])
    drain()
    end = swing("G0 B20 C0.15", catch_up(start), quiet=not SCURVE, within=1)
    expect_axes("G0 B20 C0.15", 20.0, 0.15)
    tip_held("G0 B20 C0.15")

    # back past it at a feed of 100 degrees a second: B reaches the feed
    # away from the pole and never passes it
    n0 = catch_up(end)
    end = swing("G1 B-20 C0.15 F6000", n0, quiet=not SCURVE, within=1.5)
    expect_axes("G1 B-20 C0.15 F6000", -20.0, 0.15)
    tip_held("G1 B-20 C0.15 F6000")
    fastest = max(abs(v[3]) for p, v in log_samples()[n0:])
    print("joint 3 went %.3f at most at F6000" % fastest)
    if fastest > 100.5 or fastest < 99:
        error("joint 3 went %.3f at most at a feed of 100" % fastest)

    # past it again with the tip moving 50 along X at 50 a second, and back
    mdi("G91")
    for cmd, b in (("G1 X50 B40 F3000", 20.0), ("G1 X-50 B-40 F3000", -20.0)):
        s.poll()
        x0 = s.position[0]
        end = swing(cmd, catch_up(end), quiet=not SCURVE, within=3)
        expect_axes(cmd, b, 0.15)
        s.poll()
        if abs(abs(s.position[0] - x0) - 50) > 1e-3 or max(abs(s.position[k] - tip[k]) for k in (1, 2)) > 1e-3:
            error("the tip went from X%.4f to %s through %s" % (x0, s.position[:3], cmd))
    # and on half circles of radius 5 in XY at a feed of 100 a second, out
    # and back: the arcs are cut like the lines, and the stretch past the
    # pole is a chord within a millionth of a millimetre of the arc
    for cmd, b in (("G3 X0 Y10 I0 J5 B40 F6000", 20.0), ("G2 X0 Y-10 I0 J-5 B-40 F6000", -20.0)):
        end = swing(cmd, catch_up(end), quiet=not SCURVE, within=1.5)
        expect_axes(cmd, b, 0.15)
    mdi("G90")
    tip_held("the passes along X and the arcs")

    # a short pass as a program at a fifth of its feed, paused while C
    # swings, run backwards part of the swing, paused again, run backwards
    # to where the pass starts and forwards to the end: the pieces hold
    # the joints to their limits whichever way they are run, and stopped
    # and started in
    def paused_pass():
        turned = lambda: abs(s.joint_position[4] - end[4])
        c.feedrate(0.2)
        c.mode(linuxcnc.MODE_AUTO)
        c.wait_complete(30)
        c.program_open(os.path.abspath("pass.ngc"))
        # the run is complete when the program is: not waited on here
        c.auto(linuxcnc.AUTO_RUN, 0)
        wait_for("C to swing", lambda: turned() > 45, 60)
        c.auto(linuxcnc.AUTO_PAUSE)
        wait_for("the pause", lambda: s.paused and s.current_vel == 0)
        print("paused with C turned %.3f" % turned())
        if turned() > 135:
            error("paused with C turned %.3f, past the swing" % turned())
        if SCURVE:
            # that planner does not run backwards
            c.auto(linuxcnc.AUTO_RESUME)
            wait_for("pass.ngc to end", lambda: s.interp_state == linuxcnc.INTERP_IDLE, 60)
            c.feedrate(1.0)
            c.mode(linuxcnc.MODE_MDI)
            c.wait_complete(30)
            return
        c.auto(linuxcnc.AUTO_REVERSE)
        c.auto(linuxcnc.AUTO_RESUME)
        wait_for("C to swing back", lambda: turned() < 20, 60)
        c.auto(linuxcnc.AUTO_PAUSE)
        wait_for("the pause run backwards", lambda: s.paused and s.current_vel == 0)
        print("paused again with C turned %.3f" % turned())
        c.auto(linuxcnc.AUTO_RESUME)
        t0 = time.time()
        wait_for("the pass run backwards to its start",
                 lambda: s.current_vel == 0 and max(abs(s.joint_position[j] - end[j]) for j in range(JOINTS)) < 1e-6, 60)
        took = time.time() - t0
        print("ran backwards to the start in %.3f s" % took)
        if took > 5:
            error("the pass took %.3f s to run backwards to its start" % took)
        c.auto(linuxcnc.AUTO_FORWARD)
        wait_for("pass.ngc to end", lambda: s.interp_state == linuxcnc.INTERP_IDLE, 60)
        c.feedrate(1.0)
        c.mode(linuxcnc.MODE_MDI)
        c.wait_complete(30)
    end = mdi("G0 B-2 C0.15")
    drain()
    end = swing("pass.ngc", catch_up(end), quiet=not SCURVE, run=paused_pass)
    expect_axes("pass.ngc", 2.0, 0.15)
    tip_held("pass.ngc")

if LEAN and WHOLE:
    # onto the pole from the side with C turning: there any C is the same
    # pose, and the C the joints arrive with is not the one the planner
    # guessed from the pose when it queued the joint move behind; that
    # move is planned again from the joints held as it starts, and keeps
    # the 2 s its feed asked for
    start = mdi("G0 B-20 C90")
    n0 = catch_up(start)
    end = swing("feed.ngc", n0, quiet=True)
    c.mode(linuxcnc.MODE_MDI)
    c.wait_complete(30)
    if abs(end[3] - 10) > 1e-6 or abs(end[4] - 90) > 1e-6:
        error("the joints ended at B%.6f C%.6f, not B10 C90" % (end[3], end[4]))
    # the joint move turns B and C alone, and starts in the cycle the line
    # onto the pole ends: it runs from the last sample the carriage moves in
    samples = log_samples()[n0:]
    last = max(k for k in range(len(samples)) if any(abs(v) > 0 for v in samples[k][1]))
    first = 1 + max(k for k in range(last + 1) if abs(samples[k][1][0]) > 0)
    took = (last - first + 1) * SERVO
    print("the joint move took %.3f s" % took)
    if took < 1.99 or took > 2.1:
        error("the joint move at G93 F30 took %.3f s, not 2" % took)
    # a joint move turning C two turns, then C 10 degrees on in the same
    # program: on from where the joint move left it, not from the turn of
    # C nearest where it started
    s.poll()
    mdi("#<_turn> = %d" % (360 * round((s.position[5] - s.joint_position[4]) / 360)))
    end = swing("turn.ngc", catch_up(end), quiet=True)
    c.mode(linuxcnc.MODE_MDI)
    c.wait_complete(30)
    if abs(end[4] - 730) > 1:
        error("joint C ended at %.4f, not 730" % end[4])
if not LEAN:
    # the tool centre point kinematics, the head laid over by a joint move so
    # that getting there cannot swing anything; the carriage at X-400 puts the
    # tip at X0, the centre of the half circle it is about to draw
    mdi("G12.1 P0")
    mdi("G53.7 G0 J0=-400 J1=0 J2=0 J3=90 J4=0 J5=0")
    start = joints()
    s.poll()
    tip = list(s.position[:3])
    print("start joints %s, tip %s" % (" ".join("%.3f" % v for v in start),
                                      " ".join("%.3f" % v for v in tip)))
    drain()
    # the swing: the tip holds, C turns half a revolution, the carriage follows
    # a half circle of radius 400 to keep the tip where it is
    end = swing("G0 C180", catch_up(start))
    if abs(end[4] - 180) > 1e-3:
        error("C ended at %.4f, not 180" % end[4])
    tip_held("G0 C180")

    # the same on an arc: the tip draws a full circle of radius 100 at a feed
    # it could keep on its own while C turns another revolution, so the
    # carriage rides the small circle and the big swing together
    end = swing("G17 G2 X0 Y0 I100 J0 C540 F40000", catch_up(end))
    if abs(end[4] - 540) > 1e-3:
        error("C ended at %.4f, not 540" % end[4])
    tip_held("the arc")

overruns = int(hal.get_value("sampler.0.overruns"))
if overruns:
    error("the sampler lost %d samples" % overruns)
if not errors:
    os.unlink(LOG)
print("Exiting with %d errors" % errors)
sys.exit(1 if errors else 0)
