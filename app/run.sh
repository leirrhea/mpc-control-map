#!/bin/sh
# MPC Control Map launcher app: tile in the mode menu (MPC OS 3.11 Launchers).
# Runs the page daemon, which draws into /run/openmpc-page; the Plugin Manager's
# display-swap addin (openmpc-pm-shim.so, loaded in MPC) shows that page over
# MPC's own screen while MPC keeps running. EXIT (bottom right) or a mode button
# removes the page and this script restores the Plugin Manager's page daemon.
D=$(cd "$(dirname "$0")" && pwd)
case "$(uname -m)" in
    aarch64) B="$D/arm64" ;;
    *)       B="$D/armv7" ;;
esac
PAGE=/run/openmpc-page
export CM_FONT_DIR="$D/fonts"
export CM_STATE="$D/state.conf"
log() { echo "control-map: $*" >&2; }
[ -x "$B/cm-page" ] || { log "missing $B/cm-page"; exit 1; }
# The display swap shim is what puts the page over MPC; without it this
# prototype cannot show a screen (it does not take over the display itself).
if [ ! -f "$PAGE/swap" ]; then
    log "no display swap shim ($PAGE/swap); the Plugin Manager display add-in is needed for this prototype"
    exit 1
fi
# One page daemon at a time: stop the Plugin Manager's while we own the page dir.
PM_DIR=$(cat /data/mpc-addins/pm-app/app.dir 2>/dev/null)
/usr/bin/systemctl stop openmpc-pm-app 2>/dev/null
rm -f "$PAGE/input.sock" "$PAGE/frame.raw" "$PAGE/frame.png" "$PAGE/open" 2>/dev/null
mkdir -p "$PAGE"
"$B/cm-page"
rc=$?
rm -f "$PAGE/open" "$PAGE/input.sock" "$PAGE/frame.raw" "$PAGE/frame.png" 2>/dev/null
if [ -n "$PM_DIR" ] && [ -f "$PM_DIR/pm-app-start.sh" ]; then
    /bin/sh "$PM_DIR/pm-app-start.sh" >/dev/null 2>&1
fi
exit $rc
