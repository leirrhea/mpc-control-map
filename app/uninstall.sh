#!/bin/sh
# Remove the Control Map launcher from /storage/Launchers/control-map (keeps state.conf? no, removes all)
T=${1:-/storage/Launchers/control-map}
rm -rf "$T"
echo "removed $T"
