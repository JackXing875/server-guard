# Tests that freeze a machine

**Run these only in a virtual machine that you can throw away.** They use up all memory, and with the
limits used here the guard pauses and kills whatever grows.

You need a Linux VM with systemd, Python 3, 2 GB of memory, no swap, and an ordinary user who can log
in with an SSH key. Build `server-guard` on your machine (it is static, so it runs in the VM as it is)
and copy the whole project into the VM.

## Every action, on real processes

```bash
THROWAWAY_VM=yes tests/vm/actions.sh
```

Starts small jobs and checks that the guard pauses, continues, stops and kills the right ones, that a new
guard takes over what a killed one had paused, and more. Prints one line per check.

## Can you still log in?

In the VM, start the load. It behaves like a crowded GPU server: some memory is taken by files in
`/dev/shm`, two jobs run steadily, programs keep reading mapped files, and one job loads until only 12 MB
are available and holds on for 10 minutes. The kernel always finds a few pages to reclaim, so it does not
kill anything, and nearly all programs wait for memory.

```bash
tests/vm/scenario.sh          # start; needs 900 MB of disk space next to the script
tests/vm/scenario.sh stop     # end it
```

On your own machine, time one login after the other for 11 minutes:

```bash
tests/vm/probe.sh 660 without-guard.txt ssh -p 2222 -o BatchMode=yes user@127.0.0.1
```

Each line has the time, the milliseconds a login took, and `ok` or `FAILED` (no login within 30 seconds).
Then run `./install.sh` in the VM and do the same again.
