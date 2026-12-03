#!/bin/bash
# Run inside a disposable build container, not on the desktop host.
set -euo pipefail
source /etc/os-release
if command -v apt-get >/dev/null; then
    export DEBIAN_FRONTEND=noninteractive
    apt-get update
    apt-get install -y --no-install-recommends build-essential cmake pkg-config \
        python3 python3-pip ca-certificates curl dpkg-dev binutils \
        libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxi-dev libxfixes-dev \
        libxss-dev libxtst-dev libxkbcommon-dev libwayland-dev wayland-protocols libegl-dev libasound2-dev libpulse-dev
else
    if [[ $ID == rocky ]]; then
        dnf install -y dnf-plugins-core
        dnf config-manager --set-enabled crb
    fi
    dnf install -y gcc-c++ make cmake pkgconf-pkg-config python3 python3-pip \
        ca-certificates rpm-build binutils alsa-lib-devel pulseaudio-libs-devel \
        libX11-devel libXext-devel libXrandr-devel libXcursor-devel libXi-devel \
        libXfixes-devel libXScrnSaver-devel libXtst-devel libxkbcommon-devel wayland-devel wayland-protocols-devel mesa-libEGL-devel
fi
if ! python3 -c 'import subprocess; v=subprocess.check_output(["cmake","--version"],text=True).split()[2]; exit(tuple(map(int,v.split(".")[:2])) < (3,24))'; then
    python3 -m pip install --no-cache-dir 'cmake==3.31.6'
fi
