#!/usr/bin/env bash
# bisect.sh SEED [COUNT]: the shortest random stream (test/random_stream.py
# SEED N) whose screen differs between vt-test and tmux, and both screens.
# Needs ~/vt-test (the command at the top of vt_test.cpp).
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
seed="$1"; high="${2:-6000}"; low=0
work="$(mktemp -d)"
differs() {
  python3 "$here/random_stream.py" "$seed" "$1" > "$work/s.raw"
  ~/vt-test dump 24 80 < "$work/s.raw" > "$work/ours"
  bash "$here/tmux_dump.sh" "$work/s.raw" > "$work/tmux"
  ! diff -q "$work/ours" "$work/tmux" > /dev/null
}
differs "$high" || { echo "no difference at $high"; exit 0; }
while [ $((high - low)) -gt 1 ]; do
  mid=$(( (low + high) / 2 ))
  if differs "$mid"; then high=$mid; else low=$mid; fi
done
differs "$high"
echo "first difference after operation $high:"
python3 - "$here" "$seed" "$high" <<'PY'
import subprocess, sys
here, seed, n = sys.argv[1], sys.argv[2], int(sys.argv[3])
a = subprocess.run(["python3", here + "/random_stream.py", seed, str(n - 1)], capture_output=True).stdout[:-3]
b = subprocess.run(["python3", here + "/random_stream.py", seed, str(n)], capture_output=True).stdout[:-3]
print("  the operation:", repr(b[len(a):]), " the 12 before:", repr(a[-60:]))
PY
~/vt-test dump 24 80 < <(python3 "$here/random_stream.py" "$seed" $((high - 1))) | tail -1 | sed 's/^/  before it: /'
diff -u "$work/tmux" "$work/ours" | head -40
rm -rf "$work"
