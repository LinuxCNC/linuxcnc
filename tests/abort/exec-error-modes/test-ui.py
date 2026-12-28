#!/usr/bin/env python3

import linuxcnc
import linuxcnc_util
import hal
import time
import sys


l = linuxcnc_util.LinuxCNC()
c, s = l.command, l.status
l.wait_for_linuxcnc_startup()
e = linuxcnc.error_channel()

c.state(linuxcnc.STATE_ESTOP_RESET)
c.state(linuxcnc.STATE_ON)
c.mode(linuxcnc.MODE_MDI)
c.wait_complete()
c.mdi('G55 G18')
c.wait_complete()
l.wait_for_interp_state(linuxcnc.INTERP_IDLE)


def modes():
    s.poll()
    return s.gcodes[3], s.gcodes[8]  # plane, coordinate system


if modes() != (180, 550):
    print('FAIL: MDI did not set G55 G18: %s' % (modes(),))
    sys.exit(1)

c.mode(linuxcnc.MODE_AUTO)
c.wait_complete()
c.program_open('test.ngc')
c.wait_complete()
c.auto(linuxcnc.AUTO_RUN, 0)

# Wait for the program to start (no fixed delay: a loaded machine may take a while).
start = time.time()
while time.time() - start < 10:
    s.poll()
    if s.interp_state != linuxcnc.INTERP_IDLE:
        break
    time.sleep(0.005)
else:
    print('FAIL: the program did not start within 10 s')
    sys.exit(1)

errors = []
start = time.time()
while time.time() - start < 30:
    s.poll()
    msg = e.poll()
    if msg:
        errors.append(msg[1])
    if s.interp_state == linuxcnc.INTERP_IDLE:
        break
    time.sleep(0.005)
else:
    print('FAIL: the program did not stop within 30 s')
    sys.exit(1)

time.sleep(0.5)
while True:
    msg = e.poll()
    if not msg:
        break
    errors.append(msg[1])
for m in errors:
    print('error channel: %s' % (m,))

if not any('would exceed' in m for m in errors):
    print('FAIL: motion did not reject the move beyond the limit')
    sys.exit(1)

print('after the error: plane %d, coordinate system %d' % modes())
if modes() != (180, 550):
    print('FAIL: the error left the modes the interpreter read ahead')
    sys.exit(1)

# The other ways to stop a program, here with G43 of T1 (Z5) active and a G49
# and a change to T2 (Z2) read ahead.


def wait_for(condition, what, timeout=30):
    start = time.time()
    while time.time() - start < timeout:
        s.poll()
        if condition():
            return
        time.sleep(0.005)
    print('FAIL: timeout waiting for %s' % what)
    sys.exit(1)


def mdi(code):
    c.mdi(code)
    c.wait_complete()
    l.wait_for_interp_state(linuxcnc.INTERP_IDLE)


def machine_on():
    c.state(linuxcnc.STATE_ESTOP_RESET)
    c.wait_complete()
    c.state(linuxcnc.STATE_ON)
    c.wait_complete()
    l.wait_for_machine_on()


def drop(pin):
    hal.set_p(pin, '0')
    wait_for(lambda: s.task_state != linuxcnc.STATE_ON, 'machine off')
    hal.set_p(pin, '1')


def check(what, want_modes, want_offset, want_z):
    """modes and offset after the stop, then where G0 Z1 goes"""
    if s.task_state != linuxcnc.STATE_ON:
        machine_on()
    c.mode(linuxcnc.MODE_MDI)
    c.wait_complete()
    mdi('G0 Z1')
    wait_for(lambda: s.inpos and s.queue == 0, 'the end of G0 Z1')
    got = modes() + (s.gcodes[9], round(s.tool_offset[2], 4), round(s.position[2], 4))
    want = want_modes + (430 if want_offset else 490, want_offset, want_z)
    print('%s: %s' % (what, got))
    if got != want:
        print('FAIL: %s: plane, coordinate system, G43/G49, tool offset and '
              'machine Z are %s, not %s' % (what, got, want))
        sys.exit(1)


h = hal.component('test-ui')
h.ready()

stops = (
    ('abort', c.abort),
    ('E-stop', lambda: c.state(linuxcnc.STATE_ESTOP)),
    ('machine off', lambda: c.state(linuxcnc.STATE_OFF)),
    ('external E-stop', lambda: drop('and2.0.in1')),
    ('motion.enable', lambda: drop('motion.enable')),
)

c.mode(linuxcnc.MODE_MDI)
c.wait_complete()
mdi('T1 M6')
c.mode(linuxcnc.MODE_AUTO)
c.wait_complete()
c.program_open('stop.ngc')
c.wait_complete()

for what, stop in stops:
    c.mode(linuxcnc.MODE_MDI)
    c.wait_complete()
    mdi('G55 G18 G43')
    mdi('G0 X0 Z1')
    c.mode(linuxcnc.MODE_AUTO)
    c.wait_complete()
    c.auto(linuxcnc.AUTO_RUN, 0)
    # T2 M6 is as far as the interpreter reads: X1, X0, X1, G49, G56 G19, T2, M6
    wait_for(lambda: s.motion_line == 2 and s.queue == 3, 'the first move of stop.ngc')
    stop()
    wait_for(lambda: s.interp_state == linuxcnc.INTERP_IDLE, 'the program to stop')
    check(what, (180, 550), 5.0, 6.0)

# With no program running there is nothing to undo: the modes M2 left stay,
# not those of the last move.
for what, stop in stops:
    c.mode(linuxcnc.MODE_MDI)
    c.wait_complete()
    mdi('G55 G18 G43')
    c.mode(linuxcnc.MODE_AUTO)
    c.wait_complete()
    c.program_open('end.ngc')
    c.wait_complete()
    c.auto(linuxcnc.AUTO_RUN, 0)
    wait_for(lambda: s.gcodes[9] == 490 and s.interp_state == linuxcnc.INTERP_IDLE,
             'the end of end.ngc')
    stop()
    c.wait_complete()
    check(what + ' after the program', (170, 540), 0.0, 1.0)

sys.exit(0)
