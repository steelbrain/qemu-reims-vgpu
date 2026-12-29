"""For a QEMU that a test starts: it goes with the test, however that ends.

SPDX-License-Identifier: GPL-2.0-or-later
"""

import ctypes
import signal

PR_SET_PDEATHSIG = 1
_prctl = ctypes.CDLL(None).prctl


def goes_with_us():
    """As preexec_fn. A failed check, or a test that is killed, would leave a
    machine behind whose vCPUs never rest. One that is stopped goes as well."""
    _prctl(PR_SET_PDEATHSIG, signal.SIGKILL)
