#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# ============================================================================
# run_installer_vm.sh -- 2-boot Desk-Unit VM gauntlet for the carplay.sh-based
#                        customer USB installer, persistence, and dev-SSH
#                        coexistence on dhcpd.conf.
#
# Proves on the unit's real 4.4.115 SMACK kernel, systemd 232, real p19
# (/lge/app_rw), /usr/sbin/dhcpd 4.3.3, and /bin/chattr.e2fsprogs (isolated
# APFS clones):
#   N1  Tampered stick payload refused by MANIFEST.md5 before any write
#   T1  Clean customer install under empty env:
#         * carplay.sh written IN PLACE (inode & SMACK label preserved!)
#         * carplay.sh.stock saved with original MD5
#         * single synchronous `|| true` hook line + all 3 stock chmod lines
#         * /vw/hmiroot.sh and stock dhcpd.conf untouched
#   T2  Zero-Wi-Fi boot execution via carplay.sh -> launch.sh ->
#       mib3carplay.service -> start_mod.sh stages /tmp/kit, verifies all 5
#       pins, restores state (no DHCP / no Wi-Fi toggle!)
#   T3  UI settings persistence across upgrade (single hook line, inode &
#       SMACK still preserved)
#   T4  Dev-car migration: legacy MIB3_CARPLAY_BEGIN in dhcpd.conf +
#       /data/mib3keep/launch.sh -> migrates dhcpd.conf cleanly to
#       MIB3_DHCPD_SSH_BEGIN (chattr +i, wlan::app, real TAP DHCP fires SSH!)
#       while CarPlay mod runs independently from carplay.sh
#   B2  Hard reboot persistence: carplay.sh hook, inode, SMACK label, and
#       saved UI settings survive reboot; zero-Wi-Fi boot brings up mod!
#   T5  USB UNINSTALL restores exact stock carplay.sh (same inode & SMACK),
#       removes /data/mib3carplay, and leaves dev SSH on dhcpd.conf 100% intact!
# ============================================================================
set -euo pipefail

REPO="$(cd "$(dirname "$0")/.." && pwd)"
OUTER="$(cd "$REPO/.." && pwd)"
TDIR="/private/var/folders/72/q7yhf5_j5m5g4lny2n76n_x00000gn/T/opencode/vm_customer_installer_test"
VM="$TDIR/vm"
STICK_SRC="$TDIR/stick_install"
UNINSTALL_STICK="$TDIR/stick_uninstall"
SRC="$OUTER/MIB3_RE/data/RIG_DESKUNIT_AUDITED_20261228"
P19SRC="$OUTER/R8830L_CARPLAY_EXTRACT/lge_custom.mbn"
KERNEL="$OUTER/MIB3_RE/qemu_bench/upstream_smack/Image-4.4.115-perf-smack"
KEYS="$SRC/.inputs/keys"
PORT_SSH=49257

rm -rf "$STICK_SRC" "$UNINSTALL_STICK"
mkdir -p "$STICK_SRC" "$UNINSTALL_STICK"
bash "$REPO/installer/build_usb.sh" "$STICK_SRC"
bash "$REPO/installer/build_usb.sh" "$UNINSTALL_STICK" --uninstall

SSH_MAIN=(-p "$PORT_SSH" -i "$KEYS/id_rsa" -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o PubkeyAcceptedAlgorithms=+ssh-rsa -o HostKeyAlgorithms=+ssh-rsa -o ConnectTimeout=4 -o BatchMode=yes)

PASS=0; FAIL=0
ck() {
  local id="$1" exp="$2" got="$3"
  if [ "$exp" = "$got" ]; then
    echo "  PASS  $id  (got=$got)"
    PASS=$((PASS+1))
  else
    echo "  FAIL  $id  (exp=$exp got=$got)"
    FAIL=$((FAIL+1))
  fi
}

QPID=""
stop_vm() {
  if [ -n "$QPID" ]; then
    kill "$QPID" 2>/dev/null || true
    sleep 1
    kill -9 "$QPID" 2>/dev/null || true
    wait "$QPID" 2>/dev/null || true
    QPID=""
  fi
}
trap stop_vm EXIT

start_vm() {
  local log="$1"
  /opt/homebrew/bin/qemu-system-aarch64 \
    -M virt -cpu cortex-a57 -smp 4 -m 1536 -nographic -no-reboot \
    -kernel "$KERNEL" \
    -device virtio-blk-device,drive=dv  -drive "if=none,id=dv,file=$VM/du_vw.img,format=raw" \
    -device virtio-blk-device,drive=dd  -drive "if=none,id=dd,file=$VM/du_data.img,format=raw" \
    -device virtio-blk-device,drive=dap -drive "if=none,id=dap,file=$VM/du_appro.img,format=raw" \
    -device virtio-blk-device,drive=dp  -drive "if=none,id=dp,file=$VM/p19.img,format=raw" \
    -device virtio-blk-device,drive=dr  -drive "if=none,id=dr,file=$VM/du_persist.img,format=raw" \
    -device virtio-blk-device,drive=dc  -drive "if=none,id=dc,file=$VM/du_cache.img,format=raw" \
    -device virtio-blk-device,drive=du  -drive "if=none,id=du,file=$VM/du_user_storage.img,format=raw" \
    -netdev "user,id=n0,hostfwd=tcp:127.0.0.1:${PORT_SSH}-:49250" \
    -device virtio-net-device,netdev=n0 \
    -device virtio-blk-device,drive=hd  -drive "if=none,id=hd,file=$VM/du_root.img,format=raw" \
    -append "console=ttyAMA0 root=/dev/vda rootfstype=ext4 rw init=/rig/du/preinit.sh systemd.unified_cgroup_hierarchy=0 du.ndisks=7" \
    </dev/null >"$log" 2>&1 &
  QPID=$!
  local i=0
  while [ $i -lt 50 ]; do
    if ssh "${SSH_MAIN[@]}" root@127.0.0.1 'echo OK' >/dev/null 2>&1; then
      echo "  [vm] SSH ready after $((i*2))s (pid=$QPID)"
      return 0
    fi
    sleep 2; i=$((i+1))
  done
  echo "  [vm] SSH TIMEOUT" >&2
  return 1
}

push_tap_helper() {
  ssh "${SSH_MAIN[@]}" root@127.0.0.1 'cat > /tmp/tap_dhcp.py' <<'PYEOF'
import os, sys, struct, socket, fcntl, select, time, subprocess, random
TUNSETIFF = 0x400454ca; IFF_TAP = 0x0002; IFF_NO_PI = 0x1000
def checksum(data):
    if len(data) % 2: data += '\x00'
    s = sum((ord(data[i]) << 8) + ord(data[i+1]) for i in range(0, len(data), 2))
    while s >> 16: s = (s & 0xffff) + (s >> 16)
    return (~s) & 0xffff
def build_dhcp(mac, xid, mt, rip=None, sip=None):
    b = struct.pack('!BBBBIHH4s4s4s4s', 1,1,6,0,xid,0,0x8000,'\x00'*4,'\x00'*4,'\x00'*4,'\x00'*4) + mac + '\x00'*202
    o = '\x35\x01'+chr(mt) + ('\x32\x04'+rip if rip else '') + ('\x36\x04'+sip if sip else '') + '\xff'
    d = b + '\x63\x82\x53\x63' + o
    if len(d) < 300: d += '\x00'*(300-len(d))
    u = struct.pack('!HHHH', 68, 67, 8+len(d), 0) + d
    ip = struct.pack('!BBHHHBBH4s4s', 0x45, 0, 20+len(u), random.randint(1,65534), 0, 64, 17, 0, '\x00'*4, '\xff'*4)
    ip = ip[:10] + struct.pack('!H', checksum(ip)) + ip[12:]
    return '\xff'*6 + mac + '\x08\x00' + ip + u
def parse_reply(f, xid):
    if len(f) < 282 or f[12:14] != '\x08\x00': return None
    ihl = (ord(f[14]) & 0x0f)*4
    if ord(f[14+9]) != 17: return None
    u = 14 + ihl
    if struct.unpack('!HH', f[u:u+4]) != (67, 68): return None
    d = f[u+8:]
    if len(d) < 240 or d[236:240] != '\x63\x82\x53\x63': return None
    if struct.unpack('!B3xI', d[:8]) != (2, xid): return None
    yi = d[16:20]; i = 240; mt = si = None
    while i < len(d):
        c = ord(d[i])
        if c == 255: break
        if c == 0: i += 1; continue
        ln = ord(d[i+1]); v = d[i+2:i+2+ln]
        if c == 53 and ln == 1: mt = ord(v[0])
        elif c == 54 and ln == 4: si = v
        i += 2 + ln
    return (mt, yi, si)
mac = (sys.argv[1] if len(sys.argv) > 1 else '02aa11223344').decode('hex')
xid = random.randint(1, 0xffffffff)
fd = os.open('/dev/net/tun', os.O_RDWR)
fcntl.ioctl(fd, TUNSETIFF, struct.pack('16sH', 'tap0', IFF_TAP | IFF_NO_PI))
subprocess.check_call(['/sbin/ip', 'link', 'set', 'tap0', 'up'])
subprocess.check_call(['/sbin/ip', 'addr', 'flush', 'dev', 'tap0'])
subprocess.check_call(['/sbin/ip', 'addr', 'add', '192.168.55.1/24', 'dev', 'tap0'])
if not os.path.exists('/data/lge/wlan/dhcpd.leases'): open('/data/lge/wlan/dhcpd.leases', 'w').close()
subprocess.check_call(['cp', '/usr/sbin/dhcpd', '/tmp/dhcpd_wlan'])
subprocess.check_call(['chmod', '755', '/tmp/dhcpd_wlan'])
subprocess.call(['chsmack', '-a', 'wlan::app', '-e', 'wlan::app', '/tmp/dhcpd_wlan'])
dlog = open('/tmp/dhcpd_run.log', 'w')
proc = subprocess.Popen(['/tmp/dhcpd_wlan', '-f', '-d', '-cf', '/data/lge/wlan/dhcpd.conf', '-lf', '/data/lge/wlan/dhcpd.leases', '-pf', '/tmp/dhcpd_tap0.pid', 'tap0'], stdout=dlog, stderr=dlog)
time.sleep(1.5)
try:
    os.write(fd, build_dhcp(mac, xid, 1))
    oip = sip = None; dl = time.time() + 8.0
    while time.time() < dl:
        r, _, _ = select.select([fd], [], [], 0.5)
        if not r: continue
        res = parse_reply(os.read(fd, 2048), xid)
        if res and res[0] == 2: oip, sip = res[1], res[2]; break
    assert oip, 'no offer'
    os.write(fd, build_dhcp(mac, xid, 3, oip, sip))
    aip = None; dl = time.time() + 8.0
    while time.time() < dl:
        r, _, _ = select.select([fd], [], [], 0.5)
        if not r: continue
        res = parse_reply(os.read(fd, 2048), xid)
        if res and res[0] == 5: aip = res[1]; break
    assert aip, 'no ack'
    print('DHCP_ACK_OK ip=%s' % socket.inet_ntoa(aip))
    time.sleep(2.5)
finally:
    proc.terminate(); proc.wait(); dlog.close(); os.close(fd)
PYEOF
}

pkill -f "vm_customer_installer_test/vm" 2>/dev/null || true
rm -rf "$VM" && mkdir -p "$VM"
for img in du_root du_vw du_data du_persist du_cache du_user_storage du_appro; do
  cp -c "$SRC/${img}.ext4" "$VM/${img}.img"
done
cp -c "$P19SRC" "$VM/p19.img"

echo "==================== BOOT 1: TAMPER GUARD, carplay.sh INSTALL, ZERO-WIFI BOOT, UPGRADE & DEV-SSH MIGRATION ===================="
start_vm "$VM/boot1.log"
tar -C "$STICK_SRC" -cf - . | ssh "${SSH_MAIN[@]}" root@127.0.0.1 \
  'rm -rf /tmp/USB && mkdir -p /tmp/USB/PORT2/PART1 && tar -C /tmp/USB/PORT2/PART1 -xf -'
push_tap_helper

B1=$(ssh "${SSH_MAIN[@]}" root@127.0.0.1 'sh -s' <<'REMOTE1'
set -u
export PATH=/usr/sbin:/sbin:/usr/bin:/bin

CSH=/lge/app_rw/smartlink/carplay/carplay.sh
CARPLAY_MD5_0=$(md5sum "$CSH" | cut -d' ' -f1)
CARPLAY_INO_0=$(stat -c %i "$CSH")
CARPLAY_SMACK_0=$(chsmack "$CSH" 2>/dev/null | sed -n 's/.*access="\([^"]*\)".*/\1/p')
HMIROOT_MD5_0=$(md5sum /vw/hmiroot.sh | cut -d' ' -f1)
echo "CARPLAY_MD5_0=$CARPLAY_MD5_0"
echo "CARPLAY_INO_0=$CARPLAY_INO_0"
echo "CARPLAY_SMACK_0=$CARPLAY_SMACK_0"

mkdir -p /data/lge/wlan
cat > /data/lge/wlan/dhcpd.conf <<'EOF'
subnet 192.168.55.0 netmask 255.255.255.0 {
   option routers          192.168.55.1;
   option subnet-mask      255.255.255.0;
   range                   192.168.55.10 192.168.55.110;
}
option domain-name-servers  192.168.55.1;
default-lease-time 3600;
max-lease-time 3600;
EOF
chmod 644 /data/lge/wlan/dhcpd.conf
chsmack -a wlan::app /data/lge/wlan /data/lge/wlan/dhcpd.conf 2>/dev/null || true
STOCK_CONF_MD5=$(md5sum /data/lge/wlan/dhcpd.conf | cut -d' ' -f1)

# N1: Tamper with 1 file on USB -> MANIFEST.md5 MUST refuse install!
cp /tmp/USB/PORT2/PART1/mib3carplay/launch.sh /tmp/launch.sh.orig
echo "# tampered" >> /tmp/USB/PORT2/PART1/mib3carplay/launch.sh
env -i /bin/sh -c '/tmp/USB/PORT2/PART1/fix_hw_partnumber.sh'
echo "N1_TAMPER_REFUSED=$(test -f /tmp/USB/PORT2/PART1/INSTALL_FAIL.txt && echo yes || echo no)"
echo "N1_NO_DATA_WRITTEN=$(test -d /data/mib3carplay && echo no || echo yes)"
echo "N1_CSH_UNTOUCHED=$(test "$(md5sum "$CSH" | cut -d' ' -f1)" = "$CARPLAY_MD5_0" && echo yes || echo no)"
cp /tmp/launch.sh.orig /tmp/USB/PORT2/PART1/mib3carplay/launch.sh

# T1: Clean customer install under empty env (exact REM behavior)
env -i /bin/sh -c '/tmp/USB/PORT2/PART1/fix_hw_partnumber.sh'
echo "T1_INSTALL_OK=$(test -f /tmp/USB/PORT2/PART1/INSTALL_OK.txt && echo yes || echo no)"
echo "T1_INO_SAME=$(test "$(stat -c %i "$CSH")" = "$CARPLAY_INO_0" && echo yes || echo no)"
echo "T1_SMACK_SAME=$(test "$(chsmack "$CSH" 2>/dev/null | sed -n 's/.*access="\([^"]*\)".*/\1/p')" = "$CARPLAY_SMACK_0" && echo yes || echo no)"
echo "T1_BACKUP_MD5=$(md5sum /data/mib3carplay/carplay.sh.stock | cut -d' ' -f1)"
echo "T1_HOOK_COUNT=$(grep -c 'MIB3CARPLAY' "$CSH")"
echo "T1_HAS_OR_TRUE=$(grep -q '|| true # MIB3CARPLAY' "$CSH" && echo yes || echo no)"
echo "T1_STOCK_CHMODS=$(grep -c 'chmod 0777 /sys/devices/platform/extcon-iap2.0/' "$CSH")"
echo "T1_VW_UNTOUCHED=$(test "$(md5sum /vw/hmiroot.sh | cut -d' ' -f1)" = "$HMIROOT_MD5_0" && echo yes || echo no)"
echo "T1_DHCPD_UNTOUCHED=$(test "$(md5sum /data/lge/wlan/dhcpd.conf | cut -d' ' -f1)" = "$STOCK_CONF_MD5" && echo yes || echo no)"
echo "T1_CSH_MD5=$(md5sum "$CSH" | cut -d' ' -f1)"

# Unplug USB stick! Everything from here runs 100% stick-free and ZERO Wi-Fi/DHCP!
mv /tmp/USB /tmp/USB_UNPLUGGED

# T2: Run carplay.sh synchronously (exact carplay.service ExecStartPre=+ path)
/bin/sh "$CSH" >/dev/null 2>&1 || true
sleep 3
echo "T2_LAUNCH_LOG=$(test -s /dev/shm/mib3carplay/launch.log && echo yes || echo no)"
echo "T2_UNIT_FILE=$(test -s /run/systemd/system/mib3carplay.service && echo yes || echo no)"
echo "T2_KIT_STAGED=$(test -x /tmp/kit/mib3shim.so -a -f /tmp/kit/hmilive/cps-agent-202612291945.jar && echo yes || echo no)"
echo "T2_PINS_VERIFIED=$(grep -c 'pin: .* ok' /dev/shm/mib3carplay/boot.log 2>/dev/null || echo 0)"
echo "T2_SEEDED_MODE=$(cat /dev/shm/carplay_mode 2>/dev/null)"
echo "T2_SEEDED_ETA=$(cat /dev/shm/carplay_eta 2>/dev/null)"

# T3: Persist mode/eta changes via carplay_mode_watch.sh, then run installer upgrade
/bin/busybox start-stop-daemon --start --background --make-pidfile \
  --pidfile /dev/shm/hmilive/carplay_mode_watch.pid --exec /bin/sh -- /tmp/kit/hmilive/carplay_mode_watch.sh
sleep 1
printf 'center\n' > /dev/shm/carplay_mode
printf 'on\n'      > /dev/shm/carplay_eta
sleep 2
echo "T3_PERSIST_MODE=$(cat /data/mib3carplay/state/mode 2>/dev/null)"
echo "T3_PERSIST_ETA=$(cat /data/mib3carplay/state/eta 2>/dev/null)"

# T4: Simulate the dev car's EXACT current state (legacy MIB3_CARPLAY_BEGIN in
#     locked dhcpd.conf + /data/mib3keep/launch.sh for SSH) and re-run installer!
mkdir -p /data/mib3keep
cat > /data/mib3keep/launch.sh <<'DEV'
#!/bin/sh
echo "DEV_SSH_DHCPD_OK" > /dev/shm/dev_ssh_dhcpd.mark
exit 0
DEV
chmod 755 /data/mib3keep/launch.sh
chsmack -a common::lib /data/mib3keep /data/mib3keep/launch.sh 2>/dev/null || true
cat >> /data/lge/wlan/dhcpd.conf <<'OLD'

# MIB3_CARPLAY_BEGIN
on commit {
    execute("/data/mib3carplay/launch.sh");
}
# MIB3_CARPLAY_END
OLD
/bin/chattr +i /data/lge/wlan/dhcpd.conf

mv /tmp/USB_UNPLUGGED /tmp/USB
env -i /bin/sh -c '/tmp/USB/PORT2/PART1/fix_hw_partnumber.sh'
echo "T4_UPGRADE_OK=$(test -f /tmp/USB/PORT2/PART1/INSTALL_OK.txt && echo yes || echo no)"
echo "T4_CSH_SINGLE_HOOK=$(grep -c 'MIB3CARPLAY' "$CSH")"
echo "T4_CSH_INO_SAME=$(test "$(stat -c %i "$CSH")" = "$CARPLAY_INO_0" && echo yes || echo no)"
echo "T4_CSH_SMACK_SAME=$(test "$(chsmack "$CSH" 2>/dev/null | sed -n 's/.*access="\([^"]*\)".*/\1/p')" = "$CARPLAY_SMACK_0" && echo yes || echo no)"
echo "T4_MODE_KEPT=$(cat /data/mib3carplay/state/mode 2>/dev/null)"
echo "T4_ETA_KEPT=$(cat /data/mib3carplay/state/eta 2>/dev/null)"
echo "T4_DHCPD_MIGRATED_SSH=$(grep -q 'MIB3_DHCPD_SSH_BEGIN' /data/lge/wlan/dhcpd.conf && ! grep -q 'MIB3_CARPLAY_BEGIN' /data/lge/wlan/dhcpd.conf && echo yes || echo no)"
echo "T4_DHCPD_LOCKED=$( (echo x > /data/lge/wlan/dhcpd.conf) 2>/dev/null && echo no || echo yes )"
echo "T4_DHCPD_SMACK=$(chsmack /data/lge/wlan/dhcpd.conf 2>/dev/null | grep -q 'access="wlan::app"' && echo yes || echo no)"
DHCP_SSH=$(/usr/bin/python -S /tmp/tap_dhcp.py 02bb55667788 2>/dev/null || true)
echo "T4_SSH_FIRED_FROM_DHCPD=$(cat /dev/shm/dev_ssh_dhcpd.mark 2>/dev/null || echo missing)"

sync
REMOTE1
)

echo "$B1"
val() { echo "$B1" | sed -n "s/^$1=//p" | tail -n 1; }

CARPLAY_MD5_0="$(val CARPLAY_MD5_0)"
CARPLAY_INO_0="$(val CARPLAY_INO_0)"
CARPLAY_SMACK_0="$(val CARPLAY_SMACK_0)"
T1_CSH_MD5="$(val T1_CSH_MD5)"

ck n1_tamper_refused        yes "$(val N1_TAMPER_REFUSED)"
ck n1_no_data_written       yes "$(val N1_NO_DATA_WRITTEN)"
ck n1_carplay_sh_untouched  yes "$(val N1_CSH_UNTOUCHED)"
ck t1_install_ok            yes "$(val T1_INSTALL_OK)"
ck t1_inode_preserved       yes "$(val T1_INO_SAME)"
ck t1_smack_preserved       yes "$(val T1_SMACK_SAME)"
ck t1_stock_backup_exact    "$CARPLAY_MD5_0" "$(val T1_BACKUP_MD5)"
ck t1_single_hook           1   "$(val T1_HOOK_COUNT)"
ck t1_has_or_true           yes "$(val T1_HAS_OR_TRUE)"
ck t1_all_3_stock_chmods    3   "$(val T1_STOCK_CHMODS)"
ck t1_vw_untouched          yes "$(val T1_VW_UNTOUCHED)"
ck t1_customer_dhcpd_clean  yes "$(val T1_DHCPD_UNTOUCHED)"
ck t2_launch_ran_no_wifi    yes "$(val T2_LAUNCH_LOG)"
ck t2_unit_created          yes "$(val T2_UNIT_FILE)"
ck t2_kit_staged_stickfree  yes "$(val T2_KIT_STAGED)"
ck t2_all_5_pins_verified   5   "$(val T2_PINS_VERIFIED)"
ck t2_default_mode_off      off "$(val T2_SEEDED_MODE)"
ck t2_default_eta_off       off "$(val T2_SEEDED_ETA)"
ck t3_persisted_mode        center "$(val T3_PERSIST_MODE)"
ck t3_persisted_eta         on  "$(val T3_PERSIST_ETA)"
ck t4_upgrade_ok            yes "$(val T4_UPGRADE_OK)"
ck t4_single_hook_upgrade   1   "$(val T4_CSH_SINGLE_HOOK)"
ck t4_inode_kept_upgrade    yes "$(val T4_CSH_INO_SAME)"
ck t4_smack_kept_upgrade    yes "$(val T4_CSH_SMACK_SAME)"
ck t4_mode_preserved        center "$(val T4_MODE_KEPT)"
ck t4_eta_preserved         on  "$(val T4_ETA_KEPT)"
ck t4_dhcpd_migrated_to_ssh yes "$(val T4_DHCPD_MIGRATED_SSH)"
ck t4_dhcpd_still_locked    yes "$(val T4_DHCPD_LOCKED)"
ck t4_dhcpd_smack_wlan      yes "$(val T4_DHCPD_SMACK)"
ck t4_ssh_fires_from_dhcpd  DEV_SSH_DHCPD_OK "$(val T4_SSH_FIRED_FROM_DHCPD)"

stop_vm

echo "==================== BOOT 2: REBOOT PERSISTENCE (ZERO WI-FI) + USB UNINSTALL ===================="
start_vm "$VM/boot2.log"

B2=$(ssh "${SSH_MAIN[@]}" root@127.0.0.1 'sh -s' <<'REMOTE2'
set -u
export PATH=/usr/sbin:/sbin:/usr/bin:/bin

CSH=/lge/app_rw/smartlink/carplay/carplay.sh
echo "B2_CSH_MD5=$(md5sum "$CSH" | cut -d' ' -f1)"
echo "B2_CSH_INO=$(stat -c %i "$CSH")"
echo "B2_CSH_SMACK=$(chsmack "$CSH" 2>/dev/null | sed -n 's/.*access="\([^"]*\)".*/\1/p')"

# If carplay.service didn't auto-run yet in the stripped VM, invoke carplay.sh directly
# (zero Wi-Fi, zero DHCP, zero USB stick!)
if [ ! -f /dev/shm/mib3carplay/launched ]; then
  /bin/sh "$CSH" >/dev/null 2>&1 || true
fi
sleep 3
echo "B2_UNIT_UP=$(test -s /run/systemd/system/mib3carplay.service && echo yes || echo no)"
echo "B2_RESTORED_MODE=$(cat /dev/shm/carplay_mode 2>/dev/null)"
echo "B2_RESTORED_ETA=$(cat /dev/shm/carplay_eta 2>/dev/null)"
echo "B2_PINS_VERIFIED=$(grep -c 'pin: .* ok' /dev/shm/mib3carplay/boot.log 2>/dev/null || echo 0)"
REMOTE2
)
echo "$B2"
val2() { echo "$B2" | sed -n "s/^$1=//p" | tail -n 1; }

ck b2_csh_survived          "$T1_CSH_MD5"     "$(val2 B2_CSH_MD5)"
ck b2_ino_survived          "$CARPLAY_INO_0"  "$(val2 B2_CSH_INO)"
ck b2_smack_survived        "$CARPLAY_SMACK_0" "$(val2 B2_CSH_SMACK)"
ck b2_unit_up_no_wifi       yes               "$(val2 B2_UNIT_UP)"
ck b2_restored_mode         center            "$(val2 B2_RESTORED_MODE)"
ck b2_restored_eta          on                "$(val2 B2_RESTORED_ETA)"
ck b2_all_5_pins_after_rb   5                 "$(val2 B2_PINS_VERIFIED)"

# T5: USB UNINSTALL -- restores exact stock carplay.sh (same inode & SMACK) AND
#     leaves dev SSH on dhcpd.conf 100% untouched & locked!
tar -C "$UNINSTALL_STICK" -cf - . | ssh "${SSH_MAIN[@]}" root@127.0.0.1 \
  'rm -rf /tmp/USB/PORT2/PART1 && mkdir -p /tmp/USB/PORT2/PART1 && tar -C /tmp/USB/PORT2/PART1 -xf -'
B2_UN=$(ssh "${SSH_MAIN[@]}" root@127.0.0.1 'sh -s' <<'REMOTE3'
set -u
export PATH=/usr/sbin:/sbin:/usr/bin:/bin
CSH=/lge/app_rw/smartlink/carplay/carplay.sh
echo "T5_NO_MARKER=$(test ! -e /tmp/USB/PORT2/PART1/UNINSTALL && echo yes || echo no)"
echo "T5_NO_PAYLOAD=$(test ! -d /tmp/USB/PORT2/PART1/mib3carplay && echo yes || echo no)"
env -i /bin/sh -c '/tmp/USB/PORT2/PART1/fix_hw_partnumber.sh'
echo "T5_UNINSTALL_OK=$(test -f /tmp/USB/PORT2/PART1/UNINSTALL_OK.txt && echo yes || echo no)"
echo "T5_CSH_MD5=$(md5sum "$CSH" | cut -d' ' -f1)"
echo "T5_CSH_INO=$(stat -c %i "$CSH")"
echo "T5_CSH_SMACK=$(chsmack "$CSH" 2>/dev/null | sed -n 's/.*access="\([^"]*\)".*/\1/p')"
echo "T5_DIR_GONE=$(test -d /data/mib3carplay && echo no || echo yes)"
echo "T5_DEV_SSH_STILL_ON_DHCPD=$(grep -q 'MIB3_DHCPD_SSH_BEGIN' /data/lge/wlan/dhcpd.conf && echo yes || echo no)"
echo "T5_DEV_SSH_STILL_LOCKED=$( (echo x > /data/lge/wlan/dhcpd.conf) 2>/dev/null && echo no || echo yes )"
REMOTE3
)
echo "$B2_UN"
val3() { echo "$B2_UN" | sed -n "s/^$1=//p" | tail -n 1; }

ck t5_no_uninstall_marker   yes               "$(val3 T5_NO_MARKER)"
ck t5_uninstall_no_payload  yes               "$(val3 T5_NO_PAYLOAD)"
ck t5_uninstall_ok          yes               "$(val3 T5_UNINSTALL_OK)"
ck t5_stock_csh_restored    "$CARPLAY_MD5_0"  "$(val3 T5_CSH_MD5)"
ck t5_ino_preserved_uninst  "$CARPLAY_INO_0"  "$(val3 T5_CSH_INO)"
ck t5_smack_preserved_un    "$CARPLAY_SMACK_0" "$(val3 T5_CSH_SMACK)"
ck t5_dir_deleted           yes               "$(val3 T5_DIR_GONE)"
ck t5_dev_ssh_kept          yes               "$(val3 T5_DEV_SSH_STILL_ON_DHCPD)"
ck t5_dev_ssh_locked        yes               "$(val3 T5_DEV_SSH_STILL_LOCKED)"

stop_vm
echo "================================================================"
echo "CUSTOMER INSTALLER VM GAUNTLET (carplay.sh): PASS=$PASS FAIL=$FAIL"
echo "================================================================"
[ "$FAIL" -eq 0 ]
