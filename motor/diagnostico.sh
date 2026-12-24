#!/bin/sh
# Replaces dispatch.sh in memory only (the disk is opened with snapshot=on).
# Copies what the WiFi driver and hostapd say to the log, and carries on with the normal boot.
exec 3>/dev/ttyS1
# rtw89: Realtek WiFi 6 chips, like the AX9U. The others use Barista's normal boot:
# the changes below (chip clock, waits, monitor) only apply to rtw89.
family=@FAMILY@
echo 149 > /run/channel
say() { echo "DIAG $*" >&3; }
bin=$(dpkg-query -L barista | grep '/barista-hostapd$')
if [ -x "$bin" ] && mv "$bin" "$bin.real"; then
    cat > "$bin" <<'WRAP'
#!/bin/bash
echo "=== $(date +%T) hostapd $*" >> /run/hostapd-diag.log
exec > >(tee >(while IFS= read -r l; do printf '%(%T)T %s\n' -1 "$l"; done >> /run/hostapd-diag.log)) 2>&1
exec "$0.real" "$@"
WRAP
    chmod 755 "$bin"
fi
: > /run/hostapd-diag.log
base64 -d > /run/clock.py <<'CLOCK'
@CLOCK@
CLOCK
# Our own idle picture (864x480 I420). If it doesn't arrive whole, Barista's is kept: with another
# size the engine wouldn't start.
base64 -d <<'IDLE' | gzip -d > /run/padghost.i420
@IDLE@
IDLE
idle=
[ "$(stat -c %s /run/padghost.i420)" = 622080 ] && idle='BARISTA_IDLE_I420=/run/padghost.i420'
# Fixed name: Barista may read "wlan0" right before udev changes it.
mkdir -p /etc/systemd/network
printf '[Match]\nOriginalName=wlan*\n[Link]\nNamePolicy=keep\nName=wlan0\n' > /etc/systemd/network/00-antenna.link
udevadm control --reload
if [ $family = rtw89 ]; then
# Keep NetworkManager from turning the antenna on and off by itself (24 s each time).
printf '[keyfile]\nunmanaged-devices=interface-name:wlan0;interface-name:antenna0\n' > /etc/NetworkManager/conf.d/99-antenna.conf
nmcli general reload conf
fi
# A single channel (149) and 10 minutes to pair: changing channel takes too long.
eng=$(dpkg-query -L barista | grep '/barista-engine$')
if [ $family = rtw89 ]; then
    extra='DRCD_PAIR_CHANNEL_SWEEP=0 DRCD_PAIR_WINDOW_SECONDS=600 DRCD_TSF_FILE=/run/tsf'
else
    extra=
fi
sed -i "s|^exec \"\$0.guest\"|export DRCD_AP_CHANNEL=\$(cat /run/channel) $extra $idle\n&|" "$eng"
# Barista waits 20 s for the network to start and the AX9U needs about 22: give it 60 (for all of them).
say "$(python3 - "$eng.guest" $family <<'PY'
import re, sys
p = sys.argv[1]
data, n = re.subn(rb"\xb9\x14\0\0\0(?=\xbe[\x07\x0d]\0\0\0\x48)", b"\xb9\x3c\0\0\0", open(p, "rb").read())
# Without a GamePad, Barista rebuilds the network every 5 s; with this adapter it would almost never be
# available. AutomaticCycleConfig: check_duration 5 -> 120 s (pairing_duration, 20, unchanged).
old = (5).to_bytes(8, "little") + (20).to_bytes(8, "little")
c = data.count(old)
if sys.argv[2] == "rtw89": data = data.replace(old, (120).to_bytes(8, "little") + (20).to_bytes(8, "little"))
if n == 3 and c == 1:
    open(p, "wb").write(data)
print("limits changed" if n == 3 and c == 1 else "limits NOT changed: %d and %d places" % (n, c))
PY
)"
# HOME for our menu: Barista's now opens with SYNC (not used while the GamePad is running)
# and HOME is no longer removed from what the app receives. If the binary isn't the expected one, nothing is touched.
say "$(python3 - "$eng.guest" <<'PY'
import sys
p = sys.argv[1]
data = open(p, "rb").read()
changes = (("4584f6410f95c0f644240802", "4584f6410f95c0f644240801"), ("31c031f631c94183e402", "31c031f631c94183e400"))
if all(data.count(bytes.fromhex(a)) == 1 for a, b in changes):
    for a, b in changes: data = data.replace(bytes.fromhex(a), bytes.fromhex(b))
    open(p, "wb").write(data)
    print("own HOME")
else:
    print("Barista's HOME")
PY
)"
# Barista's keyboard and settings on the GamePad: the header carries our name and our drawing (56x56).
say "$(python3 - "$eng.guest" <<'PY'
import base64, struct, sys, zlib
p = sys.argv[1]
data = bytearray(open(p, "rb").read())
def change():
    # Where it writes the title: mov r8d,7 (letters); lea r9,["Barista"]; mov ecx,45 (height)
    piece = bytes.fromhex("41b8070000004c8d0d")
    places = [i for i in range(len(data) - 18) if data[i:i + 9] == piece and data[i + 13:i + 18] == bytes.fromhex("b92d000000")] if data.count(piece) else []
    if len(places) != 1: return "not the expected engine"
    i = places[0]
    start, = struct.unpack_from("<Q", data, 32)
    for k in range(struct.unpack_from("<H", data, 56)[0]):
        kind, rights, offset, memory, _, filled, total, _ = struct.unpack_from("<IIQQQQQQ", data, start + 56 * k)
        if kind == 1 and offset <= i < offset + filled: break
    else: return "no code"
    here = i + 13 - offset + memory
    if data[here + struct.unpack_from("<i", data, i + 9)[0]:][:8] != b"Barista\0": return "another text"
    gap = (offset + filled + 15) & ~15        # zero padding at the end of the last code page
    if gap + 9 > (offset + filled + 4095) & ~4095 or any(data[offset + filled:gap + 9]): return "no gap"
    data[gap:gap + 9] = b"Padghost\0"
    data[i + 2] = 8
    struct.pack_into("<i", data, i + 9, gap - offset + memory - here)
    open(p, "wb").write(data)
    drawing = zlib.decompress(base64.b64decode("eNrVWwl4VFWWhoTslX0hIRvIvg6LNEsYEAg0O4IN6WYTcHocFPTrBrRdGmUJkCA2GARlH9tmHKftdoat0R7bVmSRkT0EWQLEhOwhSaUqqUpV/XP+W+8VlZCgoQPq+77zvcpb7v3/e849y303LVrccXjqP8LCwuJCQkIWhoaG7pNzjpxrRPA9S42GhZgWEmND2Bs51P3g4OBQeTdN2iiS90H5AfCqI264ioiVmL+FYyuN23B5J9uNk10Txw+In8MNl84zm9jdudTXmzyTImLTnq/9gXG6G9daDbONHOrp0dNNbzbteduPgFd90bHb3fRIbh7afMtzG4Nmnyvh4RGIiLgt4eHh94Uj+yIXbT56kKT8ne5mk83GKTIyUp0DAgLg7e2NVp6e8BTx8vKCv7+/ek5/phk51moc08hN2o+Wa2Wabh1N5xGK8Ho+lvoJCgpCy5YtYTAY0K1bN4waPRrTU1LwixkzMW7cePTs2VN7poV6hjzr6jv8XnnrPMrITXgu0tqxN9nmRAKDguFvCIIhMNipD+FGHbVpE4slS5/DF0ePo+RWJWodcB12kbKKKpz46hRWrFyF9h06wMOjpRoXXd9+vr4wyJk878GW7ZoOF4kckt9N8inkZRBevgGBaBcXjb6dE9GlXSxC5XoL0Rl1dDX7uuJCWmaLHUazFRVVNUoqTRZ1za7xzS8owoIFT8u4eCAwMBBdu3XHgIFJ6NK1m+Lp7+eHcOHexHnoIDfORTe9fidu1FeH+BismjMSe5el4ONVM/HRqlnYMH841q5crjBTX+XGasWF3Kqqa+sIr/Een6mpdfLctPltbN39nzh3KR8XsotxKusb7N7zIfr26w8fH2/lo5pgo9C4WZqkN7HDzm3b4IMXp+HIurn4aOUMHFo5CwdfnoJTe9IUTqPZorDX59SY6Fx53Cwx49zlQpF8nL9SiOsFZpz5+iYGJQ2Fr69PU221pqm+JED4bfjXMfgi/XHse+XnOLRC+K34hToX5eagyiq22ARudXhSn2K/mcLrrOjw3OUCnLzwDa7mGXHgf49Bm1OCpfnzRerOT+yyX5e2+CRV9LXcyemjVbOx/8VJOLd/N2qoO1PNPXFT/ETMFhtuFhtFZ05+lNMXc5F9swrjJk6Bt1cr5Yeam19EeBi8/AyYNqwXDovuDrzq5HdIeH68+nGUFhXCLLqramCuNVUqTVZcuEod6vzycKOwGs+/tAKemp+9X/xmJfdVtkl+9CkHXnoUx9/bgGoH7tkuG9Jh1pU8lw51fstT1ysfez/4hQs/b38DJg3ujs/TnPw+Ftv8n99MwslPD8LqZpuMAaYa23fi4/4s/QxF6OHchSs4fiYbmVeLcDorV/F7dvELmv4i70u9Rd/JOEefyfn30cqZeG/pZJz86iQEkstn8rhVWa2wM87djR+PCnmPz/NZ2iavns28iIOfHEfWtRKczMxRPmbY8GSJEz73K3dVPoYxffFjQ3Di9fk4sX4els0ehTNZV2ET+ySfWgnaK1NXY/r0FJw8dQaVVeZG5pgFdgdj3lsYP2EivjhyDBWVJrlnhUxjXLpyDStWr0demR0FFcCWHXtUznq/a22nfw7F/DH9sWjiT9Cze1fkFZaqsWdMz8y6DElrMXXqVKSmpuLTz44oHelxXpcaeTgvvxh+kpsMGzoU69al47/3HtDip1X0aUa/h/vjV0tfxgu/XYXWrVtLvhp43/np7fsGSG7cygcdO3VGcVmF4lctA597swBdunRVHKOionA9J0/ml1XphZyYq5hlvjEHKJW8dOCgQepZX8nDzp7PQq0Ygp6/DRg4UN3zlnojJCT4vnFju3rdpsfYcIn1gYYAdOjYEYUl5cLNIfZpUfZ56mwm1qxdh5Onz7ty6ltGC3ILy5CTX4LicrPr+sXL17AmbR0OH/lS2TjnH+2X7Q1OShL9+rr8SX0czVXDsY7x8PAQ3+Whahm2Hx0dre53697dxU+3Pfda4er1XDz19CLMmDoRMyb9FCkTkjFjynjMnTsPp89lweFWU7jnqWxv2CPDlU3GxMSoPtk3MRALMf0jtSN9FPXEGi4uPh7z5j+BXf/+Dj47fARnxI4yL17G+axLMv7Zd+TPtK/SW0bUiAN5bcNmZWNd28UjoU0UEmKi0K19grr2zK+fg0WeKZFnG8pXL2ffwPkLl3Dh4hXVJ/smhnnz5ytMxKZsqYn+lPbAec/fv132Cq5eu4G7HfVjnUkmWWGZCbfMDuw79Df4io2FhoUjOCQUQYInLCJK1Xvbdv0BlZJW55cYG40djR3ERGzESKwRkd8tJvI5riV079ETx46fcLVH3/Cl1KPbduzCqytWYdkry/HSy8uwNv01qVVNrhrPpOVXeSUm5BYZUW62Y94TTyp96b6Xv8eMnYDCW2apF0zIK66SvNqixsWocWN7GW9uwQsvvoxlr67AcumTfX/51WmFRT+IsXuPHgrzt3GkjbMG6d2nD3K+yVPvc87v238Qo0aNRnBwsLL9loKPtqF8ZOsoFBTfcs0/YqQvySs2Ib/Uib+gzIwlz7+E2NhY5VOf+OWTuH6zVPhVq/usiUorapz8zLfnX89evVQfnlqf7JsYuNZBTDaN5g3B2rt3H+WDG8vdOE85Z9u0aYMLX19x2l21BYuXLEWrVq1U3qD7L85r4qQ+WGu7+xdipC5yi6qU/koqbbiRX67aS1v/Bp791VL1Oye/AsUVVsXvm0IjyoyWO/gNFf9iEB/N2Mc+db9JLF6CidhM1VbV3gXxBzGCnRwa8jl8l+O0fcdu9bxFHP2TC55yxTHdtvS57MzXAtHxoUQUuunPmUfWokhiwNjxk7D3L5+AlatJptP0n89E0pChKJM8p1oc5vGTFzBi5Ghcvl4Ak8rj6vrPpEEDlE70PvUzsRATsf3bgqcVVh7bBDs51Nch32M7gwcnucbjra3b1ft8luPVtm1btb6i9xcmYvDzRufBE1BkrEZ1Te1tfuIL6Rd3v/u+xI8emDxlqsSyf1b85s7/Jfr/ZCAee+xnSvfpr2egxuZQ8d7lW6Sdark2ZFwKfL091bqEjpHjSizERGzE+NbWHZq9WRUH9zHR1yA5n97c/LZ6Lje/CB06dFDxhu1t274LBYXFOH3mLIYOGyb+0E/VS4bQKPROu4GiaqBabNlYb82Bo3rpWj7efe/P4kc/RalR8mcpgj/+9Cje2fMBzmZlq2fc9ebkZ1H6Tc64Bt+QKERKX+yTfRMDsWwVTMqGBCOxMtfT13DIRV9v1PMRjgVjDBwOZaNeUif7iE+aN/9fXDkhj8NHjiMgwIDwkEAExXZBn00m0Z9D9Getw0+Pg8zH6AaqpcAoFD9TUCq+VrvGOqjBdRrqT+xz1E4T/GO6IEL6Yp/McdyxMCYTI7Fu37lbYT8jOQO5kJO+jsr40bdvP5XT8pjz+Fzlb7mOufT536hrRaXlknvZVVwP4bgEGxDUphP6ZFSiqKphfu5rR7Q/kxYbb19rpNbX+e2ohH90J4RLX+yTfRMDsfAgNmIk1sclH3LWZWbFhZzIjVy9vb3w0zFjVV7F2MK8iDZMX9y+fQepCS45cyi5v3DRMzJe3ogMC0ag4me8K797Ehc/I/yEH/tinwsXPasw8CCm9u3bK4zE+ohgJnZyIBcVD7Vclb520uRHXbofMGCgeoc2zJorITERs2fPdvEOk1yE+tP5FYp9cg5VmBtZT5HrvGc0N3xPl8b4UX/sk30TA7EkJCQqbMTI66w1dLudNHmK4uTOb7Jcq89PXxtnTOF46DqnH9X59X7DqPIwOKxw2Bqp0eU67LWwWOpyJKfaWuc9vuu61wC/UG0uERfjMTHp+BS/Abf5TW4CP93Hsk1+F1CxU+NniOmEgZuNyCxyYNYHdqR+ZofVehsn8VsFf9phO1L+6MDVEuFova1Pu3A6esOGif/hwJ6zNjiEZ4XJyc9suZOf7gudfj28Tmy7F366H2IsXb1mLZKTR2nfAiJd+uu3yYjkdwHDGgf8VgNvn6DHl/heWavOu07aESDX/UXGviv1rcXJwSx+5mZFLXpu4btA5GvA59dtSo9lRitstnr2KTw415jj0X/oeco/wo+2zW91/fo9rO4xbjhjPvkFIiyuE2LTjIjZALR/w4F4dQbOF9gUt6+La9F5ExD3O6CjnIPToHQJOLkv2OdAiFzjM1HCb9huB8qZ6MCKQ5Iixq41qj44luyTfW95e5vC0qdPXzVnXPPvbvyEw7jxE1SsNUlQSkoaovIDPScbOnSYmidbt+0U2/AXfbZGoL8PwuM7Iz7diMQMIGGDA203Aq0F54DtQPoXdiTtdCjcvJ6wwSkxrwMv/tWOp/Y7lM70e+3kHLFOfIPY6trDNnTZDESvMSIivhOCDQEqh6E/4VpUxqY3lU1RqFNiTRoyRNUcHFlyISf9OzH5Dxo8WPy7VcXdn02brnKAnbt/D5PJpOIN5xO/9XDNJCevAL16dENAZCIS15mQ8IaTH3ESLzkErZXz+rrcKIki1FlYuvyud4/PcjyC1joQJ78TZewiErrA28sTH+49oGrpoKBgpUd+g6s0VmHyo1MU1mnTUxR26pBcXHmkVjfExcXhSnaOM8+Xmo5tsOY6ceIEvvy/U2pN+XrOTckhjuHQX/+Gju3bISj6ISSsq0LCRjsSfkdxKEkUrg9tdJ71a+7SbqNTGrrXVr1rF+52ZRsRiV3hI/nJ6xsy8KcP9yrfQmzJUq8dPXoMw4ePUH+npa9X2C8Lh1jh4l5HUI/0j+//8c/qi+TZzK81vfqod1lb2SVvYH7KvxknAgPEz8QkIl70lyg+Qukwo5lE2mKbbDssOgGhwUHwE9tk3089vRBHhFdcXLyqB8mXWImZ2N//rz8JF886NYSTnyemTUtR+QH1/Oslz8FD9M77nMs8Nm/ZqmyB9ViYzIcQgw+iRi9B/OocxKcWiBQ1kxSoNqNGLVZ9cG2Dc406WJW6BsUlpegudQn1Q86LBatDq8U5t+rxs+h5dkCAP/5++KjiUlJWLnac5OIza/Yc9Or1TzAEGOrUjyEB3giNiJZxjkdY62YSaYttqrbr1am0O3Klzqg/YiRWHn///Kji4IbPon+flucdPmKPrJ+qzDVqLK7l5Kq/W6i1gZbKV9Ef63mDyl8jo9RaaHhYSDNLqLNtvR/6eulbX68kJmK7LhiJ1SiYVe3n/D7h+j7tvr+A73JM5kgubrM71yQ5Ns9Jns51Cw9t7ZHryYw9LpE274u49yF9qrUfsSeuvRITsaloamfNM0/V7lrd576/oM7+EI4T593MWXNwq8J4e5350lVszNik6pAxY8dhxIiRGDEy+QHJSNUn+96Y8abC4loXL69UWInZbc7p+0MWNrS/h2PAsXj44f44+JdDsNrqrj3WarXpg5T6q6HERGz8BuOmtzr7e2Settb2Z6XV35/F57n2zzg5XvKBXbvfwbnMi2qvDnP7B82P327YNzEQC3MUYiPGyLrrnvr+rLXaHrtG99fpc9tLs336rV69eql1kAdnm05hn+w7KsrpI4ipgb1NDe2v0/dHPtLY/kg9T2U+yhzQp/7cfwDCPtm3vlbUwDquCzu5NLQH9Nv2t+r1yPcpDazd1tnfKrEjpZF9yvr+5OQf8f7kkY3sT75jf7kca34s+8uJ9TvsL2/w/wNEnhGb3y9tXJOz6fvmpWEglv3E9m3/H/D/4IPa8A=="))
    if len(drawing) == 56 * 56 * 4: open("/usr/share/barista/images/barista-logo-56.rgba", "wb").write(drawing)
    return "own keyboard"
r = change()
print(r if r == "own keyboard" else "Barista's keyboard: " + r)
PY
)"
# Picture quality: the engine only accepts three fixed compression levels (32, 30 and 28). Where it
# checks them, it now reads the level from a gap in its memory (0 = as usual), which padghost.py keeps
# changing: little compression with a still picture and a bit more in motion, so the WiFi doesn't fill up.
say "$(python3 - "$eng.guest" <<'PY'
import struct, sys
p = sys.argv[1]
data = open(p, "rb").read()
old = bytes.fromhex("89c183e1fd83f91cb9200000000f45c1")
def place():
    if data.count(old) != 1: return "not the expected engine"
    code = gap = file_at = None
    where = data.find(old)
    start, = struct.unpack_from("<Q", data, 32)
    for i in range(struct.unpack_from("<H", data, 56)[0]):
        kind, rights, offset, memory, _, filled, total, _ = struct.unpack_from("<IIQQQQQQ", data, start + 56 * i)
        if kind != 1: continue
        if offset <= where < offset + filled: code = where - offset + memory
        if rights & 2 and -(memory + total) % 4096 >= 128:
            gap = (memory + total + 4095 & ~4095) - 64
            file_at = gap - memory + offset
    return (code, gap, file_at) if code and gap else "no gap"
r = place()
if isinstance(r, tuple):
    # mov ecx,[gap]; test ecx,ecx; cmovne eax,ecx; nop
    new = b"\x8b\x0d" + struct.pack("<i", r[1] - r[0] - 6) + bytes.fromhex("85c90f45c10f1f440000")
    data = bytearray(data.replace(old, new))
    # That page is loaded whole from the file: the gap must be 0 there too (it's neither code nor data).
    if r[2] + 4 <= len(data): data[r[2]:r[2] + 4] = bytes(4)
    open(p, "wb").write(data)
    open("/run/quality", "w").write("%d %d %s" % (r[0], r[1], new.hex()))
    print("own quality")
else:
    print("Barista's quality:", r)
PY
)"
# Open Barista's menu from ours: the app sends a message and here a SYNC press is simulated.
cat > /opt/barista-test/padghost.py <<'PY'
import ctypes, os, re, socket, struct, time
ESCAPE = re.compile(rb"(\0\0)(?=[\0-\3])")
CONSOLE, GAMEPAD, PORT = "192.168.1.10", "192.168.1.11", 50022

def input_socket():
    """The socket Barista receives the buttons through, shared with its process."""
    libc = ctypes.CDLL(None, use_errno=True)
    for pid in filter(str.isdigit, os.listdir("/proc")):
        try:
            if "barista-engine" not in os.readlink("/proc/%s/exe" % pid): continue
            process = os.pidfd_open(int(pid))
        except OSError:
            continue
        try:
            for fd in os.listdir("/proc/%s/fd" % pid):
                try:
                    if not os.readlink("/proc/%s/fd/%s" % (pid, fd)).startswith("socket:"): continue
                except OSError:
                    continue
                copy = libc.syscall(438, process, int(fd), 0)  # pidfd_getfd
                if copy < 0: continue
                s = socket.socket(fileno=copy)
                try:
                    if s.family == socket.AF_INET and s.getsockname() == (CONSOLE, PORT): return s
                except OSError:
                    pass
                s.close()
        finally:
            os.close(process)
    raise OSError("can't find Barista's input")

def press_sync(report):
    report = bytearray(report)
    report[2], report[3] = 0, 1  # SYNC only
    report[80] &= 0x0f           # no L3, R3 or TV (the low bits are the NFC state)
    udp = struct.pack("!HHHH", PORT + 100, PORT, 8 + len(report), 0) + bytes(report)
    ip = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + len(udp), 0, 0, 64, 17, 0, socket.inet_aton(GAMEPAD), socket.inet_aton(CONSOLE))
    with input_socket() as s, socket.socket(socket.AF_INET, socket.SOCK_RAW, socket.IPPROTO_RAW) as raw:
        # Barista only listens on the antenna; unbind it for a moment so this reaches it from here.
        antenna = s.getsockopt(socket.SOL_SOCKET, socket.SO_BINDTODEVICE, 16)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_BINDTODEVICE, b"\0")
        try:
            raw.sendto(ip + udp, (CONSOLE, 0))
        finally:
            s.setsockopt(socket.SOL_SOCKET, socket.SO_BINDTODEVICE, antenna)

class Quality:
    """Chooses how much to compress by looking at how much of the picture changes."""
    MOTION = (0, 26, 22)  # compression in motion for each setting: normal, high, maximum
    STILL, NORMAL = 18, 28

    def __init__(self):
        self.level, self.qp, self.memory = 1, self.NORMAL, None
        self.pieces, self.changing, self.seen, self.share = {}, 0, 0, 1.0
        self.seen_at = self.stepped = self.reported = 0
        self.counts = {}
        try:
            code, self.gap, new = open("/run/quality").read().split()
            new = bytes.fromhex(new)
            for pid in filter(str.isdigit, os.listdir("/proc")):
                try:
                    if "barista-engine" not in os.readlink("/proc/%s/exe" % pid): continue
                    base = int(open("/proc/%s/maps" % pid).readline().split("-")[0], 16)
                    memory = open("/proc/%s/mem" % pid, "r+b", buffering=0)
                except OSError:
                    continue
                memory.seek(base + int(code))
                if memory.read(len(new)) == new:
                    self.memory, self.gap = memory, base + int(self.gap)
                    break
                memory.close()
        except Exception as e:
            print("PADGHOST quality:", e, flush=True)

    def set_qp(self, qp):
        self.qp = qp
        try:
            self.memory.seek(self.gap)
            self.memory.write(struct.pack("<I", qp if self.level else 0))
        except (OSError, ValueError) as e:
            print("PADGHOST quality:", e, flush=True)
            self.memory = None

    def target(self):
        motion = self.MOTION[self.level]
        for share, qp in ((.5, motion), (.2, 24), (.08, 20)):
            if self.share > share: return min(qp, motion)
        return self.STILL

    def look(self, data):
        """With each message from the app, before handing it to Barista."""
        if not self.memory or not self.level: return
        now = time.monotonic()
        if data[4:8] == b"\x01\0\0\0":
            place, piece = data[12:16], data[16:]
            if place == b"\0\0\0\0": self.changing = self.seen = 0
            self.seen += 1
            self.changing += self.pieces.get(place) != piece
            self.pieces[place] = piece
            self.seen_at = now
            share = self.changing / 38  # 622080 bytes, 16384 at a time
            # If it moves, go up right away, before Barista has the whole picture.
            if share > self.share or self.seen == 38: self.share = share
        elif now - self.seen_at > .05: self.share = 0.0  # the app sends nothing: it's still
        qp = self.target()
        # Go towards less compression little by little, so the detail isn't sent all at once.
        if qp < self.qp:
            if now - self.stepped < .016: return
            qp = max(qp, self.qp - 2)
        if qp != self.qp:
            self.stepped = now
            self.set_qp(qp)
        self.counts[qp] = self.counts.get(qp, 0) + 1
        if now - self.reported > 5:
            total = sum(self.counts.values())
            with open("/dev/ttyS1", "w") as f:
                f.write("QUALITY level=%d now=%d %s\n" % (self.level, qp, " ".join("%d:%d%%" % (k, 100 * v // total) for k, v in sorted(self.counts.items()))))
            self.reported, self.counts = now, {}

    def close(self):
        if self.memory:
            self.level = 0
            self.set_qp(self.NORMAL)
            if self.memory: self.memory.close()
            self.memory = None

class Camera:
    """Turns on the GamePad camera and collects its video (640x480, H.264). Off until asked for."""
    SWITCH = 0x573c0, bytes.fromhex("f30f1efa488b47084086b0bc060000c3")  # RuntimeTransport::set_camera_enabled
    CLASS = 0x598e6, bytes.fromhex("488d05c3b20700"), 0xd4bb0                 # where that class's table is set
    SPS = bytes.fromhex("0000000167640020ac2b40501ec8")
    PPS = bytes.fromhex("0000000168ee060ce8")

    def __init__(self):
        self.ear = self.place = self.pause = None
        self.reset()

    def reset(self):
        self.pieces, self.inside, self.keyframe, self.primed, self.last, self.number = bytearray(), False, False, False, None, 0
        self.frames = self.lost = self.packets = 0
        self.dirty, self.started = False, time.monotonic()
        self.good = self.started

    def say(self, text):
        with open("/dev/ttyS1", "w") as f: f.write("CAMERA %s\n" % text)

    def find_switch(self, pid, base, sockets):
        """The object that talks to the GamePad, inside the engine's memory."""
        with open("/proc/%s/mem" % pid, "rb", buffering=0) as mem:
            def read(where, size):
                mem.seek(where)
                return mem.read(size)
            for where, expected in (self.SWITCH, self.CLASS[:2]):
                if read(base + where, len(expected)) != expected: raise OSError("not the expected engine")
            table, places = struct.pack("<Q", base + self.CLASS[2]), set()
            for line in open("/proc/%s/maps" % pid):
                span, rights = line.split()[:2]
                if not rights.startswith("rw") or "[v" in line: continue
                a, b = (int(x, 16) for x in span.split("-"))
                while a < b:
                    try: chunk = read(a, min(b - a, 1 << 22))
                    except OSError: break
                    if not chunk: break
                    i = chunk.find(table)
                    while i >= 0:
                        if not (a + i) & 7:
                            try:
                                obj, = struct.unpack("<Q", read(a + i + 8, 8))
                                inside = read(obj, 0x808)
                                numbers = set(struct.unpack("<514i", inside))
                                if len(inside) == 0x808 and {inside[0x6bc], inside[0x6bd]} <= {0, 1, 255} and sockets <= numbers: places.add(obj + 0x6bc)
                            except (OSError, struct.error, OverflowError):
                                pass
                        i = chunk.find(table, i + 1)
                    a += len(chunk)
            if len(places) != 1: raise OSError("%d places" % len(places))
            return places.pop()

    def engine(self):
        for pid in filter(str.isdigit, os.listdir("/proc")):
            try:
                if "barista-engine" not in os.readlink("/proc/%s/exe" % pid): continue
                base = int(open("/proc/%s/maps" % pid).readline().split("-")[0], 16)
            except OSError:
                continue
            return pid, base
        raise OSError("can't find the engine")

    def write(self, value):
        with open("/proc/%s/mem" % self.place[0], "r+b", buffering=0) as mem:
            mem.seek(self.place[1])
            mem.write(bytes([value]))

    def turn_on(self):
        if self.ear: return
        with input_socket() as s:
            antenna = s.getsockopt(socket.SOL_SOCKET, socket.SO_BINDTODEVICE, 16).rstrip(b"\0").decode()
        pid, base = self.engine()
        # That object's network sockets: they identify it beyond doubt.
        sockets = set()
        ports = {"%04X" % p for p in (50020, 50021, 50022, 50023)}
        inodes = {l.split()[9] for l in open("/proc/%s/net/udp" % pid) if l.split()[1].split(":")[-1] in ports}
        for fd in os.listdir("/proc/%s/fd" % pid):
            try: link = os.readlink("/proc/%s/fd/%s" % (pid, fd))
            except OSError: continue
            if link.startswith("socket:[") and link[8:-1] in inodes: sockets.add(int(fd))
        if len(sockets) != 4: raise OSError("the engine is not running")
        self.place = pid, self.find_switch(pid, base, sockets)
        self.reset()
        ear = socket.socket(socket.AF_PACKET, socket.SOCK_DGRAM, 0)
        try:
            # Only UDP to port 50020: the rest isn't even copied.
            bpf = b"".join(struct.pack("HBBI", *x) for x in ((0x30, 0, 0, 9), (0x15, 0, 4, 17), (0xb1, 0, 0, 0), (0x48, 0, 0, 2), (0x15, 0, 1, 50020), (6, 0, 0, 65535), (6, 0, 0, 0)))
            memory = ctypes.create_string_buffer(bpf)
            ear.setsockopt(socket.SOL_SOCKET, 26, struct.pack("HP", 7, ctypes.addressof(memory)))
            ear.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 20)
            ear.setblocking(False)
            ear.bind((antenna, 0x0800))
            self.write(1)
        except BaseException:
            ear.close()
            raise
        self.ear, self.reported, self.pause, self.patience, self.calm = ear, time.monotonic(), None, 1.5, 5
        self.say("on, using %s" % antenna)

    def turn_off(self):
        if not self.ear: return
        self.ear.close()
        self.ear = None
        try: self.write(0)
        except OSError as e: self.say("turning off: %s" % e)
        self.say("off: %d packets, %d frames, %d lost" % (self.packets, self.frames, self.lost))
    close = turn_off

    def ears(self): return [self.ear] if self.ear else []

    def watch(self):
        """The GamePad only sends one full frame, when the camera turns on; the rest are changes on top of it.
        If that one is lost there's no video, and if another is lost the picture stays dirty: turn it off and on again."""
        if not self.ear: return
        now = time.monotonic()
        try:
            if self.pause:
                if now < self.pause: return
                self.pause = None
                self.reset()
                self.write(1)
                return
            if now - self.good > self.patience:
                reason, self.patience = "no full frame arrives", min(self.patience * 2, 10)
            elif self.dirty and now - self.started > self.calm:
                reason, self.calm = "dirty picture", 5 if now - self.started > 60 else min(self.calm * 2, 60)
            else: return
            self.say("restarting (%s): %d packets, %d frames, %d lost" % (reason, self.packets, self.frames, self.lost))
            self.write(0)
            self.pause = now + 1
        except OSError as e:
            self.say("restarting: %s" % e)
            self.turn_off()

    def packet(self, p):
        """Joins the packets of a frame and puts back the headers the GamePad leaves out."""
        if len(p) < 16 or p[0] & 0xf0 != 0xf0: return None
        length = (p[2] & 7) << 8 | p[3]
        if 16 + length > len(p): return None
        order = (p[0] & 3) << 8 | p[1]
        if self.last is not None and order != (self.last + 1) & 0x3ff and self.inside:
            self.inside = False
            self.lost += 1
            self.dirty = True
        elif self.last is not None and order != (self.last + 1) & 0x3ff: self.dirty = True
        self.last = order
        if p[2] & 0x40: self.pieces, self.inside, self.keyframe = bytearray(), True, 0x80 in p[8:16]
        if not self.inside: return None
        self.pieces += p[16:16 + length]
        if not p[2] & 0x10: return None
        self.inside = False
        if self.keyframe: self.primed, self.number = True, 0
        elif not self.primed:
            self.lost += 1
            return None
        header = 0x25b804ff if self.keyframe else 0x21e003ff | self.number << 13
        self.number = self.number + 1 & 255
        self.frames += 1
        self.good, self.patience = time.monotonic(), 1.5
        return (self.SPS + self.PPS if self.keyframe else b"") + b"\0\0\0\1" + struct.pack(">I", header) + ESCAPE.sub(b"\\1\3", bytes(self.pieces))

    def read(self):
        """Messages for the app with the complete frames."""
        for _ in range(64):
            try: ip = self.ear.recv(4096)
            except BlockingIOError: break
            if self.pause: continue
            self.packets += 1
            frame = self.packet(ip[(ip[0] & 15) * 4 + 8:])
            if frame:
                for i in range(0, len(frame), 16000):
                    piece = struct.pack("<II", len(frame), i) + frame[i:i + 16000]
                    yield struct.pack("<I", 16 + len(piece)) + b"MUG1" + struct.pack("<III", 101, 0, 0) + piece
        if time.monotonic() - self.reported > 5:
            self.reported = time.monotonic()
            self.say("%d packets, %d frames, %d lost" % (self.packets, self.frames, self.lost))

def handle(data, report, quality=None, camera=None):
    """A reply if the message was ours; None if it's for Barista."""
    if data[4:8] != b"\x08\0\0\0" or b"padghost:" not in data: return None
    try:
        if b"padghost:quality=" in data:
            level = data[data.index(b"quality=") + 8] - 48
            if quality and 0 <= level <= 2:
                quality.level = level
                if quality.memory: quality.set_qp(quality.NORMAL)
        elif b"padghost:camera=" in data:
            if camera:
                try:
                    if data[data.index(b"camera=") + 7] == 49: camera.turn_on()
                    else: camera.turn_off()
                except Exception as e:
                    camera.say("can't: %s" % e)
        else:
            press_sync(report)
    except Exception as e:
        print("PADGHOST menu:", e, flush=True)
    return struct.pack("<I", 20) + b"MUG1" + struct.pack("<I", 10) + data[8:12] + struct.pack("<II", 0, 1)
PY
python3 - <<'PY'
p = "/opt/barista-test/media.py"
s = open(p).read()
a = '                write_all(port, struct.pack("<I", len(data)) + data)\n'
b = '                data = receive(port, length, 2)\n'
if s.count(a) == 1 and s.count(b) == 1:
    s = s.replace(a, a + '                if data[4:8] == b"\\x05\\0\\0\\0": report = data[16:144]\n')
    s = s.replace(b, b + '                quality.look(data)\n                answer = padghost.handle(data, report, quality, camera)\n                if answer:\n                    write_all(port, answer)\n                    continue\n')
    s = s.replace("import hashlib\n", "import hashlib\nimport padghost\n", 1).replace("        while True:\n            readable", "        report = bytes(128)\n        heartbeat = 0\n        while True:\n"
        # The app can't know this connection was cut (QEMU keeps its own open): tell it every second.
        "            camera.watch()\n"
        "            if time.monotonic() > heartbeat:\n                write_all(port, struct.pack('<I', 16) + b'MUG1' + struct.pack('<III', 100, 0, 0))\n                heartbeat = time.monotonic() + 1\n"
        "            readable", 1)
    c = "select.select([mug, port], [], [], 5)[0]"
    assert s.count(c) == 1
    s = s.replace(c, "select.select([mug, port] + camera.ears(), [], [], 5)[0]")
    s = s.replace("            if mug in readable:\n", "            if camera.ear in readable:\n                for message in camera.read(): write_all(port, message)\n            if mug in readable:\n", 1)
    s = s.replace("    with socket.socket(socket.AF_UNIX", "    quality, camera = padghost.Quality(), padghost.Camera()\n    with contextlib.closing(quality), contextlib.closing(camera), socket.socket(socket.AF_UNIX", 1).replace("import hashlib\n", "import contextlib\nimport hashlib\n", 1)
    compile(s, p, "exec")
    open(p, "w").write(s)
PY
say "Barista menu: $(grep -c padghost /opt/barista-test/media.py) changes"
sed -i 's/timeout=30)/timeout=150)/' /opt/barista-test/radio.py
say "own idle picture: ${idle:-no}"
say "engine: $family $(grep -c /run/channel "$eng") changes"
say "hostapd=$bin $("$bin" -v 2>&1 | head -1)"
(
    dmesg -w | grep --line-buffered -v 'select read' | grep --line-buffered -iE 'rtw|vhci|usb [0-9]|cfg80211|wl|firmware' | sed -u 's/^/DMESG /' >&3 &
    # Leave out keys and packet dumps: only states and errors matter.
    tail -n +1 -F /run/hostapd-diag.log 2>/dev/null |
        grep --line-buffered -viE 'hexdump|psk|passphrase|key=|pin' | sed -u 's/^/HOSTAPD /' >&3 &
    journalctl -f -n +1 -u barista.service -o cat | sed -u 's/^/SERVICE /' >&3 &
    # Turning on the AX9U over USB/IP takes longer than the 20 s Barista waits. A
    # monitor interface that is always up keeps the chip from turning off between steps.
    (
        until phy=$(ls /sys/class/ieee80211 2>/dev/null | grep .); do sleep 0.2; done
        t=$(date +%s%N)
        iw phy "$phy" info | grep -qE '\* 5[0-9]{3}(\.0)? MHz' || { echo "NO5GHZ"; exit; }
        [ $family = rtw89 ] && iw phy "$phy" interface add antenna0 type monitor flags none 2>&1
        [ $family = rtw89 ] && ip link set antenna0 up 2>&1
        iw reg set @COUNTRY@; sleep 1
        # Channel 149 if the country allows it; otherwise, 36.
        usable() { iw phy "$phy" info | grep -E "\\* $1(\.0)? MHz" | grep -qvE 'disabled|no IR|radar'; }
        usable 5745 || { usable 5180 && echo 36 > /run/channel; }
        echo "channel $(cat /run/channel) in @COUNTRY@"
        [ $family = rtw89 ] || { echo "READY"; exit; }
        echo "antenna0 on after $(( ($(date +%s%N) - t) / 1000000 )) ms: $(cat /sys/class/net/antenna0/flags) $(iw dev antenna0 info | grep -o 'channel.*')"
        mountpoint -q /sys/kernel/debug || mount -t debugfs none /sys/kernel/debug
        python3 /run/clock.py >&3 2>&1 &
        sleep 1
        echo "READY"
    ) 2>&1 | sed -u 's/^/ANTENNA /' >&3 &
    until ls /var/log/barista/private/*.log >/dev/null 2>&1; do sleep 1; done
    tail -n +1 -F /var/log/barista/private/*.log 2>/dev/null |
        grep --line-buffered -viE 'hostapd\[|hostapd raw|hexdump|psk|passphrase|key=|pin|nl80211|credential' | sed -u 's/^/ENGINE /' >&3 &
    # The listeners (antenna0, drcdtsf) make the chip deliver ~2600 packets/s instead of
    # ~180. With the network running and our own clock they aren't needed; antenna0 returns if the network stops.
    # They're left alone while pairing: when it ends, Barista takes the network down for a moment to set the normal one,
    # and without any listener the chip would turn off and freeze.
    normal() { grep -a '^=== .*hostapd -dd' /run/hostapd-diag.log 2>/dev/null | tail -n 1 | grep -q 'drcd-runtime'; }
    [ $family = rtw89 ] && while sleep 1; do
        if normal && [ "$(cat /sys/class/net/wlan0/operstate 2>/dev/null)" = up ] && iw dev wlan0 info 2>/dev/null | grep -q 'type AP'; then
            for i in drcdtsf antenna0; do
                [ $(( $(cat /sys/class/net/$i/flags 2>/dev/null || echo 0) & 1 )) = 1 ] && ip link set $i down && echo "LISTENER $(date +%T) $i off"
            done
            quiet=1
        elif [ "$quiet" = 1 ]; then
            quiet=
            echo "LISTENER $(date +%T) the network stopped: antenna0 on"
            ip link set antenna0 up
        fi
    done >&3 2>&1 &
    # How much is sent and received: tells a GamePad that is off from a stuck D-Link.
    while sleep 5; do
        echo "TRAFFIC $(date +%T) $(for i in wlan0 antenna0 drcdtsf; do
            s=/sys/class/net/$i/statistics; [ -e $s ] && echo "$i rx=$(cat $s/rx_packets) tx=$(cat $s/tx_packets) err=$(cat $s/tx_errors);"; done | tr '\n' ' ')"
    done >&3 2>/dev/null &
    last=
    while sleep 20; do
        now=$( (iw reg get; iw dev; rfkill list; for p in /sys/class/ieee80211/*; do
            iw phy "${p##*/}" info | grep -E '\* 5[0-9]{3}(\.0)? MHz'; done) 2>&1 | grep -v 'addr ')
        [ "$now" = "$last" ] || { echo "$now" | sed 's/^/STATE /' >&3; last=$now; }
    done
) </dev/null >/dev/null 2>&1 &
exec /bin/sh /opt/barista-test/check.sh
