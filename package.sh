#!/bin/sh
# Build the app and pack it as build/Mangaka.zip: the folder "Mangaka", ready to be copied into Apps on the Brick's SD card.
set -eu
cd "$(dirname "$0")"
./build.sh
STAGE="$(mktemp -d)"
mkdir -p "$STAGE/Mangaka"
cp app/config.json app/launch.sh app/icon.png app/cacert.pem \
   app/BubbleSans.otf app/BubbleSans-OFL.txt app/Bangers.ttf app/Bangers-OFL.txt \
   app/CourierPrime-Regular.ttf app/CourierPrime-Bold.ttf app/CourierPrime-Italic.ttf app/CourierPrime-OFL.txt app/LiberationSans-Regular.ttf app/LiberationSans-Bold.ttf app/LiberationSans-Italic.ttf app/LiberationSans-OFL.txt LICENSE build/mangadraw "$STAGE/Mangaka/"
chmod 755 "$STAGE/Mangaka/mangadraw" "$STAGE/Mangaka/launch.sh"
rm -f build/Mangaka.zip
(cd "$STAGE" && COPYFILE_DISABLE=1 zip -q -r -X "$OLDPWD/build/Mangaka.zip" Mangaka)
rm -rf "$STAGE"
unzip -l build/Mangaka.zip
