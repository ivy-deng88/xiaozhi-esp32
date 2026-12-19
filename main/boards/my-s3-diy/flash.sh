#!/usr/bin/env bash
set -euo pipefail

BOARD_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$BOARD_DIR/../../.." && pwd)"

PORT="${1:-}"

# The default port depends on the USB-serial chip: the FTDI on the old board
# enumerates as /dev/ttyUSB0, while the QinHeng (1a86:55d3) chip on the new
# board enumerates as /dev/ttyACM0. Prefer the historical default when present,
# otherwise fall back to the single plugged-in ttyACM*/ttyUSB* device, and fail
# early (before building) with a clear hint instead of a cryptic esptool error.
if [[ -z "$PORT" ]]; then
    if [[ -e /dev/ttyUSB0 ]]; then
        PORT="/dev/ttyUSB0"
    else
        shopt -s nullglob
        tty_acm=(/dev/ttyACM*)
        tty_usb=(/dev/ttyUSB*)
        shopt -u nullglob
        if [[ ${#tty_acm[@]} -eq 1 ]]; then
            PORT="${tty_acm[0]}"
        elif [[ ${#tty_usb[@]} -eq 1 ]]; then
            PORT="${tty_usb[0]}"
        else
            echo "ERROR: could not auto-detect a serial port. Candidates:" >&2
            ls -l /dev/ttyUSB* /dev/ttyACM* /dev/serial/by-id/* >&2 2>/dev/null || true
            echo "Pass the port explicitly, e.g.: $0 /dev/ttyACM0" >&2
            exit 1
        fi
    fi
fi

if [[ ! -e "$PORT" ]]; then
    echo "ERROR: serial port not found: $PORT" >&2
    ls -l /dev/ttyUSB* /dev/ttyACM* /dev/serial/by-id/* >&2 2>/dev/null || true
    echo "Hint: check the cable/board is plugged in, or pass another port: $0 /dev/ttyACM0" >&2
    exit 1
fi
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

    # WAKE_WORD=<esp-sr model> selects the wake-word model for this build
    # (e.g. wn9_xiaomingtongxue_tts2 = 「小明同学」); unset keeps the default
    # (wn9_nihaoxiaozhi_tts = 「你好小智」). Use different wake words per
    # physical board when two boards share a room, so only the intended
    # device wakes up. List models with: python3 scripts/build.py --list-wake-words
    WAKE_WORD_ARGS=()
    if [[ "${WAKE_WORD:-}" == "custom" ]]; then
        WAKE_WORD_ARGS=(
            --custom-wake-word "${CUSTOM_WAKE_WORD:-ni hao xiao huang}"
            --custom-wake-word-display "${CUSTOM_WAKE_WORD_DISPLAY:-你好小黄}"
            --custom-wake-word-threshold "${CUSTOM_WAKE_WORD_THRESHOLD:-20}"
        )
        echo "==> Custom Multinet wake word: ${CUSTOM_WAKE_WORD:-ni hao xiao huang} (${CUSTOM_WAKE_WORD_DISPLAY:-你好小黄})"
    elif [[ -n "${WAKE_WORD:-}" ]]; then
        WAKE_WORD_ARGS=(--wake-word "$WAKE_WORD")
        echo "==> Wake word model: $WAKE_WORD"
    fi
    python3 scripts/build.py my-s3-diy --name my-s3-diy --language zh-CN "${WAKE_WORD_ARGS[@]}"
else
    echo "==> SKIP_BUILD=1, using existing build/..."
    if [[ -n "${WAKE_WORD:-}" ]]; then
        echo "WARNING: WAKE_WORD=$WAKE_WORD is ignored with SKIP_BUILD=1; the wake word is baked in at build time. Drop SKIP_BUILD to rebuild with it." >&2
    fi
fi

echo "==> Flashing and monitoring on $PORT..."
python3 "$IDF_PATH/tools/idf.py" -p "$PORT" flash monitor
