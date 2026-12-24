#!/usr/bin/env bash
# The uncharted_pc APK for the G2 without Gradle: SDL3 Java (SDLActivity) + GameActivity + native libraries
# (libmain.so: the loader with FEXCore, libbbgpu.so: the renderer, SDL3, FFmpeg, libc++_shared).
# Run in WSL: bash build.sh -> ~/src/game_app/uncharted-g2.apk. Install and run: run.sh.
set -euo pipefail
HERE=$(cd -- "$(dirname -- "$0")" && pwd)
NDK=${NDK:-$HOME/android/android-ndk-r30}
SDK=${SDK:-$HOME/android/sdk}
BT=$SDK/build-tools/35.0.1
JAR=$SDK/platforms/android-35/android.jar
DEPS=${DEPS:-$HOME/src/android-deps/prefix}
BUILD=${BUILD:-$HOME/src/uncharted-android-build}
SDLJAVA=${SDLJAVA:-$HOME/src/android-deps/src/sdl3/android-project/app/src/main/java}
W=${GAME_APP_DIR:-$HOME/src/game_app}
# PUBLIC=1: the public app - the launcher first (AndroidManifest-public.xml), the package APP_ID,
# the assets from ASSETS_DIR (licenses.txt, licenses.sh). Otherwise the G2 development app as
# before. Both carry the resolution recipes (scripts/g2/recipes, made by recipe_from_preset.py:
# no bytes of the game) as assets. KEYSTORE/KEYSTORE_PASS: the signing key (default: a debug key).
# SPIDER_MAN=1 builds the standalone launcher for a folder with the extracted PS4 game.
PUBLIC=${PUBLIC:-0}
APP_ID=${APP_ID:-dev.unchartedandroid}
SPIDER_MAN=${SPIDER_MAN:-0}
if [ "$SPIDER_MAN" = 1 ]; then
    PUBLIC=1
    APP_ID=com.daedalus.spiderman
    : "${SPIDER_AOT_TOOLCHAIN:?SPIDER_AOT_TOOLCHAIN must point to the verified bb-recomp Android bundle}"
    for path in libbbrecomp.so bundle licenses VERSION README-ANDROID.md; do
        [ -e "$SPIDER_AOT_TOOLCHAIN/$path" ] || {
            echo "Spider-Man AOT bundle is missing $path: $SPIDER_AOT_TOOLCHAIN" >&2
            exit 1
        }
    done
fi
ASSETS_DIR=${ASSETS_DIR:-${PRESETS_DIR:-}}
KEYSTORE=${KEYSTORE:-$HOME/android/debug.keystore}
KEYSTORE_PASS=${KEYSTORE_PASS:-pass:android}
MANIFEST=$HERE/AndroidManifest.xml
# The version: android/VERSION (major.minor.patch); the code is major*10000 + minor*100 + patch.
VERSION_FILE="$HERE/../../../VERSION"
[ "$SPIDER_MAN" = 1 ] && VERSION_FILE="$HERE/../../../SPIDER_MAN_VERSION"
VERSION=$(tr -d '[:space:]' < "$VERSION_FILE")
V1=${VERSION%%.*} V3=${VERSION##*.} V2=${VERSION#*.}
V2=${V2%.*}
# Public release numbering stays newer than development 0.2.10 (code 210), even
# though its public version is intentionally reset to 0.2.5.
VERSION_CODE=$((V1 * 10000 + V2 * 100 + V3))
[ "$PUBLIC" = 1 ] && VERSION_CODE=$((100000 + VERSION_CODE))
LINK_EXTRA=(--version-name "$VERSION" --version-code "$VERSION_CODE" --replace-version)
if [ "$PUBLIC" = 1 ]; then
    MANIFEST=$HERE/AndroidManifest-public.xml
    LINK_EXTRA+=(--rename-manifest-package "$APP_ID")
fi
rm -rf "$W"; mkdir -p "$W/classes" "$W/lib/arm64-v8a" "$W/assets"
if [ "$SPIDER_MAN" = 1 ]; then
    sed -e 's/Uncharted Daedalus/Spider-Man Daedalus/' \
        -e 's|@drawable/collection|@android:drawable/ic_media_play|' \
        -e 's/com[.]daedalus[.]uncharted[.]game/com.daedalus.spiderman.game/' \
        "$MANIFEST" > "$W/AndroidManifest.xml"
    MANIFEST="$W/AndroidManifest.xml"
    cp "$HERE/spider-man-patches.json" "$W/assets/"
else
    cp -r "$HERE/../recipes" "$W/assets/"
fi
cp "$HERE/../../../localization/strings.json" "$W/assets/translations.json"
mkdir -p "$W/res/drawable"
cp -r "$HERE/res/". "$W/res/"
if [ -n "$ASSETS_DIR" ]; then cp -r "$ASSETS_DIR"/. "$W/assets/"; fi
if [ "$SPIDER_MAN" = 1 ] && [ -n "${SPIDER_AOT_TOOLCHAIN:-}" ]; then
    mkdir -p "$W/assets/spider-aot"
    cp -r "$SPIDER_AOT_TOOLCHAIN"/{bundle,licenses,VERSION,README-ANDROID.md} "$W/assets/spider-aot/"
    cp "$SPIDER_AOT_TOOLCHAIN/libbbrecomp.so" "$W/lib/arm64-v8a/"
    cp "$HERE/../../../../src/spider_aot/LICENSE.upstream" "$W/assets/spider-aot/licenses/runtime-LICENSE.txt"
    cat >> "$W/assets/licenses.txt" <<'NOTICE'

ARM64 compiler (bb-recomp 1.3.0)
Original author: ducvd89
Source: https://github.com/ducvd89/Bloodborne-android-rebuild-tool
License: GPL-3.0-or-later. Notices are in assets/spider-aot/licenses.
AOT CPU runtime source: https://github.com/ducvd89/Bloodborne-Android/tree/b6d4cfb6972c84d4029f54765406ec143df3c30e
NOTICE
    PROJECT_ROOT=$(cd -- "$HERE/../../../.." && pwd)
    git -C "$PROJECT_ROOT" rev-parse HEAD > "$W/assets/source-commit.txt"
    git -C "$PROJECT_ROOT" rev-parse HEAD > "$W/assets/runtime-source-commit.txt"
fi
if [ "$SPIDER_MAN" != 1 ]; then
    if [ ! -f "$W/assets/art/collection.png" ]; then bash "$HERE/../../fetch_art.sh" "$W/assets"; fi
    cp "$W/assets/art/collection.png" "$W/res/drawable/collection.jpg"
fi
"$BT/aapt2" compile --dir "$W/res" -o "$W/resources.zip"
LINK_EXTRA+=(-A "$W/assets")
cd "$W"
javac -nowarn -source 11 -target 11 -classpath "$JAR" -d classes \
    $(find "$SDLJAVA" -name '*.java') "$HERE"/*.java
"$BT/d8" --release --min-api 33 --lib "$JAR" --output . $(find classes -name '*.class')
"$BT/aapt2" link -o base.apk -I "$JAR" --manifest "$MANIFEST" \
    --min-sdk-version 33 --target-sdk-version 35 "${LINK_EXTRA[@]}" "$W/resources.zip"
STRIP=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip
for lib in "$BUILD/libmain.so" "$BUILD/libbbgpu.so" "$BUILD/libbbprepare.so" "$DEPS"/lib/{libSDL3,libavutil,libswresample,libswscale,libavcodec,libavformat}.so \
           "$NDK/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so"; do
    "$STRIP" -o "lib/arm64-v8a/$(basename "$lib")" "$lib"
done
if [ "$SPIDER_MAN" = 1 ] && [ -n "${SPIDER_AOT_TOOLCHAIN:-}" ]; then
    for lib in "$BUILD/libmain_aot.so" "$BUILD/libbbcpu.so"; do
        "$STRIP" -o "lib/arm64-v8a/$(basename "$lib")" "$lib"
    done
fi
# Diagnostics: EXTRA_LIBS=".../libVkLayer_khronos_validation.so" (the layer is looked up in the app's lib/;
# enabled by BB_VK_VALIDATION=1).
# Stripped as the others: the NDK's CMake toolchain builds with -g (debug info with the build's paths).
for extra in ${EXTRA_LIBS:-}; do
    "$STRIP" -o "lib/arm64-v8a/$(basename "$extra")" "$extra"
done
zip -q base.apk classes.dex
zip -q -0 -r base.apk lib
"$BT/zipalign" -f -P 16 4 base.apk aligned.apk
APK=uncharted-g2.apk
[ "$PUBLIC" = 1 ] && APK=uncharted-android.apk
[ "$SPIDER_MAN" = 1 ] && APK=spider-man-android.apk
"$BT/apksigner" sign --ks "$KEYSTORE" --ks-pass "$KEYSTORE_PASS" --out "$APK" aligned.apk
ls -la "$APK"
