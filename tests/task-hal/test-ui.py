#!/usr/bin/env python3

# Task's HAL pins (task.*), in two parts:
#
# 1. Without halui: drive Task through its command input pins and check
#    that each one has the effect halui's pin has.
# 2. Then load halui and check that the status pins Task exports match the
#    halui pins they replace, in a range of machine states.

import linuxcnc
import hal
import time
import sys
import os
import subprocess

program_start = time.time()

def log(msg):
    delta_t = time.time() - program_start
    print("%.3f: %s" % (delta_t, msg))
    sys.stdout.flush()


c = linuxcnc.command()
s = linuxcnc.stat()
e = linuxcnc.error_channel()


def drain_errors():
    while True:
        err = e.poll()
        if not err:
            break
        log("    error channel: %s" % err[1])


def wait_for(what, cond, quiet=False):
    start = time.time()
    while time.time() - start < 10.0:
        s.poll()
        if cond():
            if not quiet:
                log("%s: ok" % what)
            return
        time.sleep(0.01)
    log("timeout waiting for %s" % what)
    log("    task_state=%d task_mode=%d interp=%d state=%d" % (s.task_state, s.task_mode, s.interp_state, s.state))
    drain_errors()
    sys.exit(1)


def task_cycles(n=2):
    """Wait until Task has started n more cycles, so that it has read
    the pins as they are now."""
    s.poll()
    beat = s.taskbeat
    wait_for("task cycle", lambda: s.taskbeat >= beat + n, quiet=True)


# ---------------------------------------------------------------------------
# 1. the input pins, without halui

inputs = [
    'machine.on', 'machine.off', 'estop.activate', 'estop.reset',
    'mode.teleop', 'mode.joint',
    'mist.on', 'mist.off', 'flood.on', 'flood.off',
    'program.run', 'program.pause', 'program.resume', 'program.step',
    'program.stop', 'abort',
    'program.optional-stop.on', 'program.optional-stop.off',
    'program.block-delete.on', 'program.block-delete.off',
    'home-all', 'joint.0.home', 'joint.0.unhome',
    'spindle.0.start', 'spindle.0.stop', 'spindle.0.forward',
    'spindle.0.reverse', 'spindle.0.increase', 'spindle.0.decrease',
    'spindle.0.brake-on', 'spindle.0.brake-off',
]

h = hal.component("python-ui")
for name in inputs:
    h.newpin(name, hal.Type.BOOL, hal.Dir.OUT)
h.ready()
for name in inputs:
    sig = 'sig-' + name.replace('.', '-')
    if os.system("halcmd net %s python-ui.%s task.%s" % (sig, name, name)):
        log("cannot connect task.%s" % name)
        sys.exit(1)


def press(name, what, cond):
    """Hold the pin until Task has acted on it, then let it go and wait
    until Task has seen it low. A fixed pulse can fall between two Task
    cycles under load."""
    h[name] = True
    wait_for("%s -> %s" % (name, what), cond)
    h[name] = False
    task_cycles()


press('estop.reset', 'estop reset', lambda: s.task_state == linuxcnc.STATE_ESTOP_RESET)
press('machine.on', 'machine on', lambda: s.task_state == linuxcnc.STATE_ON)

c.mode(linuxcnc.MODE_MANUAL)
c.wait_complete()

press('mist.on', 'mist on', lambda: s.mist)
press('mist.off', 'mist off', lambda: not s.mist)
press('flood.on', 'flood on', lambda: s.flood)
press('flood.off', 'flood off', lambda: not s.flood)

press('home-all', 'all homed', lambda: all(s.homed[:3]))
press('mode.joint', 'joint mode', lambda: s.motion_mode == linuxcnc.TRAJ_MODE_FREE)
# motion only unhomes in joint mode
press('joint.0.unhome', 'joint 0 unhomed', lambda: not s.homed[0])
press('joint.0.home', 'joint 0 homed', lambda: s.homed[0])
press('mode.teleop', 'teleop mode', lambda: s.motion_mode == linuxcnc.TRAJ_MODE_TELEOP)

press('program.optional-stop.on', 'optional stop on', lambda: s.optional_stop)
press('program.optional-stop.off', 'optional stop off', lambda: not s.optional_stop)
press('program.block-delete.on', 'block delete on', lambda: s.block_delete)
press('program.block-delete.off', 'block delete off', lambda: not s.block_delete)

press('spindle.0.forward', 'spindle forward', lambda: s.spindle[0]['direction'] == 1)
press('spindle.0.reverse', 'spindle reverse', lambda: s.spindle[0]['direction'] == -1)
press('spindle.0.stop', 'spindle stopped', lambda: s.spindle[0]['direction'] == 0)
press('spindle.0.start', 'spindle started', lambda: s.spindle[0]['direction'] == 1)
s.poll()
speed = abs(s.spindle[0]['speed'])
press('spindle.0.increase', 'spindle faster', lambda: abs(s.spindle[0]['speed']) > speed)
s.poll()
speed = abs(s.spindle[0]['speed'])
press('spindle.0.decrease', 'spindle slower', lambda: abs(s.spindle[0]['speed']) < speed)
press('spindle.0.stop', 'spindle stopped', lambda: s.spindle[0]['direction'] == 0)
press('spindle.0.brake-on', 'brake on', lambda: s.spindle[0]['brake'])
press('spindle.0.brake-off', 'brake off', lambda: not s.spindle[0]['brake'])

# a refused internal command must not mark the UI's last command failed.
# Task reports the refusal on the error channel once it has handled it.
c.mode(linuxcnc.MODE_MANUAL)
c.wait_complete()
while e.poll():
    pass
refusal = []
def refused():
    err = e.poll()
    if err:
        refusal.append(err[1])
    return bool(refusal)
press('program.step', 'refused', refused)   # no program is open
log("    refusal: %s" % refusal[0])
s.poll()
if s.state != linuxcnc.RCS_DONE:
    log("refused internal command changed the UI command status to %d" % s.state)
    sys.exit(1)
log("refused internal command: UI status still done")

# nor clear the error of the UI's last command, when one of them succeeds
c.auto(linuxcnc.AUTO_STEP)  # no program is open
c.wait_complete()
s.poll()
if s.state != linuxcnc.RCS_ERROR:
    log("refused UI command: status %d, expected error" % s.state)
    sys.exit(1)
press('mist.on', 'mist on', lambda: s.mist)
if s.state != linuxcnc.RCS_ERROR:
    log("internal command cleared the UI command's error: status %d" % s.state)
    sys.exit(1)
log("internal command: UI command's error kept")
press('mist.off', 'mist off', lambda: not s.mist)
while e.poll():
    pass

c.program_open(os.path.abspath("slow.ngc"))
c.wait_complete()
press('program.run', 'auto mode, program running',
      lambda: s.task_mode == linuxcnc.MODE_AUTO and
              s.interp_state in (linuxcnc.INTERP_READING, linuxcnc.INTERP_WAITING))
press('program.pause', 'paused', lambda: s.interp_state == linuxcnc.INTERP_PAUSED)
press('program.resume', 'running again',
      lambda: s.interp_state in (linuxcnc.INTERP_READING, linuxcnc.INTERP_WAITING) and s.current_vel > 0)
press('program.stop', 'stopped', lambda: s.interp_state == linuxcnc.INTERP_IDLE)
press('program.step', 'stepped (paused)', lambda: s.interp_state == linuxcnc.INTERP_PAUSED)
press('abort', 'aborted', lambda: s.interp_state == linuxcnc.INTERP_IDLE)

c.mode(linuxcnc.MODE_MANUAL)
c.wait_complete()

# Task reports a machine that is off but out of estop as ESTOP_RESET
press('machine.off', 'machine off', lambda: s.task_state == linuxcnc.STATE_ESTOP_RESET)

press('estop.activate', 'estop', lambda: s.task_state == linuxcnc.STATE_ESTOP)

log("all input pins work")


# ---------------------------------------------------------------------------
# 2. the status pins, against halui's

if subprocess.call(["halcmd", "loadusr", "-W", "halui", "-ini",
                    os.environ["INI_FILE_NAME"]]):
    log("cannot load halui")
    sys.exit(1)
log("halui loaded")

# task pin -> halui pin
pairs = {
    'task.machine.units-per-mm': 'halui.machine.units-per-mm',
    'task.estop.is-activated': 'halui.estop.is-activated',
    'task.tool.number': 'halui.tool.number',
    'task.mode.is-manual': 'halui.mode.is-manual',
    'task.mode.is-auto': 'halui.mode.is-auto',
    'task.mode.is-mdi': 'halui.mode.is-mdi',
    'task.mode.is-joint': 'halui.mode.is-joint',
    'task.program.is-idle': 'halui.program.is-idle',
    'task.program.is-running': 'halui.program.is-running',
    'task.program.is-paused': 'halui.program.is-paused',
    'task.program.optional-stop.is-on': 'halui.program.optional-stop.is-on',
    'task.program.block-delete.is-on': 'halui.program.block-delete.is-on',
    'task.max-velocity.value': 'halui.max-velocity.value',
    'task.feed-override.value': 'halui.feed-override.value',
    'task.rapid-override.value': 'halui.rapid-override.value',
    'task.spindle.0.override.value': 'halui.spindle.0.override.value',
    'task.tool.diameter': 'halui.tool.diameter',
}
for j in range(3):
    for p in ('on-soft-min-limit', 'on-soft-max-limit', 'override-limits'):
        pairs['task.joint.%d.%s' % (j, p)] = 'halui.joint.%d.%s' % (j, p)
for a in 'xyz':
    for p in ('pos-feedback', 'pos-relative'):
        pairs['task.axis.%s.%s' % (a, p)] = 'halui.axis.%s.%s' % (a, p)


def same(a, b):
    if isinstance(a, float) or isinstance(b, float):
        return abs(a - b) < 1e-9
    return a == b


def check(what, expect={}, moving=False):
    """Wait for every task pin to match its halui pin (halui polls, so it
    lags), and for the pins in expect to have the given values. While the
    machine moves, halui's positions are always a poll behind, so those
    are not compared."""
    timeout = 5.0
    start = time.time()
    while True:
        bad = []
        for t, hp in pairs.items():
            if moving and '.pos-' in t:
                continue
            tv = hal.get_value(t)
            hv = hal.get_value(hp)
            if not same(tv, hv):
                bad.append("%s=%r but %s=%r" % (t, tv, hp, hv))
        for t, v in expect.items():
            tv = hal.get_value(t)
            if not same(tv, v):
                bad.append("%s=%r, expected %r" % (t, tv, v))
        if not bad:
            log("%s: ok" % what)
            return
        if time.time() - start > timeout:
            log("%s: FAILED" % what)
            for b in bad:
                log("    " + b)
            sys.exit(1)
        time.sleep(0.05)


c.state(linuxcnc.STATE_ESTOP_RESET)
c.state(linuxcnc.STATE_ON)
c.wait_complete()

c.mode(linuxcnc.MODE_MANUAL)
c.wait_complete()
check("manual", {'task.mode.is-manual': True, 'task.program.is-idle': True,
                 'task.machine.units-per-mm': 1 / 25.4})

c.home(-1)
c.wait_complete()
wait_for("homed", lambda: all(s.homed[:3]))
c.teleop_enable(1)
c.wait_complete()
wait_for("teleop", lambda: s.motion_mode == linuxcnc.TRAJ_MODE_TELEOP)
check("teleop", {'task.mode.is-joint': False})

c.mode(linuxcnc.MODE_MDI)
c.wait_complete()
for cmd in ("G10 L2 P2 X1 Y2 Z3 R30", "G55", "T1 M6", "G43", "G92 X0.5",
            "G0 X1 Y1 Z-1"):
    c.mdi(cmd)
    c.wait_complete()
wait_for("move done", lambda: s.inpos and s.interp_state == linuxcnc.INTERP_IDLE)
check("mdi with offsets and tool 1", {'task.mode.is-manual': True,
                                      'task.tool.diameter': 0.25,
                                      'task.tool.number': 1})

c.mdi("T2 M6")
c.wait_complete()
check("tool 2", {'task.tool.diameter': 0.375, 'task.tool.number': 2})

c.feedrate(0.7)
c.rapidrate(0.4)
c.spindleoverride(0.8, 0)
c.maxvel(2.0)
c.set_optional_stop(True)
c.set_block_delete(True)
c.wait_complete()
check("overrides", {'task.feed-override.value': 0.7,
                    'task.rapid-override.value': 0.4,
                    'task.spindle.0.override.value': 0.8,
                    'task.max-velocity.value': 2.0,
                    'task.program.optional-stop.is-on': True,
                    'task.program.block-delete.is-on': True})
c.set_optional_stop(False)
c.set_block_delete(False)
c.wait_complete()
check("opt stop / block delete off",
      {'task.program.optional-stop.is-on': False,
       'task.program.block-delete.is-on': False})

c.mode(linuxcnc.MODE_AUTO)
c.wait_complete()
c.program_open(os.path.abspath("slow.ngc"))
c.wait_complete()
c.auto(linuxcnc.AUTO_RUN, 0)
wait_for("program running", lambda: s.interp_state in
         (linuxcnc.INTERP_READING, linuxcnc.INTERP_WAITING) and s.current_vel > 0)
check("running", {'task.mode.is-auto': True, 'task.program.is-running': True},
      moving=True)

c.auto(linuxcnc.AUTO_PAUSE)
wait_for("program paused", lambda: s.interp_state == linuxcnc.INTERP_PAUSED)
check("paused", {'task.program.is-paused': True})

c.abort()
c.wait_complete()
wait_for("program idle", lambda: s.interp_state == linuxcnc.INTERP_IDLE)
check("aborted", {'task.program.is-idle': True})

c.state(linuxcnc.STATE_OFF)
c.state(linuxcnc.STATE_ESTOP)
c.wait_complete()
check("estop", {'task.estop.is-activated': True})

log("all pins match")
sys.exit(0)
