import time

import hal


def hold(self, *args):
    """Keep task busy until the test lets go, at most 30 s."""
    hal.set_p("python-ui.holding", "1")
    end = time.time() + 30
    while hal.get_value("python-ui.hold") and time.time() < end:
        time.sleep(0.001)
    hal.set_p("python-ui.holding", "0")
