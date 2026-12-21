#!/bin/sh
# Cross-compile MangaDraw for the Trimui Brick Pro (aarch64, glibc 2.33, the device's own SDL2 2.30.8 and SDL2_ttf 2.0.14).
set -eu
cd "$(dirname "$0")"
mkdir -p build
# -s and the prefix map keep the path of this folder (and with it the name of who built it) out of the program
zig cc -target aarch64-linux-gnu.2.33 -O2 -Wall -Wextra \
    -s -ffile-prefix-map="$PWD"=. \
    -Ivendor/SDL2/include -Ivendor/SDL2_ttf \
    src/main.c -o build/mangadraw \
    -Lvendor/devicelib -lSDL2 -lSDL2_ttf -lm \
    -Wl,--allow-shlib-undefined
echo "built build/mangadraw"
