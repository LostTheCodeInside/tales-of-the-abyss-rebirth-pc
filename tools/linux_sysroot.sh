#!/bin/sh
# linux_sysroot.sh - the Ubuntu 22.04 sysroot of the Linux release build (cmake/toolchain-linux-jammy.cmake): glibc 2.35
# and the development files of X11, OpenGL, Vulkan, GTK 3 and webkit2gtk-4.1, with g++ 14's libstdc++ (linked
# statically) from the ubuntu-toolchain-r PPA. Made in a docker container and copied out; absolute symlinks are made
# relative so they resolve inside the sysroot. shaderc has no 22.04 package: its C headers are copied from this
# machine (/usr/include/shaderc; PCSX2's GS loads the library at run time only).
# Usage: sh tools/linux_sysroot.sh [out dir, default build/sysroot-jammy]   (needs docker; about 1.3 GB)
set -eu
cd "$(dirname "$0")/.."
out=${1:-build/sysroot-jammy}
[ ! -e "$out" ] || { echo "error: $out exists (delete it first)" >&2; exit 1; }
[ -f /usr/include/shaderc/shaderc.h ] || { echo "error: no /usr/include/shaderc (install libshaderc-dev)" >&2; exit 1; }
name=toa-sysroot-jammy-$$
script='set -e
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq software-properties-common gpg-agent >/dev/null
add-apt-repository -y ppa:ubuntu-toolchain-r/test >/dev/null
apt-get update -qq
apt-get install -y -qq --no-install-recommends libc6-dev linux-libc-dev g++-14 libstdc++-14-dev \
  libx11-dev libxext-dev libxrandr-dev libxinerama-dev libxcursor-dev libxi-dev libxfixes-dev libxss-dev libxkbcommon-dev \
  libgl-dev libglu1-mesa-dev libegl-dev libvulkan-dev libwayland-dev libdecor-0-dev libpng-dev zlib1g-dev \
  libasound2-dev libpulse-dev libdbus-1-dev libudev-dev libgtk-3-dev libwebkit2gtk-4.1-dev pkg-config >/dev/null'
docker run --name "$name" ubuntu:22.04 sh -c "$script"
mkdir -p "$out"
docker export "$name" | tar -x -C "$out" --anchored --exclude=dev --exclude=proc --exclude=sys \
    --exclude=var/cache/apt --exclude=var/lib/apt/lists
docker rm "$name" >/dev/null
python3 - "$out" <<'PY'
import os, sys
root = os.path.abspath(sys.argv[1])
for d, dirs, files in os.walk(root):
    for f in dirs + files:
        p = os.path.join(d, f)
        if os.path.islink(p) and os.readlink(p).startswith('/'):
            t = os.readlink(p); os.unlink(p); os.symlink(os.path.relpath(root + t, d), p)
PY
mkdir -p "$out/usr/local/include" && cp -r /usr/include/shaderc "$out/usr/local/include/"
echo "sysroot: $out"
