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
# SPIDER_MAN=1 or ELDEN_RING=1 builds a standalone launcher for an extracted PS4 game.
PUBLIC=${PUBLIC:-0}
APP_ID=${APP_ID:-dev.unchartedandroid}
SPIDER_MAN=${SPIDER_MAN:-0}
ELDEN_RING=${ELDEN_RING:-0}
STANDALONE_NAME=
if [ "$ELDEN_RING" = 1 ] && [ "$SPIDER_MAN" = 1 ]; then
    echo "Choose one standalone target." >&2
    exit 1
fi
if [ "$SPIDER_MAN" = 1 ]; then
    PUBLIC=1
    APP_ID=com.daedalus.spiderman
    STANDALONE_NAME="Spider-Man Daedalus"
elif [ "$ELDEN_RING" = 1 ]; then
    PUBLIC=1
    APP_ID=com.daedalus.eldenring
    STANDALONE_NAME="Elden Ring Daedalus"
fi
ASSETS_DIR=${ASSETS_DIR:-${PRESETS_DIR:-}}
KEYSTORE=${KEYSTORE:-$HOME/android/debug.keystore}
KEYSTORE_PASS=${KEYSTORE_PASS:-pass:android}
MANIFEST=$HERE/AndroidManifest.xml
# The version: android/VERSION (major.minor.patch); the code is major*10000 + minor*100 + patch.
VERSION_FILE="$HERE/../../../VERSION"
[ "$SPIDER_MAN" = 1 ] && VERSION_FILE="$HERE/../../../SPIDER_MAN_VERSION"
[ "$ELDEN_RING" = 1 ] && VERSION_FILE="$HERE/../../../ELDEN_RING_VERSION"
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
if [ -n "$STANDALONE_NAME" ]; then
    sed -e "s/Uncharted Daedalus/$STANDALONE_NAME/" \
        -e 's|@drawable/collection|@android:drawable/ic_media_play|' \
        -e "s/com[.]daedalus[.]uncharted[.]game/$APP_ID.game/" \
        "$MANIFEST" > "$W/AndroidManifest.xml"
    MANIFEST="$W/AndroidManifest.xml"
    if [ "$APP_ID" = com.daedalus.eldenring ]; then
        # Keep the launcher and game in one Android task. Launcher finishes on play.
        sed -i -e 's|@android:drawable/ic_media_play|@drawable/elden_icon|' -e '/android:taskAffinity=/d' \
            -e 's/android:launchMode="singleInstance"/android:launchMode="singleTop"/' \
            -e 's/android:launchMode="singleTask"/android:launchMode="singleTop"/' "$MANIFEST"
    fi
fi
if [ "$SPIDER_MAN" = 1 ]; then
    cp "$HERE/spider-man-patches.json" "$W/assets/"
elif [ "$ELDEN_RING" != 1 ]; then
    cp -r "$HERE/../recipes" "$W/assets/"
fi
cp "$HERE/../../../localization/strings.json" "$W/assets/translations.json"
mkdir -p "$W/res/drawable"
cp -r "$HERE/res/". "$W/res/"
if [ "$ELDEN_RING" = 1 ]; then
    cp "$HERE/elden_icon.xml" "$W/res/drawable/"
    cp "$HERE/elden_landscape.webp" "$W/assets/"
fi
if [ -n "$ASSETS_DIR" ]; then cp -r "$ASSETS_DIR"/. "$W/assets/"; fi
if [ -z "$STANDALONE_NAME" ]; then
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
# Pinned comparison package. A normal source build uses the same stable renderer sources.
if [ "$ELDEN_RING" = 1 ] && [ -n "${ER_BASE216_APK:-}" ]; then
    : "${ER_BASE216_APK:?Set ER_BASE216_APK to the original 0.2.16 Actions APK}"
    printf '%s  %s\n' 4de1ebb187c5bb0d1fcccffa3788e6b186984ea785a36d67df45a63fd23fe641 "$ER_BASE216_APK" | sha256sum -c -
    unzip -oq "$ER_BASE216_APK" 'lib/arm64-v8a/*.so'
else
for lib in "$BUILD/libmain.so" "$BUILD/libbbgpu.so" "$BUILD/libbbprepare.so" "$DEPS"/lib/{libSDL3,libavutil,libswresample,libswscale,libavcodec,libavformat}.so \
           "$NDK/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so"; do
    "$STRIP" -o "lib/arm64-v8a/$(basename "$lib")" "$lib"
done
# Diagnostics: EXTRA_LIBS=".../libVkLayer_khronos_validation.so" (the layer is looked up in the app's lib/;
# enabled by BB_VK_VALIDATION=1).
# Stripped as the others: the NDK's CMake toolchain builds with -g (debug info with the build's paths).
for extra in ${EXTRA_LIBS:-}; do
    "$STRIP" -o "lib/arm64-v8a/$(basename "$extra")" "$extra"
done
if [ -n "${ER_BBR_SRC:-}" ]; then
    for soname in libmain_aot.so libbbcpu.so; do
        "$STRIP" -o "lib/arm64-v8a/$soname" "$BUILD/$soname"
    done
    cp "$WORK/elden-bbr/out/android-aot/jniLibs/arm64-v8a/libbbrecomp.so" lib/arm64-v8a/
fi
fi
if [ "$ELDEN_RING" = 1 ]; then
    # A reused native build directory must never reintroduce a second renderer.
    for so in lib/arm64-v8a/*.so; do
        case "$(basename "$so")" in
            liber[0-9]*.so) echo "Unexpected renderer variant: $so" >&2; exit 1 ;;
        esac
    done
fi
zip -q base.apk classes.dex
zip -q -0 -r base.apk lib
"$BT/zipalign" -f -P 16 4 base.apk aligned.apk
APK=uncharted-g2.apk
[ "$PUBLIC" = 1 ] && APK=uncharted-android.apk
[ "$SPIDER_MAN" = 1 ] && APK=spider-man-android.apk
[ "$ELDEN_RING" = 1 ] && APK=elden-ring-android.apk
"$BT/apksigner" sign --ks "$KEYSTORE" --ks-pass "$KEYSTORE_PASS" --out "$APK" aligned.apk
ls -la "$APK"
