#!/bin/bash
# probe.sh SECONDS OUTPUT SSH-COMMAND... : how long does a new ssh login take, again and again?
end=$((SECONDS + $1)); out=$2; shift 2
while [ $SECONDS -lt $end ]; do
    t=$(date +%s%N)
    if timeout 30 "$@" true </dev/null >/dev/null 2>&1; then r=ok; else r=FAILED; fi
    echo "$((t / 1000000000)) $(( ($(date +%s%N) - t) / 1000000 )) $r" >> "$out"
    sleep 1
done
