# The Zandex desktop on Windows

`ZandexDesktop.exe` is the graphics compositor (`graphics-compositor/src`, the same
sources) as a Windows program: Zandex's wallpaper, desktop icons, taskbar, start menu, quick settings
and calendar around the PC's own windows. Windows still draws the programs' windows; Explorer keeps
running underneath with its taskbar hidden.

    python windows/compositor/build.py      # build/windows/ZandexDesktop.exe and data/ (needs llvm-mingw)
    python windows/compositor/check.py      # runs it on a hidden Windows desktop and clicks around
    ZandexDesktop.exe --snapshot OUT.png [--press X,Y[,right]] [--type TEXT]   # one picture, nothing on the screen

**Back to Windows**: the start menu's "Back to Windows", Ctrl+Alt+Win+Q, or starting the program again.
If it crashes, a second copy of it (the watchdog, `--restore-when`) brings the taskbar back.

**The apps**: with Zandex's own apps for Windows beside it (`files.exe`, `Apps/Files/app.json`; a release has
them, here `release/build-apps.py` puts them in build/apps/windows) the desktop uses them: Files for File
Explorer, Terminal, Notepad, Music ... Windows' programs of the same name are listed as "NAME (Windows)".
Without them it starts Windows' own. The releases and the setup: `release/README.md`.

How it fits together:
- `ZANDEX_HOSTED` marks the few differences in the compositor (`hosted.hpp`): the scene is two layers,
  the desktop and what lies over the windows, and presses on windows are Windows' own.
- `src/kernel.cpp` answers the compositor's system calls; `files.cpp` its paths (`/Users/<name>` is the
  user's folder, `/XTDrives/C` is C:, `/Apps` has our apps and Windows' programs, made up), `services.cpp` settings, sound, network,
  account and clipboard, `windows.cpp` the window list, `apps.cpp` the programs and how they start,
  `layers.cpp` the backend (the upper layer is drawn on black and on white to find its transparency),
  `overlay.cpp` the two windows, the keys and Explorer's taskbar.
- Files of the user's are never overwritten or deleted from here; "Move to Trash" is the Recycle Bin.
- State: `%LOCALAPPDATA%\ZandexDesktop` (`settings.conf`, `log.txt`).

**Title bars** (`src/frames.cpp`): a window of ours lies over the bar Windows draws and passes on what is
done there; the program's window is not changed. Programs that draw their own bar (Chrome, Discord,
Store apps) keep it, unless `settings.conf` says `desktop.frames=all` (edit it while the desktop is not
running): then they get ours above theirs, except maximized. Programs running as administrator keep Windows'.
`ZANDEX_DESKTOP_NAME` gives a second copy (the check) its own state and lock.

Not yet: Alt+Tab, snap layouts, other programs' tray icons
and notifications, night light and brightness, a second monitor's taskbar; Win+D shows Explorer's desktop.
