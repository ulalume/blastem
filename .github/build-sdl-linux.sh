#!/bin/sh
# Build SDL2 from source into PREFIX with its default options: PulseAudio, libsamplerate,
# libdecor, X11, Wayland etc. are dlopen()ed when present and never link-time dependencies.
# Usage: build-sdl-linux.sh VERSION PREFIX
set -eu
ver="$1"; prefix="$2"
work="$(mktemp -d)"
curl -fSL -o "$work/sdl.tar.gz" "https://github.com/libsdl-org/SDL/releases/download/release-${ver}/SDL2-${ver}.tar.gz"
mkdir "$work/src" && tar xzf "$work/sdl.tar.gz" -C "$work/src" --strip-components=1
cmake -S "$work/src" -B "$work/build" -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$prefix" \
	-DSDL_SHARED=ON -DSDL_STATIC=OFF -DSDL_TEST=OFF
cmake --build "$work/build" -j"$(nproc)"
cmake --install "$work/build"
rm -rf "$work"
# These must stay optional at run time.
lib="$prefix/lib/libSDL2-2.0.so.0"
if ldd "$lib" | grep -E 'libpulse|libsamplerate|libdecor'; then
	echo "error: $lib links an optional audio/window library" >&2
	exit 1
fi
echo "ok: $lib has no libpulse, libsamplerate or libdecor dependency"
