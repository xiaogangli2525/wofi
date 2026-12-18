#!/bin/bash
# Native macOS build. Does not write to USB, change NVS or contact a remote PC.
set -eo pipefail
base=$(cd "$(dirname "$0")" && pwd)
if [[ -f "$base/v04/toolchain/env.sh" ]]; then source "$base/v04/toolchain/env.sh"; elif ! command -v idf.py >/dev/null; then echo "Activate ESP-IDF first"; exit 1; fi
cd "$base/muse-esp32s3-ml307c-engineering-20261208-r3/esp32"
opts="sdkconfig.defaults;devices/sdkconfig.muse;devices/sdkconfig.muse-waveshare-s3-175c;$base/config/sdkconfig.engineering"
if [[ -f "$base/config/sdkconfig.local" ]]; then opts="$opts;$base/config/sdkconfig.local"; fi
idf.py -B build-mac -DIDF_TARGET=esp32s3 -DSDKCONFIG="$PWD/build-mac/sdkconfig" -DSDKCONFIG_DEFAULTS="$opts" build
mkdir -p "$base/out"
cp build-mac/muse-gadget.bin "$base/out/muse-gadget-v04-mac.bin"
shasum -a 256 "$base/out/muse-gadget-v04-mac.bin"
