#!/usr/bin/env python3
# G12.1 and G13.1 select a kinematics.  The interesting part is what
# happens to the block after the switch, so the program runs in AUTO,
# where the interpreter reads far ahead of the machine.
import hal
import linuxcnc
import linuxcnc_util
import os
import sys
import time

JOINTS = 6
CARRIED = (0, 1, 2, 3, 4)   # every joint except W, which is the one asked to move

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

def kins_type():
    return int(round(hal.get_value("motion.kins-type")))

# a realtime host may report a late servo period; not this test's error
def poll():
    while True:
        m = e.poll()
        if not m or "Unexpected realtime delay" not in m[1]:
            return m

def drain():
    said = []
    while True:
        m = poll()
        if not m:
            return said
        said.append(m)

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
            now = joints()
            if (s.interp_state == linuxcnc.INTERP_IDLE and s.inpos and not s.queue
                    and now == last and s.heartbeat != last_hb):
                return now
            last = now
            last_hb = s.heartbeat
        time.sleep(0.002)
    error("timed out waiting for the move")
    return last

def mdi(cmd):
    c.mdi(cmd)
    done(60)
    return settled()

c.state(linuxcnc.STATE_ESTOP_RESET)
c.state(linuxcnc.STATE_ON)
done(30)
linuxcnc_util.LinuxCNC(command=c, status=s).home_all()
# start in identity every run, the abort's G13.1 may or may not have run yet
c.mode(linuxcnc.MODE_MDI)
done(30)
mdi("G13.1")
c.mode(linuxcnc.MODE_AUTO)
done(30)
drain()

# ---- the program, and what the joints do while it runs -------------------

c.program_open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "test.ngc"))
done(30)
last = kins_type()
c.auto(linuxcnc.AUTO_RUN, 0)

said = []
at_switch = None
holding = False
strayed = [0.0] * JOINTS
w_reached = 0.0
deadline = time.time() + 60
while time.time() < deadline:
    s.poll()
    now = joints()
    k = kins_type()
    # the hold starts at the program's own switch to identity, at its pose
    if k != last:
        last = k
        if k == 1 and at_switch is None:
            at_switch = now
            holding = True
        else:
            holding = False
    # the joints are held over the first stretch in identity, the one the
    # W stroke runs in; later on the program applies a tool length in the
    # tilted pose, which moves the joints on purpose
    if holding:
        # only a sample with W out on its stroke counts: the lines after
        # it switch kinematics and apply a tool length in the tilted pose,
        # which moves the joints on purpose, and they can all be over
        # before the first sample that sees W back home
        if now[5] > 1e-6:
            for j in CARRIED:
                strayed[j] = max(strayed[j], abs(now[j] - at_switch[j]))
        w_reached = max(w_reached, now[5])
        # the stretch ends with W back home: a later switch to the primary
        # and back can be over between two samples, so do not wait to see it
        if w_reached > 10 - 1e-3 and abs(now[5]) < 1e-6:
            holding = False
    said += drain()
    if s.interp_state == linuxcnc.INTERP_IDLE and time.time() > deadline - 58:
        break
    time.sleep(0.02)
else:
    error("the program did not finish")

said += drain()

if at_switch is None:
    error("motion.kins-type never reported the selection")
else:
    print("at the switch     %s" % " ".join("%.4f" % v for v in at_switch))
    # a switch between two kinematics that agree would prove nothing;
    # the pose is the programmed one (10, 10, -5), the joints may not be
    if max(abs(at_switch[j] - v) for j, v in zip((0, 1, 2), (10, 10, -5))) < 1:
        error("the two kinematics agree in this pose, so the test is empty")
    for j in CARRIED:
        if strayed[j] > 1e-6:
            error("joint %d moved %.6f while only W was asked for" % (j, strayed[j]))
    if abs(w_reached - 10) > 1e-3:
        error("W reached %.6f, not the 10 the program asks for" % w_reached)
    print("W ran to %.4f, the other joints held to %.2e"
          % (w_reached, max(strayed[j] for j in CARRIED)))

# the G0 W0 ends on W0 although the switch after it comes as soon as motion
# reports the move done, while the joints are still a few servo cycles
# short of its end: a switch that read the pose there held W short
w_home = settled()[5]
if abs(w_home) > 1e-9:
    error("W stopped at %.9f, not on the 0 of the G0 W0 the switch came after" % w_home)
else:
    print("W came back to 0 before the switch")

# the program walks 0, 1, 0, 1 and the line after each selection reports
# what the interpreter holds and what motion runs; the pin read there is
# the check that the selection went through before the next line, which
# no sampler on this side could make (a selection undone on the next
# line holds for one servo period)
want = [0, 1, 0, 1]
reported = [m[1].strip() for m in said if m[1].strip().startswith("KINSTYPE=")]
want_reported = ["KINSTYPE=%d.000000 PIN=%d.000000" % (k, k) for k in want]
if reported != want_reported:
    error("the lines after the selections reported %s" % (reported,))
else:
    print("the lines after the selections reported %s" % " | ".join(reported))

# G43.4 switches to the primary kinematics (0) and applies the offset,
# G49 cancels both, and a plain G43 touches the offset only; a G49 that
# cancels a plain G43, or comes after the program selected a kinematics
# itself, leaves the selection alone
g434 = [m[1].strip() for m in said if m[1].strip().startswith("G434")]
want_g434 = ["G434 KINSTYPE=0.000000 PIN=0.000000 TLOZ=12.500000",
             "G434 KINSTYPE=1.000000 PIN=1.000000 TLOZ=0.000000",
             "G434 KINSTYPE=1.000000 PIN=1.000000 TLOZ=12.500000",
             "G434 KINSTYPE=0.000000 PIN=0.000000 TLOZ=0.000000",
             "G434 KINSTYPE=0.000000 PIN=0.000000 TLOZ=0.000000",
             "G434 KINSTYPE=0.000000 PIN=0.000000 TLOZ=12.500000",
             "G434 KINSTYPE=1.000000 PIN=1.000000 TLOZ=0.000000"]
if g434 != want_g434:
    error("G43.4/G49 reported %s" % (g434,))
else:
    print("G43.4 switched to primary with the offset, G49 cancelled both")

# ---- a tool length under a tilt keeps the joints ------------------------
#
# Motion hands the module the offset G43 puts in effect, with nothing
# netted.  The head is tilted, so the length lies along the tool axis
# instead of along Z: the point the joints stand on moves by the tilt
# term of the length, and the joints stay where they are.  The
# interpreter works out the same point ahead of motion, so a move to
# where it thinks the machine is goes nowhere.

import math
c.mode(linuxcnc.MODE_MDI)
done(30)
drain()

def pose():
    s.poll()
    return list(s.position[:3])

def tool_length_check(what, before_joints, before_pose, after_joints, after_pose, want):
    if max(abs(after_joints[j] - before_joints[j]) for j in range(JOINTS)) > 1e-6:
        error("%s moved the joints by %s" % (what,
              " ".join("%.4f" % (after_joints[j] - before_joints[j]) for j in range(JOINTS))))
    got = [after_pose[j] - before_pose[j] for j in (0, 1, 2)]
    if max(abs(g - w) for g, w in zip(got, want)) > 1e-3:
        error("%s moved the point by %s, not %s" % (what,
              " ".join("%.4f" % v for v in got), " ".join("%.4f" % v for v in want)))
    said = [m[1].strip() for m in drain() if m[0] in (linuxcnc.NML_ERROR, linuxcnc.OPERATOR_ERROR)]
    if said:
        error("%s raised %s" % (what, said))
    # the interpreter's point: a move of nothing from it goes nowhere
    mdi("G91")
    stayed = mdi("G0 X0 Y0 Z0")
    mdi("G90")
    if max(abs(stayed[j] - after_joints[j]) for j in range(JOINTS)) > 1e-6:
        error("after %s the interpreter has the point elsewhere: a move of nothing moved the joints by %s"
              % (what, " ".join("%.4f" % (stayed[j] - after_joints[j]) for j in range(JOINTS))))

mdi("G12.1 P0")
mdi("G0 X10 Y10 Z-5 B-22.5 C45")
mdi("G49")
errors_before = errors
before = mdi("G0 X10 Y10 Z-5")
before_pose = pose()
after = mdi("G43.4 H1")
pose_after = pose()
L = 12.5                                # tool 1 in tool.tbl
b, cc = math.radians(-22.5), math.radians(45)
# the length along the tool axis, less the length along Z the offset stands for
want = [L * math.sin(math.pi - b) * math.cos(cc),
        L * math.sin(math.pi - b) * math.sin(cc),
        L * (1 + math.cos(math.pi - b))]
tool_length_check("G43.4 in the tilted pose", before, before_pose, after, pose_after, want)
# G49 would drop to identity and hold the joints where they are; a zero
# offset without a switch takes the length back out
back = mdi("G43.1 Z0")
tool_length_check("a zero tool length", after, pose_after, back, pose(), [-w for w in want])
if errors == errors_before:
    print("a tool length under a tilt moved the point, not the joints")

# a point-to-point move ends on joints motion holds while the point
# stays; a tool length moves the point, and the joints are held on
errors_before = errors
p2p = mdi("G53.4 G0 X10 Y10 Z-5 B-22.5 C45")
p2p_pose = pose()
after = mdi("G43.1 Z%g" % L)
tool_length_check("a tool length after a point-to-point move", p2p, p2p_pose, after, pose(), want)
if errors == errors_before:
    print("a tool length after a point-to-point move keeps the joints too")

# An offset across the tool, a tool held off the spindle axis: its X and Y
# are the tool's own and lie along the tool's X and Y under the tilt.  The
# joints stay and the point moves by the offset less its turn into the tool
# frame; a move then puts the tip, the point the tool hangs from less the
# whole offset turned with the tool, on the point programmed.
errors_before = errors
sin_b, cos_b, sin_c, cos_c = math.sin(b), math.cos(b), math.sin(cc), math.cos(cc)
# 5axiskins' tool frame Rz(C) Ry(-B), its columns
tool_x = [cos_b * cos_c, cos_b * sin_c, sin_b]
tool_y = [-sin_c, cos_c, 0.0]
tool_z = [-sin_b * cos_c, -sin_b * sin_c, cos_b]
T = [4.0, 3.0, L]
turned = [T[0] * tool_x[a] + T[1] * tool_y[a] for a in range(3)]
standing_pose = pose()
across = mdi("G43.1 X4 Y3")
tool_length_check("an offset across the tool under the tilt", after, standing_pose, across, pose(),
                  [T[a] - turned[a] if a < 2 else -turned[a] for a in range(3)])
target = [20.0, 5.0, -10.0]
moved = mdi("G0 X%g Y%g Z%g" % tuple(target))
pivot = hal.get_value("5axiskins.pivot-length")
hangs = [moved[a] + pivot * ((a == 2) - tool_z[a]) for a in range(3)]
tip = [hangs[a] - turned[a] - T[2] * tool_z[a] for a in range(3)]
if max(abs(tip[a] - target[a]) for a in range(3)) > 1e-6:
    error("with an offset across the tool the tip is at %s, not %s"
          % (" ".join("%.4f" % v for v in tip), " ".join("%.4f" % v for v in target)))
here = pose()
back = mdi("G43.1 X0 Y0")
tool_length_check("taking the offset across the tool out", moved, here, back, pose(),
                  [turned[a] - T[a] if a < 2 else turned[a] for a in range(3)])
if errors == errors_before:
    print("an offset across the tool turns with the tool")
mdi("G43.1 Z0")
mdi("G49")

# ---- G43.5: the tool axis as a vector ------------------------------------
#
# Under G43.5 a G0 or G1 line gives the direction of the tool axis as I J K
# and the interpreter finds the rotaries.  The head's tool axis at B, C is
# (-sin B cos C, -sin B sin C, cos B), so the vector for the tilted pose
# above has to land on the joints and the point the rotary words reach.

def said_error(timeout=5):
    # the error can reach the channel after the command reports done
    deadline = time.time() + timeout
    while time.time() < deadline:
        m = e.poll()
        if m and m[0] in (linuxcnc.NML_ERROR, linuxcnc.OPERATOR_ERROR):
            return m
        if not m:
            time.sleep(0.01)
    return None

def refused(cmd, needle):
    drain()
    c.mdi(cmd)
    done(30)
    m = said_error()
    if not m:
        error("%s was accepted" % cmd)
    elif needle not in m[1]:
        error("%s said %r, nothing about %r" % (cmd, m[1].strip(), needle))
    else:
        print("refused as expected: %s" % m[1].strip())
    drain()

errors_before = errors
mdi("G12.1 P0")
mdi("G0 X0 Y0 Z0 B0 C0")
mdi("G43.5 H1")
s.poll()
if 435 not in s.gcodes:
    error("G43.5 is not among the active G-codes %s" % (s.gcodes,))
by_words = mdi("G0 X10 Y10 Z-5 B-22.5 C45")
by_words_pose = pose()
mdi("G0 X0 Y0 Z0 B0 C0")
vec = (-math.sin(b) * math.cos(cc), -math.sin(b) * math.sin(cc), math.cos(b))
by_vector = mdi("G0 X10 Y10 Z-5 I%.9f J%.9f K%.9f" % vec)
if max(abs(by_vector[j] - by_words[j]) for j in range(JOINTS)) > 1e-5:
    error("the vector put the joints at %s, the rotary words at %s"
          % (" ".join("%.4f" % v for v in by_vector), " ".join("%.4f" % v for v in by_words)))
if max(abs(p - q) for p, q in zip(pose(), by_words_pose)) > 1e-5:
    error("the vector put the point at %s, the rotary words at %s"
          % (" ".join("%.4f" % v for v in pose()), " ".join("%.4f" % v for v in by_words_pose)))
# a direction is not incremental
mdi("G91")
held = mdi("G1 X0 I%.9f J%.9f K%.9f F1000" % vec)
mdi("G90")
if max(abs(held[j] - by_vector[j]) for j in range(JOINTS)) > 1e-6:
    error("the same vector under G91 moved the joints by %s"
          % " ".join("%.4f" % (held[j] - by_vector[j]) for j in range(JOINTS)))
# the pole: the tool vertical leaves C where it is, and the point stays
pole = mdi("G0 K1")
if abs(pole[3]) > 1e-6 or abs(pole[4] - 45) > 1e-3:
    error("the tool vertical put B, C at %.4f, %.4f, not 0, 45" % (pole[3], pole[4]))
if max(abs(p - q) for p, q in zip(pose()[:3], by_words_pose[:3])) > 1e-5:
    error("the tool vertical moved the point to %s" % " ".join("%.4f" % v for v in pose()))
# a rotary offset renames the angles, the direction is the same: the same
# joints, called something else by the program
mdi("G10 L2 P1 C30")
mdi("G0 X0 Y0 Z0 B0 C0")
offset = mdi("G0 X10 Y10 Z-5 I%.9f J%.9f K%.9f" % vec)
mdi("G10 L2 P1 C0")
if max(abs(offset[j] - by_words[j]) for j in range(JOINTS)) > 1e-5:
    error("under a C offset the vector put the joints at %s, not %s"
          % (" ".join("%.4f" % v for v in offset), " ".join("%.4f" % v for v in by_words)))
if errors == errors_before:
    print("G43.5 turned the tool along the vector, onto the joints the rotary words reach")
refused("G0 X0 K1 B5", "twice")
refused("G0 X0 I0 J0 K0", "zero")
mdi("G13.1")
refused("G0 X0 K1", "G12.1 first")
mdi("G43.4 H1")
refused("G0 X0 K1", "K word with no")
mdi("G43.5 H1")
mdi("G49")
refused("G0 X0 K1", "K word with no")

# ---- the axes that orient the tool ---------------------------------------
#
# 5axiskins turns the tool with a head: C with its axis fixed, B carried by
# it.  The interpreter finds them from the tool frame and names them by the
# joint map, as axis numbers; the identity type orients with nothing.  Under
# G43.5 a word of an axis that does not orient, W here, goes with a vector.

def param(name):
    drain()
    c.mdi("(debug,#<%s>)" % name)
    done(30)
    deadline = time.time() + 5
    while time.time() < deadline:
        m = e.poll()
        if not m:
            time.sleep(0.01)
            continue
        if m[0] == linuxcnc.OPERATOR_DISPLAY:
            return float(m[1])
    error("#<%s> gave no value" % name)
    return None

ORIENT = ("_kins_orient_1", "_kins_orient_2", "_kins_orient_3",
          "_kins_orient_1_head", "_kins_orient_2_head", "_kins_orient_3_head")
errors_before = errors
mdi("G12.1 P0")
got = [param(n) for n in ORIENT]
if got != [5, 4, -1, 1, 1, -1]:
    error("on the 5-axis type the orienting axes read %s, not C then B, both heads" % (got,))
mdi("G13.1")
got = [param(n) for n in ORIENT]
if got != [-1, -1, -1, -1, -1, -1]:
    error("on the identity type the orienting axes read %s, not none" % (got,))
mdi("G12.1 P0")
mdi("G0 X0 Y0 Z0 B0 C0 W0")
mdi("G43.5 H1")
with_w = mdi("G0 X0 Y0 Z0 K1 W2")
if abs(with_w[5] - 2) > 1e-6:
    error("a vector with a W word left W at %.4f, not 2" % with_w[5])
mdi("G0 W0")
mdi("G49")
said = drain()
if any(m[0] in (linuxcnc.NML_ERROR, linuxcnc.OPERATOR_ERROR) for m in said):
    error("the orienting axes section reported %s" % (said,))
elif errors == errors_before:
    print("the orienting axes are C then B, heads, and W goes along with a vector")

# ---- a negative kinematics number is refused -----------------------------

drain()
c.mdi("G12.1 P-1")
done(30)
m = poll()
if not m or m[0] not in (linuxcnc.NML_ERROR, linuxcnc.OPERATOR_ERROR):
    error("G12.1 P-1 was accepted")
elif "non-negative" not in m[1]:
    error("G12.1 P-1 said %r, which does not mention the P word" % m[1].strip())
else:
    print("refused as expected: %s" % m[1].strip())
drain()

# ---- a kinematics the module does not provide is refused at read time ----

c.mdi("G12.1 P7")
done(30)
m = poll()
if not m or m[0] not in (linuxcnc.NML_ERROR, linuxcnc.OPERATOR_ERROR):
    error("G12.1 P7 was accepted")
elif "does not name" not in m[1]:
    error("G12.1 P7 said %r, which does not name the problem" % m[1].strip())
else:
    print("refused as expected: %s" % m[1].strip())
drain()

# ---- G92, M6, G43 and G10 L20 while G43.4 or G43.5 is on ------------------
#
# Under TCP the current point is the tool tip with the length along the
# tilted tool: a G92 or G10 L20 would bake it into offsets that outlive the
# G49, and a tool change would move it, so they wait for the G49.  A new
# length from the table is G43.4 H, a plain G43 would end G43.4's hold on
# the kinematics.  G10 L2, G52 and G54 to G59 read no position, so they stay.
# The same tool length on a type the program selected itself is its own
# business.

def accepted(cmd):
    drain()
    mdi(cmd)
    said = [m for m in drain() if m[0] in (linuxcnc.NML_ERROR, linuxcnc.OPERATOR_ERROR)]
    if said:
        error("%s was refused: %s" % (cmd, said[0][1].strip()))

def refused_under(tcp, cmd, needle):
    # the refusal aborts, and this test's abort routine selects G13.1
    mdi(tcp + " H1")
    refused(cmd, needle)

errors_before = errors
mdi("G13.1")
mdi("G0 X0 Y0 Z0 B-20 C30 W0")
for cmd in ("G92 X1", "G92.1", "G92.2", "G92.3"):
    refused_under("G43.4", cmd, "while G43.4 is active, cancel it with G49 first")
refused_under("G43.4", "T1 M6", "Cannot change tools while G43.4")
refused_under("G43.4", "G43 H1", "change the tool length with G43.4 H-")
refused_under("G43.4", "G10 L20 P2 X1", "Cannot use G10 L20 while G43.4 is active")
mdi("G43.4 H1")
accepted("G43.4 H1")
# G43.1 and G43.2 change the values of the offset in effect: G43.4 still
# holds the kinematics, and G92 still waits for the G49
accepted("G43.1 Z1")
refused("G92 X1", "while G43.4 is active")
mdi("G43.4 H1")
accepted("G43.2 H1")
refused("G92 X1", "while G43.4 is active")
mdi("G43.4 H1")
accepted("G10 L2 P2 X1")
accepted("G10 L2 P2 X0")
accepted("G52 X1")
accepted("G52 X0")
accepted("G55")
s.poll()
if s.g5x_index != 2:
    error("G55 under G43.4 left G%d" % (53 + s.g5x_index))
accepted("G54")
refused_under("G43.5", "G92 X1", "while G43.5 is active")
refused_under("G43.5", "T1 M6", "while G43.5 is active")
refused_under("G43.5", "G43 H1", "change the tool length with G43.5 H-")
mdi("G43.5 H1")
mdi("G49")
if kins_type() != 1:
    error("G49 left kinematics %d, not the identity" % kins_type())
accepted("G92 X1")
accepted("G92.1")
accepted("T1 M6")
accepted("G10 L20 P2 X1")
accepted("G10 L2 P2 X0")
mdi("G12.1 P0")
mdi("G43 H1")
accepted("G92 X1")
accepted("G92.1")
accepted("T1 M6")
mdi("G49")
mdi("G13.1")
mdi("G0 X0 Y0 Z0 B0 C0 W0")
if errors == errors_before:
    print("G43.4 and G43.5 hold G92, M6, G43 and G10 L20 back; G43.4 H, G43.1, G43.2, G10 L2, G52 and G54 to G59 pass")

# ---- G13.1 in an abort routine does not swallow the rest of it -----------
#
# The routine ends with G54, so leave the machine in G55 and see which one
# comes back.  The switch is a queue synchronisation point everywhere else,
# and asking for one here would end the routine on the spot.

for attempt in range(3):
    mdi("G55")
    s.poll()
    if s.g5x_index != 2:
        continue
    c.abort()
    done(30)
    deadline = time.time() + 10
    while time.time() < deadline:
        s.poll()
        if s.g5x_index == 1:
            break
        time.sleep(0.05)
    s.poll()
    if s.g5x_index != 1:
        error("the abort routine stopped at its G13.1, leaving G%d"
              % (53 + s.g5x_index))
    else:
        print("the abort routine ran past its G13.1")
    break
else:
    error("could not get the machine into G55 to test the abort routine")

# ---- an MDI sent right after an abort is read under the routine's G13.1 ---
#
# The routine's switch reaches motion after the abort; a G43.4 read before
# it had landed took the interpreter for already on the primary kinematics
# and left motion in identity.

errors_before = errors
for attempt in range(10):
    mdi("G43.4 H1")
    drain()
    c.mdi("G12.1 P-1")
    done(30)
    drain()
    mdi("G43.4 H1")
    s.poll()
    if 434 not in s.gcodes or kins_type() != 0:
        error("G43.4 H1 after an abort: G43.4 %s, kinematics type %d"
              % ("active" if 434 in s.gcodes else "off", kins_type()))
        break
if errors == errors_before:
    print("G43.4 after an abort holds the primary kinematics")
mdi("G49")
mdi("G13.1")

print("Exiting with %d errors" % errors)
sys.exit(1 if errors else 0)
