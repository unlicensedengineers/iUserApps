#!/usr/bin/env bash
# tmux_dump.sh RAW [ROWS COLS]: the screen tmux shows after reading the bytes
# of RAW, printed as "vt-test dump" prints ours: each row without its trailing
# blanks, then the cursor. tmux keeps line-drawing cells as the letters they
# were sent as, so the capture is taken with its escapes (-e) and
# tmux_screen.py maps them.
set -u
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
raw="$(readlink -f "$1")"; rows="${2:-24}"; cols="${3:-80}"
sock="vtcmp$$"
tmux -L "$sock" -f /dev/null new-session -d -x "$cols" -y "$rows" \
  "stty raw -echo; cat '$raw'; tmux -L $sock wait-for -S done; sleep 60"
tmux -L "$sock" wait-for done
sleep 0.3
tmux -L "$sock" capture-pane -p -e -t 0 | python3 "$here/tmux_screen.py"
echo "cursor $(tmux -L "$sock" display-message -p -t 0 '#{cursor_y} #{cursor_x}')"
tmux -L "$sock" kill-server 2>/dev/null
