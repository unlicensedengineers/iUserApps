#!/usr/bin/env python3
"""Runs ZandexDesktop.exe on a Windows desktop of its own, which nobody sees:
its windows come up, a click opens the start menu, a window opened there gets
its tile, a click on that minimizes nothing it should not, and it ends when
asked. The real screen, taskbar and windows are not touched.

    python windows/compositor/check.py        (in iUserApps)
"""
import ctypes as c
import ctypes.wintypes as w
import os
import subprocess
import sys
import time
from pathlib import Path

EXE = Path(os.environ.get("ZANDEX_REPO") or Path(__file__).resolve().parents[4]) / "build/windows/ZandexDesktop.exe"
NAME = "ZandexDesktopCheck"                 # its own, beside one in use
os.environ["ZANDEX_DESKTOP_NAME"] = NAME
os.environ["ZANDEX_DATA"] = str(Path(os.environ["LOCALAPPDATA"]) / NAME / "apps")   # the apps' settings
LOG = Path(os.environ["LOCALAPPDATA"]) / NAME / "log.txt"
u, k = c.WinDLL("user32", use_last_error=True), c.WinDLL("kernel32", use_last_error=True)
u.CreateDesktopW.restype = u.FindWindowW.restype = w.HWND
u.CreateDesktopW.argtypes = [w.LPCWSTR, w.LPCWSTR, c.c_void_p, w.DWORD, w.DWORD, c.c_void_p]
u.SetThreadDesktop.argtypes = u.CloseDesktop.argtypes = [w.HANDLE]
u.PostMessageW.argtypes = [w.HWND, w.UINT, w.WPARAM, w.LPARAM]
u.IsWindowVisible.argtypes = [w.HWND]
u.GetWindowRect.argtypes = [w.HWND, c.POINTER(w.RECT)]
u.GetWindow.restype = w.HWND
u.GetWindow.argtypes = [w.HWND, w.UINT]
u.IsZoomed.argtypes = u.IsIconic.argtypes = u.IsWindow.argtypes = [w.HWND]
u.SetWindowPos.argtypes = [w.HWND, w.HWND, c.c_int, c.c_int, c.c_int, c.c_int, w.UINT]
k.OpenEventW.restype = w.HANDLE
k.SetEvent.argtypes = [w.HANDLE]
failed = 0


def check(name, ok):
    global failed
    failed += not ok
    print(("ok   " if ok else "FAIL ") + name)


def until(test, seconds=10):
    end = time.time() + seconds
    while time.time() < end:
        if test():
            return True
        time.sleep(0.1)
    return False


def log():
    return LOG.read_text(encoding="utf-8", errors="replace") if LOG.exists() else ""


def start(*command):
    info = subprocess.STARTUPINFO()

    class Info(c.Structure):
        _fields_ = [("cb", w.DWORD), ("a", w.LPWSTR), ("desktop", w.LPWSTR), ("title", w.LPWSTR)] + \
                   [(f"n{i}", w.DWORD) for i in range(8)] + [("s", w.WORD), ("r", w.WORD), ("p", c.c_void_p)] + \
                   [(f"h{i}", w.HANDLE) for i in range(3)]

    class Made(c.Structure):
        _fields_ = [("process", w.HANDLE), ("thread", w.HANDLE), ("pid", w.DWORD), ("tid", w.DWORD)]

    del info
    si, made = Info(cb=c.sizeof(Info), desktop="ZandexCheck"), Made()
    line = c.create_unicode_buffer(subprocess.list2cmdline(command))
    if not k.CreateProcessW(None, line, None, None, False, 0, None, None, c.byref(si), c.byref(made)):
        sys.exit(f"could not start {command[0]} ({c.get_last_error()})")
    return made


def alive(made):
    return k.WaitForSingleObject(w.HANDLE(made.process), 0) == 0x102


def press(window, x, y):
    r = w.RECT()
    u.GetWindowRect(window, c.byref(r))
    at = ((y - r.top) << 16) | ((x - r.left) & 0xFFFF)
    u.PostMessageW(window, 0x0200, 0, at)
    u.PostMessageW(window, 0x0201, 1, at)
    u.PostMessageW(window, 0x0202, 0, at)


def rect(window):
    r = w.RECT()
    u.GetWindowRect(window, c.byref(r))
    return r.left, r.top, r.right, r.bottom


desktop = u.CreateDesktopW("ZandexCheck", None, None, 0, 0x10000000, None)
if not desktop or not u.SetThreadDesktop(desktop):
    sys.exit("no desktop to run on")
if u.FindWindowW("Shell_TrayWnd", None):
    sys.exit("this is the real desktop")
u.SetProcessDPIAware()
width, height = u.GetSystemMetrics(0), u.GetSystemMetrics(1)
LOG.unlink(missing_ok=True)                 # (the last check's)
app = start(str(EXE), "--keep-taskbar")
helper = None
try:
    find = lambda title: u.FindWindowW("ZandexDesktop", title)
    check("it gets ready", until(lambda: alive(app) and "[graphics.compositor] ready" in log(), 20))
    under, over = find("Zandex desktop"), find("Zandex")
    check("the desktop is shown", bool(under) and until(lambda: u.IsWindowVisible(under)) and rect(under) == (0, 0, width, height))
    check("the taskbar is shown, and only it", until(lambda: u.IsWindowVisible(over)) and
          until(lambda: rect(over) == (0, height - 48, width, height)))
    press(over, 20, height - 24)
    check("a click on the start button opens the menu", until(lambda: "start: opened" in log()) and
          until(lambda: rect(over)[1] < height - 300))
    press(over, 20, height - 24)
    check("another closes it", until(lambda: "start: closed" in log()) and
          until(lambda: rect(over) == (0, height - 48, width, height)))
    helper = start("notepad.exe")
    check("a window opened there is listed", until(lambda: "title=Untitled - Notepad" in log()))
    u.PostMessageW(under, 0x0204, 2, (400 << 16) | 900)
    u.PostMessageW(under, 0x0205, 0, (400 << 16) | 900)
    check("a right click opens the desktop's menu", until(lambda: rect(over)[1] <= 400))
    pad = u.FindWindowW("Notepad", None)
    bar = lambda: next((b for b in [u.GetWindow(pad, 3)] if b and b == u.FindWindowW("ZandexFrame", None)
                        and u.IsWindowVisible(b)), None)

    def fits():
        if not bar():
            return False
        b, p = rect(bar()), rect(pad)
        return b[1] < p[1] < b[3] and b[3] - b[1] == 40 and abs(b[0] - p[0]) <= 8 and abs(b[2] - p[2]) <= 8

    class Thread(c.Structure):
        _fields_ = [("cb", w.DWORD), ("flags", w.DWORD), ("windows", w.HWND * 6), ("caret", w.RECT)]

    def moving(window):
        info = Thread(cb=c.sizeof(Thread))
        u.GetGUIThreadInfo(u.GetWindowThreadProcessId(w.HWND(window), None), c.byref(info))
        return bool(info.flags & 2)

    def control(slot):          # 0 close, 1 maximize, 2 minimize
        b = rect(bar())
        press(bar(), b[2] - 24 - 48 * slot, b[1] + (b[3] - b[1]) // 2)

    framed = until(fits)
    check("Notepad has our title bar, just above it", framed)
    if framed:
        u.SetWindowPos(pad, None, 300, 200, 700, 400, 0x14)
        check("it follows the window", until(lambda: fits() and rect(bar())[1] > 180 and 680 < rect(bar())[2] - rect(bar())[0] <= 700))
        u.PostMessageW(bar(), 0x0201, 1, (15 << 16) | 200)
        u.PostMessageW(bar(), 0x0200, 1, (40 << 16) | 260)
        time.sleep(1)           # a drag whose button is already up ends by itself
        check("a drag does not hang on", not moving(pad))
        control(1)
        check("its maximize button does", until(lambda: u.IsZoomed(pad)) and until(lambda: bar() and rect(bar())[1] <= 0))
        control(1)
        check("and restores", until(lambda: not u.IsZoomed(pad)) and until(fits))
        control(2)
        check("its minimize button does, and the bar goes", until(lambda: u.IsIconic(pad)) and
              until(lambda: not u.FindWindowW("ZandexFrame", None)))
        u.ShowWindowAsync(pad, 9)
        check("it is back with the window", until(fits))
        control(0)
        check("its close button does", until(lambda: not u.IsWindow(pad)) and until(lambda: not u.FindWindowW("ZandexFrame", None)))
    else:
        print("its other checks are left out; the windows, top to bottom:")
        window = u.GetWindow(pad, 0)
        while window:
            name = c.create_unicode_buffer(64)
            u.GetClassNameW(w.HWND(window), name, 64)
            print("  ", name.value, rect(window), "shown" if u.IsWindowVisible(window) else "hidden")
            window = u.GetWindow(window, 2)
    if (EXE.parent.parent / "apps/windows/files.exe").exists():      # release/build-apps.py
        press(over, width // 2 - 110, height - 24)      # the first of six tiles
        check("the first tile starts Zandex's own Files", until(lambda: "title=Files" in log()))
        files = u.FindWindowW("SDL_app", "Files") or u.FindWindowW(None, "Files")
        check("which has our title bar", bool(files) and until(lambda: u.FindWindowW("ZandexFrame", None)))
        u.PostMessageW(files, 0x0010, 0, 0)
        check("and closes", bool(files) and until(lambda: not u.IsWindow(files)))
    check("it still runs", alive(app))
    second = start(str(EXE), "--keep-taskbar", "--sign-in")
    check("a second one at sign-in goes away quietly", until(lambda: not alive(second)) and alive(app))
    start(str(EXE), "--quit")
    check("it ends when asked", until(lambda: not alive(app)))
finally:
    for made in (app, helper):
        if made and alive(made):
            k.TerminateProcess(w.HANDLE(made.process), 1)
print(f"[windows-check] SCORE fail={failed}")
sys.exit(1 if failed else 0)
