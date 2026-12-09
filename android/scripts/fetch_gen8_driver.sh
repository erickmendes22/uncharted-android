#!/usr/bin/env bash
set -euo pipefail
out=${1:?asset directory}
mkdir -p "$out/drivers"
if [[ ${ELDEN_RING:-0} == 1 ]]; then
    file="$out/drivers/Turnip_Gen8_V39_Patched.zip"
    url="https://github.com/StevenMXZ/Adreno-Tools-Drivers/releases/download/v39/Turnip_Gen8_V39_Patched.zip"
    sha256="bd457b30f195cf93a334b5302c221b1b5cb59c79c485935decf95d560a38c8a2"
else
    file="$out/drivers/Turnip_Gen8_V37.zip"
    url="https://github.com/ducvd89/Bloodborne-Android/releases/download/turnip-android-gen8-26.3.0-9c7e022/Turnip_Gen8_V37.zip"
    sha256="d0335542ec996fe33e83dfbec0d86aed301da95d22b671a88b40a4722d115b48"
fi
curl --fail --location --retry 3 --output "$file" "$url"
echo "$sha256  $file" | sha256sum --check --status
