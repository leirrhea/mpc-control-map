#!/bin/sh
# Install / (re)start the Control Map test console on the MPC:  sh start.sh
# Copies vmidi + page.html + run.sh to /storage/control-map-test and starts the
# transient systemd unit cm-vmidi. /etc is read-only on MPC OS 3.11, so the unit
# is not persistent: run this script again after a reboot.
# Does NOT touch or restart MPC or the Plugin Manager.
set -e
D=$(cd "$(dirname "$0")" && pwd)
T=/storage/control-map-test
mkdir -p "$T/armv7" "$T/arm64"
if [ "$D" != "$T" ]; then
    cp "$D/page.html" "$D/run.sh" "$T/"
    cp "$D/armv7/vmidi" "$T/armv7/vmidi"
    cp "$D/arm64/vmidi" "$T/arm64/vmidi"
fi
chmod 755 "$T/run.sh" "$T/armv7/vmidi" "$T/arm64/vmidi"
systemctl stop cm-vmidi 2>/dev/null || true
killall vmidi 2>/dev/null || true
sleep 0.5
rm -f /tmp/cm_vmidi.log
systemd-run --unit=cm-vmidi --collect \
    --property=WorkingDirectory="$T" --setenv=CM_VMIDI_DIR="$T" \
    /bin/sh "$T/run.sh" >/dev/null 2>&1
sleep 1.5
ps | grep vmidi | grep -v grep || true
echo "Open the console: ssh -N -L 16732:127.0.0.1:6732 root@<mpc> then http://127.0.0.1:16732/"
