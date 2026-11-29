#!/usr/bin/env bash
set -euo pipefail

BOARD_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$BOARD_DIR/../../.." && pwd)"

PORT="${1:-/dev/ttyUSB0}"
IDF_PATH="/home/lrbmike/esp/esp-idf"
IDF_EXPORT="$IDF_PATH/export.sh"

cd "$REPO_ROOT"

if [[ ! -f "$IDF_EXPORT" ]]; then
    echo "ERROR: ESP-IDF export.sh not found: $IDF_EXPORT" >&2
    exit 1
fi

if [[ ! -f "$IDF_PATH/tools/idf.py" ]]; then
    echo "ERROR: idf.py not found: $IDF_PATH/tools/idf.py" >&2
    exit 1
fi

# shellcheck disable=SC1090
source "$IDF_EXPORT"

echo "==> Monitoring on $PORT..."
python3 "$IDF_PATH/tools/idf.py" -p "$PORT" monitor
