#!/bin/bash
# Checks every action of the guard on real processes; takes two to four minutes.
# ONLY in a throwaway virtual machine: with the limits used here it pauses and kills whatever grows.
#   THROWAWAY_VM=yes ./actions.sh [path of server-guard]
[ "${THROWAWAY_VM:-}" = yes ] || { sed -n '2,4s/^# *//p' "$0"; exit 2; }
guard=$(realpath "${1:-$(dirname "$0")/../../server-guard}")
cd "$(dirname "$0")" || exit 1
exec 2> >(grep -v ' Killed ' >&2) # bash reports every job that dies
tmp=$(mktemp -d) failed=0 A=$(awk '/^MemAvailable/ {print int($2 / 1024)}' /proc/meminfo)
[ "$A" -ge 1500 ] || { echo "needs 1500 MB of available memory, has $A"; exit 2; }
state=/dev/shm/server-guard-$(id -u)

limits() { # pause, resume, stop, kill: when this many MB more are used than now
    printf '%s\n' "pause = $((A - $1))M" "resume = $((A - $2))M" "stop = $((A - $3))M" "kill = $((A - $4))M" \
        "min_job = 50M" "grace_seconds = 2" "gpu_check = no" "protect = keep" "log = $tmp/log" > "$tmp/conf"
}
start_guard() { : > "$tmp/log"; "$guard" run -c "$tmp/conf" & g=$!; within 10 logged ' started: '; }
stop_guard() { kill "$g"; wait "$g" 2>/dev/null; }
load() { setsid "${PY:-python3}" load.py "$@" > "$tmp/out" & }  # its own process group: a job of its own
within() { local end=$((SECONDS + $1)); while ! "${@:2}"; do [ $SECONDS -le $end ] || return 1; sleep 0.2; done; }
is() { [ "$(ps -o stat= -p "$1" | cut -c1)" = T ]; }            # stopped by a signal
runs() { kill -0 "$1" 2>/dev/null && ! is "$1"; }
gone() { ! kill -0 "$1" 2>/dev/null; }
logged() { grep -q -- "$1" "$tmp/log"; }
adj() { [ "$(cat "/proc/$1/oom_score_adj")" = "$2" ]; }
says_done() { grep -q done "$tmp/out"; }
check() { if "${@:2}"; then echo "ok    $1"; else echo "FAIL  $1"; failed=1; fi; }
clean() { pkill -KILL -u "$(id -u)" -f '^[^ ]*(python3|keep) load.py '; for j in $(jobs -p); do [ "$j" = "$g" ] || wait "$j"; done; rm -f /dev/shm/pinned; sleep 1; }
ln -s "$(command -v python3)" "$tmp/keep"                       # a program the guard must not touch
trap 'stop_guard; clean 2>/dev/null; rm -rf "$tmp"' EXIT

limits 700 500 1000 1300
start_guard
echo "--- a job grows while memory is short"
load steady 400; s=$!; within 20 says_done
load grow 450 100; p=$!
check "the growing job is paused"                      within 20 is $p
check "the steady one is not"                          runs $s
check "big jobs come first for the kernel's OOM killer" within 5 adj $s 250
check "status shows it"                                eval '"$guard" status | grep -q PAUSED'
kill -KILL $s
check "it goes on when memory is available again"      within 40 runs $p
check "and finishes loading"                           within 20 says_done
check "oom_score_adj is as before"                     within 5 adj $p 0
clean

echo "--- pausing is not enough"
load steady 100; s=$!; within 20 says_done
load grow 800 200; p=$!; within 20 is $p
PY=$tmp/keep load steady 450; k=$!
check "the paused job is stopped"                      within 30 gone $p
wait $p; check "by SIGTERM"                            [ $? = 143 ]
sleep 2; check "the other one is not touched"          runs $s
check "nor is the protected one"                       runs $k
clean
load grow 800 200 stubborn; p=$!; within 20 is $p
PY=$tmp/keep load steady 450
within 30 gone $p; wait $p
check "one that ignores SIGTERM gets SIGKILL"          [ $? = 137 ]
clean

echo "--- many small jobs use up the memory"
load steady 500; s=$!; within 20 says_done
small=(); for _ in 1 2 3 4 5 6 7 8 9 10 11 12; do load grow 60 2; small+=($!); done
most_paused() { n=0; for p in "${small[@]}"; do is "$p" && n=$((n + 1)); done; [ $n -ge 9 ]; }
check "they are paused together"                       within 60 most_paused
check "the big steady one is not touched"              runs $s
clean

echo "--- a file in /dev/shm uses up the memory"
load steady 400; s=$!; within 20 says_done
load file 900 100; p=$!
check "the job that writes it is paused"               within 20 is $p
check "the biggest job is not touched"                 runs $s
kill -KILL $p $s; clean

echo "--- the guard itself fails"
load grow 750 200; p=$!; within 20 is $p
kill -KILL $g; wait $g 2>/dev/null; start_guard
check "a new guard takes over the paused job"          within 5 logged 'took over 1 process'
check "which is still paused"                          is $p
rm -f "$state"
check "it replaces its state file when that is deleted" within 5 [ -s "$state" ]
check "so that no second guard starts"                 eval '"$guard" run -c "$tmp/conf" 2>&1 | grep -q "already running"'
"$guard" resume > /dev/null
check "'resume' continues the job"                     within 5 runs $p
check "and the guard then leaves it alone"             within 5 logged 'somebody else continued'
sleep 3; check "for a while"                           runs $p
clean
load grow 750 200; p=$!; within 20 is $p; stop_guard
check "a guard that is asked to stop continues the job" within 5 runs $p
clean

echo "--- hardly anything is left"
limits 300 200 301 302
start_guard
load grow 600 5000; p=$!
within 20 gone $p; wait $p; check "the job is killed at once" [ $? = 137 ]
check "without a SIGTERM before"                       eval '! logged " stopped job"'
[ $failed = 0 ] && echo "all as expected" || { echo "--- log of the last guard"; cat "$tmp/log"; }
exit $failed
