"""Reloj de la red (TSF) del AX9U para Barista, dentro de la maquina virtual.

rtw89 entrega en cada paquete un contador libre (free_run_cnt), no el TSF que
sigue el GamePad. Se lee el TSF real (registro 0xC438, puerto 0) y se publica en
/run/tsf como entero de 8 bytes, que Barista consulta con DRCD_TSF_FILE.
"""
import collections, glob, mmap, os, struct, sys, time

now = lambda: time.monotonic_ns() // 1000
with open("/run/tsf", "wb") as f:
    f.write(struct.pack("<Q", now()))
shared = mmap.mmap(-1, 16)          # desfase TSF - reloj local, en microsegundos
file = open("/run/tsf", "r+b")
out = mmap.mmap(file.fileno(), 8)

if os.fork() == 0:                  # publica el reloj sin parar en su propio nucleo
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

# Errores internos del chip: una lectura sana y otra cuando deja de recibir.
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
                dump("sano")
        elif healthy and not stuck and time.monotonic() - seen_at > 1.5:
            stuck = True
            dump("parado"); dump("parado")
        before, low, after = read(0xC438)
    except (OSError, ValueError, IndexError):
        time.sleep(0.5); continue
    if low in (0, 0xFFFFFFFF, 0xDEADBEEF):
        window.clear(); time.sleep(0.2); continue
    if after - before > 12000:
        continue
    # El valor se leyo en algun momento entre before y after: cruzar muchos
    # intervalos acota el desfase mejor que una sola lectura.
    lo, hi = (low - after) % 2**32, (low - before) % 2**32
    if window and not -20000 < (lo - window[-1][0] + 2**31) % 2**32 - 2**31 < 20000:
        window.clear()              # el TSF se ha reiniciado
    window.append((lo, hi))
    if hi >= lo:
        a, b = max(w[0] for w in window), min(w[1] for w in window)
        target[0] = (a + b) // 2
        if time.monotonic() > report:
            report = time.monotonic() + 10
            print(f"RELOJ tsf={low} lectura={after - before}us desfase={(a + b) // 2} margen={b - a}us n={len(window)}", flush=True)
    time.sleep(0.1)
