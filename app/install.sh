#!/bin/sh
# Control Map launcher installer - run on the MPC:  sh install.sh [target-dir]
# Copies the launcher app into /storage/Launchers/control-map (the default target).
set -e
D=$(cd "$(dirname "$0")" && pwd)
T=${1:-/storage/Launchers/control-map}
mkdir -p "$T" "$T/armv7" "$T/arm64" "$T/fonts"
cp "$D/launcher.json" "$D/button.png" "$D/run.sh" "$T/"
chmod 755 "$T/run.sh"
cp "$D/fonts/"*.ttf "$T/fonts/"
cp "$D/armv7/cm-page" "$T/armv7/cm-page"; chmod 755 "$T/armv7/cm-page"
cp "$D/arm64/cm-page" "$T/arm64/cm-page"; chmod 755 "$T/arm64/cm-page"
if [ ! -f "$T/state.conf" ]; then
    cat > "$T/state.conf" <<'EOF'
channel=1
cc=21
target=0
qlink_base=22
port=Pitch to MIDI
EOF
fi
echo "installed Control Map launcher into $T"
echo "Enable Preferences > Enhancements > Launchers; the Control Map tile appears in the Mode menu."
