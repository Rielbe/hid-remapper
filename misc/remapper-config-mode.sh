#!/bin/bash
# Make the remapper's config interface usable from the web config tool while
# it's in "Switch Pro Controller" mode.
#
# Linux's hid-nintendo driver claims every interface with the Pro Controller's
# USB ID, fails on the remapper's config interface and leaves it without a
# /dev/hidraw node, so the browser can't see it. This unloads hid-nintendo
# and lets the generic HID driver take the remapper over.
#
#   ./remapper-config-mode.sh        # before using the config tool
#   ./remapper-config-mode.sh off    # afterwards, to get hid-nintendo back
#
# While it's unloaded, real Switch controllers on this PC work through Steam
# (which talks to them directly) but not as regular Linux gamepads.
set -euo pipefail

reprobe() {
    for dev in /sys/bus/hid/devices/*:057E:2009.*; do
        [ -e "$dev" ] || continue
        echo -n "$(basename "$dev")" | sudo tee /sys/bus/hid/drivers_probe > /dev/null
    done
}

if [ "${1:-on}" = "off" ]; then
    sudo modprobe hid_nintendo
    echo "hid-nintendo loaded again."
    exit 0
fi

sudo modprobe -r hid_nintendo
reprobe

found=0
for dev in /sys/bus/hid/devices/*:057E:2009.*; do
    [ -e "$dev" ] || continue
    found=1
    driver=$(basename "$(readlink "$dev/driver" 2> /dev/null)" 2> /dev/null || true)
    echo "$(basename "$dev"): ${driver:-no driver} $(ls "$dev/hidraw" 2> /dev/null | tr '\n' ' ')"
done

if [ "$found" = 0 ]; then
    echo "Remapper not plugged in. Plug it in now: hid-nintendo stays unloaded until you run '$0 off',"
    echo "unless something reloads it (replugging can, if your system autoloads it; then run this again)."
else
    echo "Done. Click 'Open device' in the config tool (http://localhost:8000)."
    echo "When you're finished, run: $0 off"
fi
