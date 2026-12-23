#!/bin/sh
# Installs or removes MPC MCU Bridge controller script files for MPC 3.11 Desktop on macOS.
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname "$0")" && pwd)
PREFIX="${HOME}/Library/Application Support/Akai/MPC 3"
UNINSTALL=0

while [ "$#" -gt 0 ]; do
    case "$1" in
        --prefix)
            if [ "$#" -lt 2 ]; then
                echo "Missing directory after --prefix" >&2
                exit 2
            fi
            PREFIX="$2"
            shift 2
            ;;
        --prefix=*)
            PREFIX="${1#--prefix=}"
            shift
            ;;
        --uninstall)
            UNINSTALL=1
            shift
            ;;
        --help|-h)
            echo "Usage: $0 [--prefix <mpc3_app_support_dir>] [--uninstall]"
            exit 0
            ;;
        *)
            echo "Unknown option: $1" >&2
            echo "Usage: $0 [--prefix <mpc3_app_support_dir>] [--uninstall]" >&2
            exit 2
            ;;
    esac
done

DEST_DIR="${PREFIX}/Devices/MPC MCU Bridge"

if [ "$UNINSTALL" -eq 1 ]; then
    rm -f "${DEST_DIR}/mpcMcuBridge.ini" "${DEST_DIR}/mpcMcuBridge.lua"
    if [ -d "$DEST_DIR" ]; then
        rmdir "$DEST_DIR" 2>/dev/null || true
    fi
    echo "Removed MPC MCU Bridge controller script from: ${DEST_DIR}"
    exit 0
fi

if [ -f "${SCRIPT_DIR}/Devices/MPC MCU Bridge/mpcMcuBridge.ini" ] && \
   [ -f "${SCRIPT_DIR}/Devices/MPC MCU Bridge/mpcMcuBridge.lua" ]; then
    SRC_DIR="${SCRIPT_DIR}/Devices/MPC MCU Bridge"
elif [ -f "${SCRIPT_DIR}/mpcMcuBridge.ini" ] && [ -f "${SCRIPT_DIR}/mpcMcuBridge.lua" ]; then
    SRC_DIR="${SCRIPT_DIR}"
else
    echo "Cannot locate mpcMcuBridge.ini and mpcMcuBridge.lua next to $0" >&2
    exit 1
fi

mkdir -p "$DEST_DIR"
cp "${SRC_DIR}/mpcMcuBridge.ini" "${DEST_DIR}/mpcMcuBridge.ini"
cp "${SRC_DIR}/mpcMcuBridge.lua" "${DEST_DIR}/mpcMcuBridge.lua"
chmod 0644 "${DEST_DIR}/mpcMcuBridge.ini" "${DEST_DIR}/mpcMcuBridge.lua"

cat <<EOF
Installed MPC MCU Bridge controller script to:
  ${DEST_DIR}/mpcMcuBridge.ini
  ${DEST_DIR}/mpcMcuBridge.lua

Next steps for MPC 3.11 Desktop:
  1. Start ./mpc-mcu-bridge-macos (leave it running while using MPC 3).
  2. Open MPC 3.app (if already open, run Tools > Reload Controller Scripts).
  3. In Preferences > MIDI / Sync, keep Track, Global, and Control OFF on both
     your physical MCU ports (such as X-Touch INT / X-Touch EXT) and MPC MCU Bridge.
EOF
