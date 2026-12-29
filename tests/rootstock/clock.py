"""The clock of the machine vmapple, which macOS asks for the time of day.

SPDX-License-Identifier: GPL-2.0-or-later
"""

import re
import time


def look(ask):
    """It has the host's time, also behind a stop or a load."""
    def say(line):
        return ask("human-monitor-command", **{"command-line": line})

    at = re.search(r"([0-9a-f]+)-\S+ .*: vmapple-rtc", say("info mtree"))
    if at:
        before = time.time()
        text = say(f"xp /1gx 0x{at[1]}")
        late = int(text.split()[-1], 16) / 1e6 - before
        assert -0.01 < late < 0.5, text
        print(f"the machine's clock: {late * 1000:+.1f} ms")
