#!/bin/sh
# Build Mangaka for an Android tablet with a pen (made for the Wacom MovinkPad 11): build/Mangaka.apk
#
# Needs the Android SDK with an NDK, build-tools and a platform (Android Studio installs all of them) and a JDK 17.
# SDL2 and SDL2_ttf are fetched as source the first time and built along with the program.
set -eu
cd "$(dirname "$0")/.."
ROOT=$(pwd)
SDK=${ANDROID_HOME:-$HOME/Library/Android/sdk}
NDK=${ANDROID_NDK_HOME:-$(ls -d "$SDK"/ndk/* | sort | tail -1)}
BT=$(ls -d "$SDK"/build-tools/* | sort | tail -1)
JAR=$(ls -d "$SDK"/platforms/android-* | sort | tail -1)/android.jar
if [ -z "${JAVA_HOME:-}" ] && [ -x /usr/libexec/java_home ]; then JAVA_HOME=$(/usr/libexec/java_home -v 17); export JAVA_HOME; fi
JAVAC=${JAVA_HOME:+$JAVA_HOME/bin/}javac
DEPS=$ROOT/build/android-deps
OUT=$ROOT/build/android
SDL=SDL2-2.30.8
TTF=SDL2_ttf-2.22.0

mkdir -p "$DEPS"
[ -d "$DEPS/$SDL" ] || curl -sSL "https://github.com/libsdl-org/SDL/releases/download/release-2.30.8/$SDL.tar.gz" | tar xz -C "$DEPS"
[ -d "$DEPS/$TTF" ] || curl -sSL "https://github.com/libsdl-org/SDL_ttf/releases/download/release-2.22.0/$TTF.tar.gz" | tar xz -C "$DEPS"

# the program and the two libraries, for the tablet's processor
mkdir -p "$OUT/jni/src"
ln -sfn "$DEPS/$SDL" "$OUT/jni/SDL2"
ln -sfn "$DEPS/$TTF" "$OUT/jni/SDL2_ttf"
cat > "$OUT/jni/Android.mk" <<'MK'
include $(call all-subdir-makefiles)
MK
cat > "$OUT/jni/Application.mk" <<'MK'
APP_ABI := arm64-v8a
APP_PLATFORM := android-24
APP_STL := c++_static
APP_OPTIM := release
APP_CFLAGS := -ffile-prefix-map=$(MANGAKA_ROOT)=.
MK
cat > "$OUT/jni/src/Android.mk" <<'MK'
LOCAL_PATH := $(call my-dir)
include $(CLEAR_VARS)
LOCAL_MODULE := main
LOCAL_SRC_FILES := $(MANGAKA_ROOT)/src/main.c
LOCAL_CFLAGS := -O2 -Wall -Wextra
LOCAL_SHARED_LIBRARIES := SDL2 SDL2_ttf
LOCAL_LDLIBS := -lm -llog
include $(BUILD_SHARED_LIBRARY)
MK
"$NDK/ndk-build" -C "$OUT" -j8 NDK_PROJECT_PATH="$OUT" MANGAKA_ROOT="$ROOT" SUPPORT_HARFBUZZ=false

# SDL's Java side, with the pen told apart from fingers and Android's share window for exports
rm -rf "$OUT/java" "$OUT/classes" "$OUT/dex" "$OUT/pkg"
mkdir -p "$OUT/java" "$OUT/classes" "$OUT/dex" "$OUT/pkg/assets" "$OUT/pkg/res/mipmap" "$OUT/pkg/lib/arm64-v8a"
cp -R "$DEPS/$SDL/android-project/app/src/main/java/org" "$OUT/java/"
python3 android/pen.py "$OUT/java/org/libsdl/app/SDLSurface.java"
"$JAVAC" -nowarn -source 1.8 -target 1.8 -classpath "$JAR" -d "$OUT/classes" "$OUT"/java/org/libsdl/app/*.java android/java/io/github/brainlessboy/mangaka/*.java 2>&1 | grep -v "^warning\|^Note:\|^[0-9]* warning" || true
"$BT/d8" --lib "$JAR" --min-api 24 --output "$OUT/dex" $(find "$OUT/classes" -name '*.class')

# the package: fonts, icon, the libraries, signed with the key for trying things out
cp app/*.ttf app/*.otf app/*-OFL.txt "$OUT/pkg/assets/"
cp app/icon.png "$OUT/pkg/res/mipmap/ic_launcher.png"
"$BT/aapt2" compile --dir "$OUT/pkg/res" -o "$OUT/res.zip"
# the version is the program's own; its number for Android grows with it (0.4.2 is 402), or Android takes no update
VER=$(sed -n 's/^#define APP_VERSION "\(.*\)"/\1/p' src/main.c)
CODE=$(echo "$VER" | awk -F. '{ print $1 * 10000 + $2 * 100 + $3 }')
"$BT/aapt2" link -o "$OUT/base.apk" -I "$JAR" --manifest android/AndroidManifest.xml --version-name "$VER" --version-code "$CODE" -A "$OUT/pkg/assets" "$OUT/res.zip"
cp "$OUT"/libs/arm64-v8a/*.so "$OUT/pkg/lib/arm64-v8a/"
cp "$OUT/dex/classes.dex" "$OUT/pkg/"
(cd "$OUT/pkg" && zip -q -r ../base.apk classes.dex lib)
rm -f build/Mangaka.apk "$OUT/aligned.apk"
"$BT/zipalign" -p 4 "$OUT/base.apk" "$OUT/aligned.apk"
KEY=${MANGAKA_KEYSTORE:-$HOME/.android/debug.keystore}
[ -f "$KEY" ] || keytool -genkeypair -keystore "$KEY" -storepass android -keypass android -alias androiddebugkey \
    -keyalg RSA -keysize 2048 -validity 10000 -dname "CN=Android Debug,O=Android,C=US"
"$BT/apksigner" sign --ks "$KEY" --ks-pass pass:android --key-pass pass:android --out build/Mangaka.apk "$OUT/aligned.apk"
ls -l build/Mangaka.apk
