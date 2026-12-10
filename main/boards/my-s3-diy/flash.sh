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

    # managed_components/ is gitignored and regenerated on reconfigure, so the
    # local fixes there have to be re-applied before every build.
    "$BOARD_DIR/patch_managed_components.sh"

    # ESP-IDF may reuse esp_app_desc.c.obj during incremental builds, which
    # keeps the old __DATE__/__TIME__ in the flashed image even though the
    # application code changed. Remove it so each normal build reports the
    # actual compile time of this build.
    APP_DESC_OBJ="$REPO_ROOT/build/esp-idf/esp_app_format/CMakeFiles/__idf_esp_app_format.dir/esp_app_desc.c.obj"
    if [[ -f "$APP_DESC_OBJ" ]]; then
        rm -f "$APP_DESC_OBJ"
    fi

    python3 scripts/build.py my-s3-diy --name my-s3-diy --language zh-CN
else
    echo "==> SKIP_BUILD=1, using existing build/..."
fi

echo "==> Flashing and monitoring on $PORT..."
python3 "$IDF_PATH/tools/idf.py" -p "$PORT" flash monitor
