#!/bin/bash
# Entrypoint for the build container. Expects the repo mounted at /src.
set -euo pipefail

cd /src

# The repo is owned by the host user, which git may not recognize inside the container.
git config --global --add safe.directory '*'

if [ ! -f firmware/pico-sdk/CMakeLists.txt ] ||
   [ ! -f firmware/tinyusb/src/tusb.h ] ||
   [ ! -f firmware/Pico-PIO-USB/src/pio_usb.h ]; then
    echo "Initializing submodules..."
    git submodule update --init firmware/pico-sdk firmware/tinyusb firmware/Pico-PIO-USB
fi

# Needed by pico-sdk's wireless support (Pico W Bluetooth build).
if [[ "$BOARD" == pico_w || "$BOARD" == pico2_w ]]; then
    git -C firmware/pico-sdk submodule update --init lib/cyw43-driver lib/lwip lib/btstack
fi

build_dir="firmware/build-$BOARD"
mkdir -p "$build_dir"
cd "$build_dir"
PICO_BOARD="$BOARD" cmake ..
# shellcheck disable=SC2086
make -j"$(nproc)" $TARGETS

echo
echo "Built in $build_dir:"
ls -1 ./*.uf2
