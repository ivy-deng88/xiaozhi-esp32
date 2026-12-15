#!/usr/bin/env bash
set -euo pipefail

BOARD_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$BOARD_DIR/../../.." && pwd)"

PORT="${1:-}"

# The default port depends on the USB-serial chip: the FTDI on the old board
# enumerates as /dev/ttyUSB0, while the QinHeng (1a86:55d3) chip on the new
# board enumerates as /dev/ttyACM0. Prefer the historical default when present,
# otherwise fall back to the single plugged-in ttyACM*/ttyUSB* device, and fail
# early with a clear hint instead of a cryptic esptool error.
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
