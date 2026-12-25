#!/bin/bash
# Starts the load as an ordinary user, inside the throwaway VM. See README.md here.
#   ./scenario.sh         start; the loader begins 10 s later and holds on for 10 minutes
#   ./scenario.sh stop    end it and free everything
cd "$(dirname "$0")"
export XDG_RUNTIME_DIR=/run/user/$(id -u)
if [ "${1:-}" = stop ]; then
    pkill -KILL -u "$(id -u)" -f '^python3 load.py'
    systemctl --user stop desk{1..6} 2>/dev/null
    rm -f /dev/shm/pinned
    exit 0
fi
[ -f big.dat ] || head -c 900M /dev/zero > big.dat
python3 load.py file 500 >/dev/null
# small services like those of a desktop: systemd gives them oom_score_adj 200 and restarts them
for i in 1 2 3 4 5 6; do
    systemd-run --user --quiet --unit=desk$i -p Restart=always -p RestartSec=1 sleep infinity 2>/dev/null
done
for i in $(seq 12); do setsid nohup python3 load.py reader big.dat >/dev/null 2>&1 & done
for i in 1 2; do setsid nohup python3 load.py steady 200 >steady$i.log 2>&1 & done
sleep 10
date '+%s loader starts' >> events.log
( setsid nohup python3 load.py edge ${LEFT:-12} >loader.log 2>&1; echo "$(date +%s) loader exit code $?" >> events.log ) &
