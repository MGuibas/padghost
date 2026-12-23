#!/bin/sh
# Sustituye a dispatch.sh solo en memoria (el disco se abre con snapshot=on).
# Copia al registro lo que dicen el driver WiFi y hostapd, y sigue con el arranque normal.
exec 3>/dev/ttyS1
# rtw89: chips WiFi 6 de Realtek, como el AX9U. Los demas usan el arranque normal de Barista:
# los ajustes de abajo (reloj del chip, esperas, monitor) solo valen para rtw89.
familia=@FAMILIA@
echo 149 > /run/canal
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
base64 -d > /run/reloj.py <<'RELOJ'
@RELOJ@
RELOJ
# Imagen de espera propia (864x480 I420). Si no llega entera se deja la de Barista: con otro
# tamano el motor no arrancaria.
base64 -d <<'ESPERA' | gzip -d > /run/padghost.i420
@ESPERA@
ESPERA
espera=
[ "$(stat -c %s /run/padghost.i420)" = 622080 ] && espera='BARISTA_IDLE_I420=/run/padghost.i420'
# Nombre fijo: Barista puede leer "wlan0" justo antes de que udev lo cambie.
mkdir -p /etc/systemd/network
printf '[Match]\nOriginalName=wlan*\n[Link]\nNamePolicy=keep\nName=wlan0\n' > /etc/systemd/network/00-antena.link
udevadm control --reload
if [ $familia = rtw89 ]; then
# Que NetworkManager no encienda y apague la antena por su cuenta (24 s cada vez).
printf '[keyfile]\nunmanaged-devices=interface-name:wlan0;interface-name:antena0\n' > /etc/NetworkManager/conf.d/99-antena.conf
nmcli general reload conf
fi
# Un solo canal (149) y 10 minutos para emparejar: cambiar de canal tarda demasiado.
eng=$(dpkg-query -L barista | grep '/barista-engine$')
if [ $familia = rtw89 ]; then
    extra='DRCD_PAIR_CHANNEL_SWEEP=0 DRCD_PAIR_WINDOW_SECONDS=600 DRCD_TSF_FILE=/run/tsf'
else
    extra=
fi
sed -i "s|^exec \"\$0.guest\"|export DRCD_AP_CHANNEL=\$(cat /run/canal) $extra $espera\n&|" "$eng"
# Barista espera 20 s a que la red se encienda y el AX9U necesita unos 22: darle 60 (a todos).
say "$(python3 - "$eng.guest" $familia <<'PY'
import re, sys
p = sys.argv[1]
data, n = re.subn(rb"\xb9\x14\0\0\0(?=\xbe[\x07\x0d]\0\0\0\x48)", b"\xb9\x3c\0\0\0", open(p, "rb").read())
# Sin mando, Barista rehace la red cada 5 s; con este adaptador casi nunca estaria
# disponible. AutomaticCycleConfig: check_duration 5 -> 120 s (pairing_duration, 20, igual).
old = (5).to_bytes(8, "little") + (20).to_bytes(8, "little")
c = data.count(old)
if sys.argv[2] == "rtw89": data = data.replace(old, (120).to_bytes(8, "little") + (20).to_bytes(8, "little"))
if n == 3 and c == 1:
    open(p, "wb").write(data)
print("limites cambiados" if n == 3 and c == 1 else "limites NO cambiados: %d y %d sitios" % (n, c))
PY
)"
# HOME para nuestro menu: el de Barista pasa a abrirse con SYNC (que con el mando en marcha no se usa)
# y HOME ya no se borra de lo que recibe la app. Si el binario no es el esperado, no se toca nada.
say "$(python3 - "$eng.guest" <<'PY'
import sys
p = sys.argv[1]
data = open(p, "rb").read()
cambios = (("4584f6410f95c0f644240802", "4584f6410f95c0f644240801"), ("31c031f631c94183e402", "31c031f631c94183e400"))
if all(data.count(bytes.fromhex(a)) == 1 for a, b in cambios):
    for a, b in cambios: data = data.replace(bytes.fromhex(a), bytes.fromhex(b))
    open(p, "wb").write(data)
    print("HOME propio")
else:
    print("HOME de Barista")
PY
)"
# Abrir el menu de Barista desde el nuestro: la app manda un aviso y aqui se simula una pulsacion de SYNC.
cat > /opt/barista-test/padghost.py <<'PY'
import ctypes, os, socket, struct
CONSOLA, MANDO, PUERTO = "192.168.1.10", "192.168.1.11", 50022

def entrada():
    """El socket por el que Barista recibe los botones, compartido con su proceso."""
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
                    if s.family == socket.AF_INET and s.getsockname() == (CONSOLA, PUERTO): return s
                except OSError:
                    pass
                s.close()
        finally:
            os.close(process)
    raise OSError("no encuentro la entrada de Barista")

def pulsar(report):
    report = bytearray(report)
    report[2], report[3] = 0, 1  # solo SYNC
    report[80] &= 0x0f           # sin L3, R3 ni TV (abajo va el estado NFC)
    udp = struct.pack("!HHHH", PUERTO + 100, PUERTO, 8 + len(report), 0) + bytes(report)
    ip = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + len(udp), 0, 0, 64, 17, 0, socket.inet_aton(MANDO), socket.inet_aton(CONSOLA))
    with entrada() as s, socket.socket(socket.AF_INET, socket.SOCK_RAW, socket.IPPROTO_RAW) as raw:
        # Barista solo escucha en la antena; un momento sin esa atadura para que le llegue desde aqui.
        antena = s.getsockopt(socket.SOL_SOCKET, socket.SO_BINDTODEVICE, 16)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_BINDTODEVICE, b"\0")
        try:
            raw.sendto(ip + udp, (CONSOLA, 0))
        finally:
            s.setsockopt(socket.SOL_SOCKET, socket.SO_BINDTODEVICE, antena)

def atender(data, report):
    """Respuesta si el mensaje era nuestro; None si es para Barista."""
    if data[4:8] != b"\x08\0\0\0" or b"padghost:barista" not in data: return None
    try:
        pulsar(report)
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
    s = s.replace(b, b + '                answer = padghost.atender(data, report)\n                if answer:\n                    write_all(port, answer)\n                    continue\n')
    s = s.replace("import hashlib\n", "import hashlib\nimport padghost\n", 1).replace("        while True:\n            readable", "        report = bytes(128)\n        while True:\n            readable", 1)
    compile(s, p, "exec")
    open(p, "w").write(s)
PY
say "menu de Barista: $(grep -c padghost /opt/barista-test/media.py) cambios"
sed -i 's/timeout=30)/timeout=150)/' /opt/barista-test/radio.py
say "espera propia: ${espera:-no}"
say "motor: $familia $(grep -c /run/canal "$eng") ajustes"
say "hostapd=$bin $("$bin" -v 2>&1 | head -1)"
(
    dmesg -w | grep --line-buffered -v 'select read' | grep --line-buffered -iE 'rtw|vhci|usb [0-9]|cfg80211|wl|firmware' | sed -u 's/^/DMESG /' >&3 &
    # Fuera claves y volcados de paquetes: solo interesan los estados y errores.
    tail -n +1 -F /run/hostapd-diag.log 2>/dev/null |
        grep --line-buffered -viE 'hexdump|psk|passphrase|key=|pin' | sed -u 's/^/HOSTAPD /' >&3 &
    journalctl -f -n +1 -u barista.service -o cat | sed -u 's/^/SERVICIO /' >&3 &
    # Encender el AX9U por USB/IP tarda mas que los 20 s que espera Barista. Una
    # interfaz monitor siempre activa evita que el chip se apague entre pasos.
    (
        until phy=$(ls /sys/class/ieee80211 2>/dev/null | grep .); do sleep 0.2; done
        t=$(date +%s%N)
        iw phy "$phy" info | grep -qE '\* 5[0-9]{3}(\.0)? MHz' || { echo "SIN5GHZ"; exit; }
        [ $familia = rtw89 ] && iw phy "$phy" interface add antena0 type monitor flags none 2>&1
        [ $familia = rtw89 ] && ip link set antena0 up 2>&1
        iw reg set @PAIS@; sleep 1
        # Canal 149 si el pais lo permite; si no, el 36.
        libre() { iw phy "$phy" info | grep -E "\\* $1(\.0)? MHz" | grep -qvE 'disabled|no IR|radar'; }
        libre 5745 || { libre 5180 && echo 36 > /run/canal; }
        echo "canal $(cat /run/canal) en @PAIS@"
        [ $familia = rtw89 ] || { echo "LISTA"; exit; }
        echo "antena0 encendida en $(( ($(date +%s%N) - t) / 1000000 )) ms: $(cat /sys/class/net/antena0/flags) $(iw dev antena0 info | grep -o 'channel.*')"
        mountpoint -q /sys/kernel/debug || mount -t debugfs none /sys/kernel/debug
        python3 /run/reloj.py >&3 2>&1 &
        sleep 1
        echo "LISTA"
    ) 2>&1 | sed -u 's/^/ANTENA /' >&3 &
    until ls /var/log/barista/private/*.log >/dev/null 2>&1; do sleep 1; done
    tail -n +1 -F /var/log/barista/private/*.log 2>/dev/null |
        grep --line-buffered -viE 'hostapd\[|hostapd raw|hexdump|psk|passphrase|key=|pin|nl80211|credential' | sed -u 's/^/MOTOR /' >&3 &
    # Las escuchas (antena0, drcdtsf) hacen que el chip entregue ~2600 paquetes/s en vez de
    # ~180. Con la red en marcha y el reloj propio sobran; antena0 vuelve si la red se para.
    # Al emparejar no se tocan: al terminar, Barista baja la red un momento para poner la normal,
    # y sin ninguna escucha el chip se apagaria y se quedaria bloqueado.
    normal() { grep -a '^=== .*hostapd -dd' /run/hostapd-diag.log 2>/dev/null | tail -n 1 | grep -q 'drcd-runtime'; }
    [ $familia = rtw89 ] && while sleep 1; do
        if normal && [ "$(cat /sys/class/net/wlan0/operstate 2>/dev/null)" = up ] && iw dev wlan0 info 2>/dev/null | grep -q 'type AP'; then
            for i in drcdtsf antena0; do
                [ $(( $(cat /sys/class/net/$i/flags 2>/dev/null || echo 0) & 1 )) = 1 ] && ip link set $i down && echo "ESCUCHA $(date +%T) $i apagada"
            done
            quieta=1
        elif [ "$quieta" = 1 ]; then
            quieta=
            echo "ESCUCHA $(date +%T) la red se ha parado: antena0 encendida"
            ip link set antena0 up
        fi
    done >&3 2>&1 &
    # Cuanto se envia y recibe: distingue un mando apagado de un D-Link atascado.
    while sleep 5; do
        echo "TRAFICO $(date +%T) $(for i in wlan0 antena0 drcdtsf; do
            s=/sys/class/net/$i/statistics; [ -e $s ] && echo "$i rx=$(cat $s/rx_packets) tx=$(cat $s/tx_packets) err=$(cat $s/tx_errors);"; done | tr '\n' ' ')"
    done >&3 2>/dev/null &
    last=
    while sleep 20; do
        now=$( (iw reg get; iw dev; rfkill list; for p in /sys/class/ieee80211/*; do
            iw phy "${p##*/}" info | grep -E '\* 5[0-9]{3}(\.0)? MHz'; done) 2>&1 | grep -v 'addr ')
        [ "$now" = "$last" ] || { echo "$now" | sed 's/^/ESTADO /' >&3; last=$now; }
    done
) </dev/null >/dev/null 2>&1 &
exec /bin/sh /opt/barista-test/check.sh
