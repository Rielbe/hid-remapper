# Builds the RP2040 firmware with the same toolchain as CI (.github/workflows/build-rp2040.yml).
#
#   docker build -t hid-remapper-build .
#   docker run --rm -u "$(id -u):$(id -g)" -v "$PWD:/src" hid-remapper-build
#
# Output: firmware/build-<board>/remapper.uf2. Pick another board (or "pico" for
# the plain Pico build) with -e BOARD=..., and other targets with -e TARGETS="...".

FROM ubuntu:22.04

ARG DEBIAN_FRONTEND=noninteractive
RUN apt-get update && \
    apt-get install -y --no-install-recommends \
        gcc-arm-none-eabi libnewlib-arm-none-eabi libstdc++-arm-none-eabi-newlib \
        cmake make python3 git ca-certificates srecord \
        build-essential pkg-config libusb-1.0-0-dev && \
    rm -rf /var/lib/apt/lists/*

COPY docker-build.sh /usr/local/bin/docker-build.sh
RUN chmod 755 /usr/local/bin/docker-build.sh

ENV BOARD=meisterconverter \
    TARGETS=remapper \
    HOME=/tmp

WORKDIR /src
ENTRYPOINT ["/usr/local/bin/docker-build.sh"]
