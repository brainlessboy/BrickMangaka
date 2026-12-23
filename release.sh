#!/bin/sh
# Make the two downloads from the source as it is now and put them on the project's latest GitHub release:
# build/Mangaka.zip for the Brick (and Mangaka.tar.gz, the same for its own update) and build/Mangaka.apk for Android. Run it with every push.
# The APK must be signed with the release key, or nobody could install it over the one they have.
set -eu
cd "$(dirname "$0")"
REPO=brainlessboy/BrickMangaka
KEY=${MANGAKA_KEYSTORE:-$HOME/.android/mangaka-release.keystore}
[ -f "$KEY" ] || { echo "release key not found: $KEY" >&2; exit 1; }

./package.sh > /dev/null
MANGAKA_KEYSTORE="$KEY" ./android/build.sh > /dev/null

# nothing but the app may be in the zip
if (unzip -l build/Mangaka.zip; tar -tzf build/Mangaka.tar.gz) | grep -qiE "gdrive|token|client"; then echo "keys in the zip, stopped" >&2; exit 1; fi

TAG=$(gh release view -R "$REPO" --json tagName -q .tagName)
gh release upload "$TAG" build/Mangaka.zip build/Mangaka.tar.gz build/Mangaka.apk -R "$REPO" --clobber
echo "release $TAG at $(git rev-parse --short HEAD):"
ls -l build/Mangaka.zip build/Mangaka.tar.gz build/Mangaka.apk
