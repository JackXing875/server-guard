#!/bin/bash
# Installs server-guard and starts it.
#   ./install.sh             for yourself, no root needed: it can only act on your own jobs
#   sudo ./install.sh        for the whole machine: it can act on every user's jobs
#   ./install.sh --remove    undo either of them
set -euo pipefail
cd "$(dirname "$0")"

build() {
    if command -v make >/dev/null && command -v cc >/dev/null; then make; fi
    [ -x server-guard ] || { echo "install make and gcc first, or put a server-guard built elsewhere here" >&2; exit 1; }
}

if [ "$(id -u)" = 0 ]; then
    bin=/usr/local/bin/server-guard unit=/etc/systemd/system/server-guard.service
    if [ "${1:-}" = --remove ]; then
        systemctl disable --now server-guard || true
        rm -f "$bin" "$unit" /run/server-guard /run/server-guard.lock
        systemctl daemon-reload
        echo "removed; /etc/server-guard.conf and the log were kept"
        exit
    fi
    build
    install -m 755 server-guard "$bin"
    install -m 644 server-guard.service "$unit"
    systemctl daemon-reload
    systemctl enable server-guard
    systemctl restart server-guard
    sleep 2
    server-guard status
    exit
fi

# Cron rather than "systemctl --user": user services die with the user's service manager,
# which the kernel kills early when memory runs out. Cron also starts a new guard within a minute.
bin=$HOME/.local/bin/server-guard
line="* * * * * $bin run >/dev/null 2>&1"
others=$(crontab -l 2>/dev/null | grep -vF "$bin run" || true)
stop_running() {
    # SIGTERM lets it continue the jobs it has paused
    pkill -TERM -u "$(id -u)" -f "^$bin run" 2>/dev/null || true
    for _ in $(seq 50); do pgrep -u "$(id -u)" -f "^$bin run" >/dev/null || break; sleep 0.1; done
}
if [ "${1:-}" = --remove ]; then
    printf '%s' "${others:+$others$'\n'}" | crontab -
    stop_running
    rm -f "$bin" "/dev/shm/server-guard-$(id -u)"
    echo "removed; the settings and the log were kept"
    exit
fi
build
mkdir -p "$HOME/.local/bin"
install -m 755 server-guard "$bin.new"
mv "$bin.new" "$bin"
stop_running
printf '%s\n' "${others:+$others$'\n'}$line" | crontab -
echo "installed; cron starts it within a minute"
for _ in $(seq 70); do
    sleep 1
    "$bin" status >/dev/null && break
done
"$bin" status
