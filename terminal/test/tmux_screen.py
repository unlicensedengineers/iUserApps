#!/usr/bin/env python3
"""Reads "tmux capture-pane -p -e" from stdin and prints the text alone: the
colour sequences dropped, the cells tmux marks as line drawing (between SO and
SI) shown as the characters a terminal draws, trailing blanks cut."""
import sys

DEC = [0x25C6, 0x2592, 0x2409, 0x240C, 0x240D, 0x240A, 0x00B0, 0x00B1, 0x2424, 0x240B, 0x2518, 0x2510, 0x250C,
       0x2514, 0x253C, 0x23BA, 0x23BB, 0x2500, 0x23BC, 0x23BD, 0x251C, 0x2524, 0x2534, 0x252C, 0x2502, 0x2264,
       0x2265, 0x03C0, 0x2260, 0x00A3, 0x00B7]

data = sys.stdin.buffer.read().decode("utf-8", "replace")
out = []
drawing = False
i = 0
while i < len(data):
    ch = data[i]
    if ch == "\x1b":
        if data[i + 1:i + 2] == "[":
            j = i + 2
            while j < len(data) and not "@" <= data[j] <= "~":
                j += 1
            i = j + 1
        elif data[i + 1:i + 2] in ("(", ")"):
            drawing = data[i + 2:i + 3] == "0"
            i += 3
        else:
            i += 2
        continue
    if ch == "\x0e":
        drawing = True
    elif ch == "\x0f":
        drawing = False
    elif drawing and "`" <= ch <= "~":
        out.append(chr(DEC[ord(ch) - 0x60]))
    else:
        out.append(ch)
    i += 1
sys.stdout.write("".join(line.rstrip(" ") + "\n" for line in "".join(out).split("\n")[:-1]))
