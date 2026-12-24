#!/usr/bin/env bash
# Fetches the pinned, redistributable Android compiler bundle used by SpiderAot.java.
# It contains no game-derived native code; that library is compiled from the user's own dump.
set -euo pipefail

OUT=${1:?usage: fetch_spider_aot_toolchain.sh <output-directory>}
URL=https://github.com/ducvd89/Bloodborne-android-rebuild-tool/releases/download/v1.3.0/bb-recomp-android-aarch64.tar.xz
SHA256=e0598aebe5b148419d06484e2f02aa19a2a2743915cfdd87a45da814f34d0681
mkdir -p "$OUT"
ARCHIVE="$OUT/bb-recomp-android-aarch64.tar.xz"
PART="$ARCHIVE.part"

if [ ! -f "$ARCHIVE" ] || ! printf '%s  %s\n' "$SHA256" "$ARCHIVE" | sha256sum -c --status; then
    rm -f "$PART"
    curl --fail --location --retry 3 --silent --show-error "$URL" -o "$PART"
    printf '%s  %s\n' "$SHA256" "$PART" | sha256sum -c -
    mv "$PART" "$ARCHIVE"
fi

if [ ! -x "$OUT/android/libbbrecomp.so" ] || [ ! -f "$OUT/android/.sha256" ] ||
   [ "$(cat "$OUT/android/.sha256")" != "$SHA256" ]; then
    rm -rf "$OUT/android"
    tar -C "$OUT" -xJf "$ARCHIVE"
    printf '%s\n' "$SHA256" > "$OUT/android/.sha256"
fi

for path in libbbrecomp.so bundle licenses VERSION README-ANDROID.md; do
    [ -e "$OUT/android/$path" ] || { echo "AOT package is missing $path" >&2; exit 1; }
done
echo "Verified bb-recomp $(head -n 1 "$OUT/android/VERSION") toolchain in $OUT/android"
