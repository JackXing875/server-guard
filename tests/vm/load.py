#!/usr/bin/env python3
"""Memory load for the tests. Run it ONLY in a throwaway virtual machine.

  load.py steady MB            holds memory and keeps using it (a running trainer)
  load.py grow MB RATE [stubborn]
                               takes MB at RATE MB/s, says "done", then holds it (a job that loads
                               a model); stubborn: ignores SIGTERM
  load.py file MB [RATE]       writes /dev/shm/pinned: memory that belongs to no process
  load.py reader FILE          reads a mapped file all over (programs and libraries in use)
  load.py edge LEFT            grows until only LEFT MB are available, then holds on for 10 minutes:
                               the kernel always finds a few pages to reclaim, so it kills nothing,
                               and the machine freezes the way a crowded GPU server freezes
"""
import mmap, os, random, signal, sys, time

kind, arg = sys.argv[1], sys.argv[2]
MB = 1 << 20

def block(mb):
    return bytearray(os.urandom(4096)) * (256 * mb)

if kind == "steady":
    data = block(int(arg))
    print("done", flush=True)
    while True:
        for i in range(0, len(data), 4096):
            data[i] = (data[i] + 1) & 255
        time.sleep(0.2)
elif kind == "grow":
    if "stubborn" in sys.argv:
        signal.signal(signal.SIGTERM, signal.SIG_IGN)
    blocks, start = [], time.time()
    for i in range(int(arg) // 10):
        blocks.append(block(10))
        time.sleep(max(0, start + (i + 1) * 10 / float(sys.argv[3]) - time.time()))
    print("done", flush=True)
    while True:
        time.sleep(1)
elif kind == "file":
    rate = float(sys.argv[3]) if len(sys.argv) > 3 else 1e9
    with open("/dev/shm/pinned", "wb") as f:
        for _ in range(int(arg) // 5):
            f.write(block(5))
            time.sleep(5 / rate)
    print("done", flush=True)
elif kind == "reader":
    with open(arg, "rb") as f:
        m = mmap.mmap(f.fileno(), 0, prot=mmap.PROT_READ)
    while True:
        for _ in range(2000):
            m[random.randrange(len(m))]
        time.sleep(0.01)
elif kind == "edge":
    def available():
        with open("/proc/meminfo") as f:
            return next(int(l.split()[1]) for l in f if l.startswith("MemAvailable")) / 1024
    blocks, end = [], time.time() + 600
    while time.time() < end:
        if available() > int(arg):
            blocks.append(block(4))
        time.sleep(0.03)
