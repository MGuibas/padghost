"""AX9U network clock (TSF) for Barista, inside the virtual machine.

rtw89 delivers a free-running counter (free_run_cnt) in each packet, not the TSF the
GamePad follows. The real TSF is read (register 0xC438, port 0) and published in
/run/tsf as an 8-byte integer, which Barista reads through DRCD_TSF_FILE.
"""
import collections, glob, mmap, os, struct, sys, time

now = lambda: time.monotonic_ns() // 1000
with open("/run/tsf", "wb") as f:
    f.write(struct.pack("<Q", now()))
shared = mmap.mmap(-1, 16)          # TSF - local clock offset, in microseconds
file = open("/run/tsf", "r+b")
out = mmap.mmap(file.fileno(), 8)

if os.fork() == 0:                  # publishes the clock non-stop on its own core
    os.sched_setaffinity(0, {os.cpu_count() - 1})
    clock, value, target = time.monotonic_ns, memoryview(out).cast("Q"), memoryview(shared).cast("q")
    while True:
        value[0] = (clock() // 1000 + target[0]) & 0xFFFFFFFFFFFFFFFF

while not (paths := glob.glob("/sys/kernel/debug/ieee80211/*/rtw89/read_reg")):
    time.sleep(0.5)

def read(address):
    with open(paths[0], "w") as f:
        f.write("%x 4\n" % address)
    with open(paths[0]) as f:
        before = now(); text = f.read(); after = now()
    return before, int(text.split("=")[1].split()[0], 16), after

target = memoryview(shared).cast("q")
window, report, high = collections.deque(maxlen=40), 0, 0
last, odd = None, []                 # last good reading and odd readings in a row
def near(a, b):
    return -20000 < (a - b + 2**31) % 2**32 - 2**31 < 20000

# Internal chip errors: one healthy reading and another when it stops receiving.
REGS = dict(HALT_C2H_CTRL=0x164, HALT_C2H=0x16C, UDM0=0x1F0, UDM1=0x1F4, UDM2=0x1F8, UDM3=0x1FC, BOOT_DBG=0x83F0,
            SER_DBG=0x8424, DMAC_ERR=0x8524, OTHER_DISP=0x8804, HOST_DISP=0x8808, CPU_DISP=0x880C, HCI_FC=0x8A00,
            WDE_ERR=0x8C3C, PLE_ERR=0x903C, WDRLS=0x9434, MPDU_TX=0x9BF0, STA_SCH=0x9EF4, CMAC_ERR=0xC164)
def packets(name):
    try:
        return int(open(f"/sys/class/net/wlan0/statistics/{name}_packets").read())
    except (OSError, ValueError):
        return 0
def dump(title):
    print("CHIP", title, " ".join(f"{k}={read(a)[1]:08x}" for k, a in REGS.items()), flush=True)
seen, seen_at, healthy, stuck = 0, time.monotonic(), False, False
while True:
    try:
        rx = packets("rx")
        if rx != seen:
            seen, seen_at, stuck = rx, time.monotonic(), False
            if rx > 300 and not healthy:
                healthy = True
                dump("healthy")
        elif healthy and not stuck and time.monotonic() - seen_at > 1.5:
            stuck = True
            dump("stopped"); dump("stopped")
        before, low, after = read(0xC438)
    except (OSError, ValueError, IndexError):
        time.sleep(0.5); continue
    if low in (0, 0xFFFFFFFF, 0xDEADBEEF):
        window.clear(); time.sleep(0.2); continue
    if after - before > 12000:
        continue
    # The value was read at some point between before and after: crossing many
    # intervals narrows the offset better than a single reading.
    lo, hi = (low - after) % 2**32, (low - before) % 2**32
    if last is not None and not near(lo, last):
        # With the PC under heavy load an absurd reading shows up now and then: only trusted if it repeats (the TSF restarted).
        odd = [v for v in odd if near(lo, v)] + [lo]
        if len(odd) < 4:
            time.sleep(0.1); continue
        window.clear()
    last, odd = lo, []
    window.append((lo, hi))
    if hi >= lo:
        a, b = max(w[0] for w in window), min(w[1] for w in window)
        target[0] = (a + b) // 2
        if time.monotonic() > report:
            report = time.monotonic() + 10
            print(f"CLOCK tsf={low} reading={after - before}us offset={(a + b) // 2} margin={b - a}us n={len(window)}", flush=True)
    time.sleep(0.1)
