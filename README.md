# server-guard

Keeps a server reachable over SSH when memory runs out. [中文说明](README.zh-CN.md)

Shared GPU servers often "die" like this: a few jobs load their models at the same time, about 1% of
memory is left, and for the next minutes or hours nearly all CPU time goes into the kernel reclaiming
memory. SSH no longer answers and every job stands still. The kernel's own OOM killer often steps in
very late, and then starts with desktop services of a few MB.

server-guard acts before that: **it pauses the job that is growing, and stops one only if that is not
enough.** It needs no root. It is one static program without dependencies; it locks about 7 MB of memory
and uses about 2% of one CPU core.

## Does it work?

In a virtual machine with 2 GB of memory, one job took memory until only 12 MB were available and held on, next
to jobs that ran steadily. Meanwhile somebody tried to log in over SSH again and again:

| | Without server-guard | With server-guard |
|---|---|---|
| First 3 minutes | up to 18 s per login | up to 9 s |
| Next 7 minutes | every attempt failed (17 of 17, 30 s each) | every attempt worked (51 of 51, up to 9 s) |
| How it ended | the job gave up by itself; the kernel killed nothing | the growing job was paused, nothing was killed |

An idle login takes about 5 s there, because the virtual machine is emulated. This is one run of each kind, with
the scripts in [tests/vm](tests/vm). **It has not been through a real outage yet.** If it helps you, or does
something stupid, please open an issue with the lines from its log.

## Install

```bash
git clone https://github.com/JackXing875/server-guard && cd server-guard
./install.sh            # for your own jobs, no root needed
sudo ./install.sh       # for every user's jobs (administrators)
```

To see what it would do without letting it act:

```bash
make && ./server-guard run -n
```

`./install.sh --remove` undoes it.

## Use

```bash
server-guard status     # memory, pressure, and which jobs are paused
server-guard resume     # continue everything it paused, now
server-guard doctor     # look for weak spots of this machine
```

**If a program seems to hang, run `server-guard status` first:** it may be paused. Everything the guard pauses,
stops or continues is written to `~/.local/state/server-guard.log`.

## Rules

In brackets: the values on a machine with 125 GB. "Available" is MemAvailable of the kernel.

| When | What it does |
|---|---|
| less than 8% (10 GB) is available | pauses the job that is growing fastest at the moment; it loses nothing |
| less than 5% (6.3 GB), free swap included | stops one job: SIGTERM, then SIGKILL after 5 s |
| less than 2.5% (3.1 GB), free swap included | SIGKILL at once |
| everything waits for memory 60% of the time | pauses the job that keeps the kernel busiest; if that does not end it within 30 s and memory is short, stops one job |
| at least 12% (15 GB) is available again | continues paused jobs, one after the other |

- **Which job is stopped:** the one that took most memory lately. What it gave back does not count, and what
  it took long ago counts less and less. So a model that has just been loaded has to go, not the training run
  that has been there for days. If no job took any, the biggest one is stopped, but only if memory goes on
  falling.
- **Jobs, not processes:** a job is a process group, that is, what one command line started. 26 processes of
  0.6 GB count as one job of 16 GB. Only as many of them are stopped as needed, and the script that started
  them is left alone. Jobs that are too small to matter are counted together.
- **Files in `/dev/shm`** use memory as well. The guard finds out which program is writing them.
- **Not your shortage, not your loss:** if other users hold most of the memory and your jobs are not growing,
  stopping yours would not save the machine, so it does nothing.
- **Nothing is paused for ever:** a job goes on after about 30 minutes even if memory is still short (after an
  hour at most if others keep loading), and earlier if no other job is left that could free memory. If the
  shortage comes back each time, the breaks become longer.
- **Never touched:** sshd, shells, tmux, screen, coding agents (Claude Code, Codex, ...) and whatever you list
  under `protect`.

All values can be changed, see [server-guard.conf.example](server-guard.conf.example).

## What to expect

- For a program started in an interactive shell, a pause is like Ctrl-Z: the prompt comes back, and `fg`
  brings the program to the front again. With `a; b`, `b` then starts at once; with `a && b`, it is skipped.
  Put such sequences into a script.
- If you close the terminal while a background job is paused, the job gets a SIGHUP and ends. Start long jobs
  in tmux or with `nohup`.
- Network connections of a paused program may time out.
- A program that tmux started directly (`tmux new 'python train.py'`) cannot be paused, because tmux continues
  it at once. It can be stopped.

## What it cannot do

- Without root it cannot act on other users' jobs or protect sshd itself.
- It never deletes files in `/dev/shm`, because they are your data. `server-guard doctor` shows how much there
  is and how long it has been unused.
- A full GPU only makes the program that asks for more GPU memory fail; it does not affect SSH. If a GPU is
  full or its driver does not answer, you find a line in the log and nothing else happens.
- No tool on the server can help when the laptop loses its network or goes to sleep.
- The cache of ZFS counts as used memory, so the guard may act too early on such machines.

## For administrators

These need root and have not been tested by this project on a real server, so try them with care:

- Turn on the kernel's protection against thrashing: `echo 1000 > /sys/kernel/mm/lru_gen/min_ttl_ms`
  (needs MGLRU, kernel 6.1 or later).
- Let the kernel start reclaiming earlier: raise `vm.watermark_scale_factor` (default 10).
- By default systemd-oomd does not watch programs started from SSH sessions. `ManagedOOMMemoryPressure=kill` on
  `user-.slice` changes that, but it then kills a whole login session at a time.

## Development

```bash
make test
```

This tests the decisions and plays through 20 shortages, four of them modelled on real ones. Memory and signals
are simulated, so it touches no real process.

[tests/vm](tests/vm) has scripts that freeze a whole virtual machine. **Do not run them on a real server.**

License: MIT
