#!/usr/bin/env bash
set -euo pipefail

BOARD_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$BOARD_DIR/../../.." && pwd)"

PORT="${1:-/dev/ttyUSB0}"
IDF_EXPORT="/home/lrbmike/esp/esp-idf/export.sh"

cd "$REPO_ROOT"

if [[ ! -f "$IDF_EXPORT" ]]; then
    echo "ERROR: ESP-IDF export.sh not found: $IDF_EXPORT" >&2
    exit 1
fi

# shellcheck disable=SC1090
source "$IDF_EXPORT"

if [[ -z "${IDF_PATH:-}" || ! -f "$IDF_PATH/tools/idf.py" ]]; then
    echo "ERROR: IDF_PATH is not set correctly after sourcing ESP-IDF." >&2
    exit 1
fi

if [[ "${SKIP_BUILD:-0}" != "1" ]]; then
    echo "==> Building my-s3-diy (zh-CN)..."
    python3 scripts/build.py my-s3-diy --name my-s3-diy --language zh-CN
else
    echo "==> SKIP_BUILD=1, using existing build/..."
fi

echo "==> Flashing and monitoring on $PORT..."
python3 "$IDF_PATH/tools/idf.py" -p "$PORT" flash monitor
