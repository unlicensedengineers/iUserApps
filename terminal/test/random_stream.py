#!/usr/bin/env python3
"""random_stream.py SEED COUNT: COUNT random terminal operations for an 80x24
screen (test/compare.sh gives them to the emulator and to tmux): text, cursor
moves, erasing, inserting and deleting characters and lines, scroll regions,
scrolling, tabs, repeats, the line-drawing set, save and restore, origin and
insert modes, the alternate screen. Only what xterm and tmux agree on: xterm
(and vt.hpp) puts the cursor in the first column after inserting or deleting
lines (and does nothing outside the scroll region, where tmux moves the rest of
the screen), puts it at the region's top when a region is set in origin mode,
and keeps a saved cursor per screen that entering the alternate screen writes;
tmux does none of these, so lines are inserted and deleted from the first
column of a row inside the region, and a region or a change of screen is
followed by a home (and, for a screen, origin mode off, the ASCII set and a
save: xterm brings origin mode and the character set back with the cursor,
tmux does not)."""
import random
import sys

rng = random.Random(int(sys.argv[1]))
out = []
ESC = "\x1b"
region = (1, 24)
words = ["alpha", "beta", "gamma", "delta", "x", "yy", "terminal", "0123456789", "~", "lqkxmj"]


def n(limit):
    return str(rng.randint(1, limit))


for _ in range(int(sys.argv[2])):
    pick = rng.random()
    if pick < 0.30:
        out.append(rng.choice(words) * rng.randint(1, 3))
    elif pick < 0.36:
        out.append("\r\n")
    elif pick < 0.39:
        out.append(rng.choice(["\n", "\r", "\b", "\t"]))
    elif pick < 0.50:
        out.append(ESC + "[%s;%sH" % (n(24), n(80)))
    elif pick < 0.58:
        out.append(ESC + "[" + n(12) + rng.choice("ABCD"))
    elif pick < 0.63:
        out.append(ESC + "[" + rng.choice(["", "0", "1", "2"]) + rng.choice("JK"))
    elif pick < 0.68:
        out.append(ESC + "[" + n(6) + rng.choice("@PX"))
    elif pick < 0.73:
        out.append(ESC + "[%d;1H" % rng.randint(region[0], region[1]) + ESC + "[" + n(4) + rng.choice("LM"))
    elif pick < 0.76:
        out.append(ESC + "[" + n(3) + rng.choice("ST"))
    elif pick < 0.80:
        top = rng.randint(1, 20)
        region = (top, rng.randint(top + 1, 24))
        out.append(ESC + "[%d;%dr" % region + ESC + "[H")
    elif pick < 0.82:
        region = (1, 24)
        out.append(ESC + "[r" + ESC + "[H")
    elif pick < 0.85:
        out.append(ESC + rng.choice(["D", "M", "E"]))
    elif pick < 0.87:
        out.append(ESC + "[" + n(70) + "G")
    elif pick < 0.89:
        out.append(ESC + "[" + n(24) + "d")
    elif pick < 0.91:
        out.append("z" + ESC + "[" + n(9) + "b")
    elif pick < 0.93:
        out.append(ESC + rng.choice(["(0", "(B"]))
    elif pick < 0.95:
        out.append(ESC + rng.choice(["7", "8"]))
    elif pick < 0.96:
        out.append(ESC + "[?6" + rng.choice("hl"))
    elif pick < 0.97:
        # Insert mode away from the right edge: tmux overwrites the first
        # character after a wrap there instead of inserting it.
        out.append(ESC + "[%s;%sH" % (n(24), n(50)) + ESC + "[4h" + rng.choice(words) + ESC + "[4l")
    elif pick < 0.98:
        out.append(ESC + "[?1049" + rng.choice("hl") + ESC + "[?6l" + ESC + "(B" + ESC + "[H" + ESC + "7")
    elif pick < 0.99:
        out.append(ESC + "[" + n(3) + "Z")     # tmux has no CSI I
    else:
        out.append(ESC + "[" + rng.choice(["31", "1", "7", "0", "44", "38;5;99"]) + "m")

sys.stdout.write("".join(out) + ESC + "(B")
