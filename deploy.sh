#!/bin/sh
# Build and copy MangaDraw to the Brick Pro's SD card over SSH.
# Usage: ./deploy.sh [device-ip]
set -eu
cd "$(dirname "$0")"
IP="${1:-192.168.189.35}"
./build.sh
STAGE="$(mktemp -d)"
mkdir -p "$STAGE/MangaDraw"
cp app/config.json app/launch.sh app/icon.png app/BubbleSans.otf app/BubbleSans-OFL.txt app/Bangers.ttf app/Bangers-OFL.txt app/CourierPrime-Bold.ttf app/CourierPrime-OFL.txt build/mangadraw "$STAGE/MangaDraw/"
COPYFILE_DISABLE=1 tar --no-xattrs --no-mac-metadata -C "$STAGE" -czf - MangaDraw |
    sshpass -p tina ssh -o PubkeyAuthentication=no "root@$IP" \
        'mkdir -p /mnt/SDCARD/Apps && cd /mnt/SDCARD/Apps && tar -xzf - 2>/dev/null; sync; ls -la /mnt/SDCARD/Apps/MangaDraw'
rm -rf "$STAGE"
