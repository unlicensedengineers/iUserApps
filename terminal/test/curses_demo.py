#!/usr/bin/env python3
"""A curses program for test/compare.sh: windows, borders, colours, a scrolling
window, inserted and deleted lines and characters. It draws, waits and is killed."""
import curses
import time


def main(screen):
    curses.curs_set(0)
    curses.start_color()
    curses.use_default_colors()
    for i in range(1, 8):
        curses.init_pair(i, i, -1)
        curses.init_pair(i + 8, 0, i)
    rows, cols = screen.getmaxyx()
    screen.addstr(0, 0, " curses demo %dx%d " % (rows, cols), curses.A_REVERSE)
    screen.addstr(0, cols - 12, "top right", curses.A_BOLD)
    for i in range(1, 8):
        screen.addstr(2, 2 + (i - 1) * 9, "colour%d" % i, curses.color_pair(i))
        screen.addstr(3, 2 + (i - 1) * 9, " block%d " % i, curses.color_pair(i + 8))
    screen.addstr(4, 2, "bold", curses.A_BOLD)
    screen.addstr(4, 10, "underline", curses.A_UNDERLINE)
    screen.addstr(4, 22, "dim", curses.A_DIM)
    screen.hline(5, 0, curses.ACS_HLINE, cols)
    screen.refresh()

    box = curses.newwin(10, 40, 7, 3)
    box.box()
    box.addstr(0, 2, " scrolling ")
    inner = box.derwin(8, 38, 1, 1)
    inner.scrollok(True)
    box.refresh()
    for i in range(30):
        inner.addstr("line %d of the log, some of them long enough to matter\n" % i if i % 7 == 0 else "line %d\n" % i)
        inner.refresh()

    side = curses.newwin(12, 30, 7, 46)
    side.border()
    for i in range(10):
        side.addstr(1 + i, 2, "row %d: abcdefghij" % i)
    side.refresh()
    side.move(3, 2)
    side.deleteln()
    side.move(6, 2)
    side.insertln()
    side.addstr(6, 2, "inserted")
    side.move(8, 8)
    side.insch("#")
    side.insch("#")
    side.move(9, 8)
    side.delch()
    side.delch()
    side.border()
    side.refresh()

    screen.setscrreg(20, rows - 2)
    screen.scrollok(True)
    screen.move(rows - 2, 0)
    for i in range(6):
        screen.addstr("region line %d\n" % i)
        screen.refresh()
    screen.addstr(rows - 1, 0, "status: done", curses.A_REVERSE)
    screen.refresh()
    time.sleep(30)


curses.wrapper(main)
