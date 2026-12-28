#!/bin/sh
# Control Map test console: virtual MIDI source "Control Map Test" (port "Out")
# + localhost web console on 127.0.0.1:6732 (reach it via ssh -L 6732:127.0.0.1:6732 root@<mpc>).
D=$(cd "$(dirname "$0")" && pwd)
case "$(uname -m)" in
    aarch64) B="$D/arm64" ;;
    *)       B="$D/armv7" ;;
esac
export CM_VMIDI_DIR="$D"
exec "$B/vmidi"
