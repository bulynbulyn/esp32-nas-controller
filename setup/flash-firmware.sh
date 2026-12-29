#!/usr/bin/env bash
set -euo pipefail

PORT="${1:-/dev/ttyACM0}"
SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
FIRMWARE_DIR="$(cd -- "$SCRIPT_DIR/../firmware" && pwd)"
IDF_PATH="${IDF_PATH:-$HOME/esp/esp-idf}"

if [[ ! -f "$IDF_PATH/export.sh" ]]; then
    echo "找不到 ESP-IDF: $IDF_PATH/export.sh（可通过 IDF_PATH 指定）" >&2
    exit 1
fi

# shellcheck disable=SC1091
source "$IDF_PATH/export.sh" >/dev/null
cd "$FIRMWARE_DIR"

idf.py -p "$PORT" flash
