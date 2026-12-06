#!/usr/bin/env bash
# The terminal's emulator (src/vt.hpp) against tmux, on Linux (WSL): records
# what real programs write to an 80x24 xterm-256color (vim, nano, less, a
# curses program, the shell's own output, a stream of random sequences), then
# gives each recording to vt-test and to a tmux pane and compares the two
# screens, text and cursor. Also runs the unit cases and the recordings in
# pieces at changing sizes under the sanitizers.
#
#     bash test/compare.sh            # needs tmux, script, vim, nano, less, python3
#
# Passes only with "VTCOMPARE SCORE ... fail=0". KEEP=1 leaves the work
# folder (recordings, both screens) and prints its path.
set -u
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
work="$(mktemp -d ~/vt-compare.XXXXXX)"
[ -n "${KEEP:-}" ] || trap 'rm -rf "$work"' EXIT
pass=0; fail=0
ok() { pass=$((pass+1)); echo "VTCOMPARE ok $1"; }
bad() { fail=$((fail+1)); echo "VTCOMPARE FAIL $1"; }

c++ -std=c++20 -O1 -g -Wall -Wextra -fsanitize=address,undefined "$here/vt_test.cpp" -o "$work/vt-test" || exit 2
if "$work/vt-test" > "$work/unit.out" 2>&1; then ok "unit cases ($(tail -n 1 "$work/unit.out"))"; else bad "unit cases"; cat "$work/unit.out"; fi

export TERM=xterm-256color LANG=C.UTF-8 LC_ALL=C.UTF-8
cd "$work"
seq 1 300 | sed 's/$/ the quick brown fox jumps over the lazy dog/' > long.txt
printf 'alpha\nbeta\ngamma\n\tindented\nlast line\n' > short.txt

# record NAME SECONDS 'KEYS (a shell script writing to stdout)' COMMAND
record() {
  local name="$1" seconds="$2" keys="$3" command="$4"
  ( eval "$keys" ) | timeout "$seconds" script -qfc "stty rows 24 cols 80; $command" "$name.raw" > /dev/null 2>&1
  # script's own first line ("Script started ...") is not the program's.
  sed -i '1{/^Script started/d}' "$name.raw"
}

record vim 8 'sleep 1.5; printf "iHello world\rsecond line\rthird\033"; sleep .4; printf "ggOtop line\033"; sleep .4; printf ":set nu\r"; sleep .4; printf ":e long.txt\r"; sleep .6; printf "\006\006"; sleep .4; printf "\025"; sleep .4; printf "50%%"; sleep .3; printf "dd"; sleep .2; printf "5dd"; sleep .3; printf "ONew text here\033"; sleep .3; printf ":vsplit short.txt\r"; sleep .5; printf "\027w"; sleep .3; printf "10j"; sleep 3' \
  'vim -u NONE -N -i NONE -n'
record nano 7 'sleep 1.5; printf "typed in nano\r"; sleep .3; printf "\026\026"; sleep .4; printf "\031"; sleep .4; printf "\027fox\r"; sleep .5; printf "\013\013"; sleep .4; printf "more text"; sleep 3' \
  'nano -I long.txt'
record less 7 'sleep 1; printf " "; sleep .3; printf " "; sleep .3; printf "b"; sleep .3; printf "jjjjjkkk"; sleep .3; printf "G"; sleep .4; printf "g"; sleep .3; printf "/fox\r"; sleep .4; printf "n"; sleep .3; printf "50g"; sleep .3; printf "kkkkk"; sleep 3' \
  'less long.txt'
record curses 6 'sleep 5' "python3 '$here/curses_demo.py'"
record shell 6 'sleep .5; printf "ls --color=always -la /usr/bin | head -60\r"; sleep 1; printf "seq 1 400 | tr \"\\\\n\" \" \"; echo\r"; sleep .7; printf "printf \"a\\\\tb\\\\tc\\\\n\\\\033[31mred\\\\033[m \\\\033[1;4mbold\\\\033[m\\\\n\"\r"; sleep .5; printf "tput cup 5 10; echo here; tput cup 23 0\r"; sleep .5; printf "clear; echo cleared\r"; sleep 2' \
  'bash --norc --noprofile -i'

for raw in vim nano less curses shell; do
  [ -s "$raw.raw" ] || { bad "$raw: nothing was recorded"; continue; }
  "$work/vt-test" dump 24 80 < "$raw.raw" > "$raw.ours" 2> "$raw.err" || { bad "$raw: vt-test failed"; head -5 "$raw.err"; continue; }
  bash "$here/tmux_dump.sh" "$raw.raw" 24 80 > "$raw.tmux"
  if diff -u "$raw.tmux" "$raw.ours" > "$raw.diff"; then
    ok "$raw: the same screen as tmux ($(wc -c < "$raw.raw") bytes, $(grep -c . "$raw.ours") lines with text)"
  else
    bad "$raw: differs from tmux"; head -30 "$raw.diff"
  fi
  if "$work/vt-test" fuzz 24 80 < "$raw.raw" > "$raw.fuzz" 2>&1; then ok "$raw in pieces at changing sizes: $(cat "$raw.fuzz")"
  else bad "$raw in pieces at changing sizes"; head -20 "$raw.fuzz"; fi
done

# Random sequences, each stream at several lengths (a later stretch on the
# alternate screen can hide an earlier difference).
for seed in 20261204 7 3 99; do
  differs=""
  for count in 250 700 1500 2500 4000 6000; do
    python3 "$here/random_stream.py" "$seed" "$count" > random.raw
    "$work/vt-test" dump 24 80 < random.raw > random.ours
    bash "$here/tmux_dump.sh" random.raw 24 80 > random.tmux
    diff -u random.tmux random.ours > "random-$seed.diff" || { differs="$count"; break; }
  done
  if [ -z "$differs" ]; then ok "random stream $seed: the same screen as tmux at 6 lengths up to 6000 operations"
  else bad "random stream $seed differs from tmux at $differs operations (bash test/bisect.sh $seed $differs)"; head -30 "random-$seed.diff"; fi
  if "$work/vt-test" fuzz 24 80 < random.raw > random.fuzz 2>&1; then ok "random stream $seed in pieces at changing sizes: $(cat random.fuzz)"
  else bad "random stream $seed in pieces at changing sizes"; head -20 random.fuzz; fi
done
head -c 300000 /dev/urandom > noise.raw
if "$work/vt-test" fuzz 24 80 < noise.raw > noise.fuzz 2>&1; then ok "random bytes: $(cat noise.fuzz)"; else bad "random bytes"; head -20 noise.fuzz; fi

[ -z "${KEEP:-}" ] || echo "kept: $work"
echo "VTCOMPARE SCORE pass=$pass fail=$fail"
[ "$fail" = 0 ]
