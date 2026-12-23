#!/bin/sh
# Unified automated verification for MPC MCU Bridge (C11 core, Lua 5.4, static ARM ELF,
# Launchers, macOS CoreMIDI loopback, and ASCII/LF hygiene).
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname "$0")" && pwd)
PKG_DIR="$SCRIPT_DIR/package"

PUBLIC_IMAGE="${MPC_MCU_PUBLIC_IMAGE:-mpc-mcu-bridge-build:local}"
ARMHF_IMAGE="${MPC_MCU_ARMHF_IMAGE:-mpclearn-controls-build:latest}"
AARCH64_IMAGE="${MPC_MCU_AARCH64_IMAGE:-mpclearn-build:local}"

if [ "${MPC_MCU_SKIP_BUILD:-0}" != "1" ]; then
    sh "$SCRIPT_DIR/build.sh"
fi

ensure_public_image() {
    if ! docker image inspect "$PUBLIC_IMAGE" >/dev/null 2>&1; then
        echo "Building Docker toolchain image $PUBLIC_IMAGE from $SCRIPT_DIR/Dockerfile..." >&2
        docker build -t "$PUBLIC_IMAGE" "$SCRIPT_DIR" >&2
    fi
}

if [ "${MPC_MCU_USE_PUBLIC_DOCKERFILE:-0}" = "1" ]; then
    ensure_public_image
    ARMHF_IMAGE="$PUBLIC_IMAGE"
    AARCH64_IMAGE="$PUBLIC_IMAGE"
else
    if ! docker image inspect "$ARMHF_IMAGE" >/dev/null 2>&1; then
        ensure_public_image
        ARMHF_IMAGE="$PUBLIC_IMAGE"
    fi
    if ! docker image inspect "$AARCH64_IMAGE" >/dev/null 2>&1; then
        ensure_public_image
        AARCH64_IMAGE="$PUBLIC_IMAGE"
    fi
fi

echo "=== [1/7] C11 MIDI bridge core unit tests ==="
"$PKG_DIR/mcu_bridge_core_test"

is_lua54_bin() {
    bin_name="$1"
    [ -n "$bin_name" ] || return 1
    command -v "$bin_name" >/dev/null 2>&1 || return 1
    ver_out=$("$bin_name" -v 2>&1 || true)
    case "$ver_out" in
        *"Lua 5.4"*) return 0 ;;
        *) return 1 ;;
    esac
}

USE_CONTAINER_LUA=1
LUA_BIN=""
LUAC_BIN=""

if [ "${MPC_MCU_USE_PUBLIC_DOCKERFILE:-0}" != "1" ]; then
    if [ -n "${LUAC54:-}" ] && [ -x "${LUAC54}" ]; then
        PATH="$(dirname "${LUAC54}"):$PATH"
        export PATH
    elif [ -n "${LUA54_BINDIR:-}" ] && [ -d "${LUA54_BINDIR}" ]; then
        PATH="${LUA54_BINDIR}:$PATH"
        export PATH
    elif [ -x "$PKG_DIR/lua-5.4.7/src/luac5.4" ] || [ -x "$PKG_DIR/lua-5.4.7/src/luac" ]; then
        PATH="$PKG_DIR/lua-5.4.7/src:$PATH"
        export PATH
    fi

    if [ -n "${LUA:-}" ]; then
        if is_lua54_bin "$LUA"; then
            LUA_BIN="$LUA"
        fi
    elif is_lua54_bin "lua5.4"; then
        LUA_BIN="lua5.4"
    elif is_lua54_bin "lua"; then
        LUA_BIN="lua"
    fi

    if command -v luac5.4 >/dev/null 2>&1; then
        if is_lua54_bin "luac5.4"; then
            LUAC_BIN="luac5.4"
        fi
    elif command -v luac >/dev/null 2>&1; then
        if is_lua54_bin "luac"; then
            LUAC_BIN="luac"
        fi
    fi

    if [ -n "$LUA_BIN" ] && [ -n "$LUAC_BIN" ]; then
        USE_CONTAINER_LUA=0
    fi
fi

echo "=== [2/7] Lua 5.4 controller script unit + C-core E2E tests ==="
if [ "$USE_CONTAINER_LUA" -eq 0 ]; then
    MCU_BRIDGE_TEST_BIN="$PKG_DIR/mcu_bridge_core_test" \
        "$LUA_BIN" "$SCRIPT_DIR/test-lua.lua"
else
    ensure_public_image
    echo "  (running Lua 5.4 unit + C-core E2E suite inside $PUBLIC_IMAGE)"
    docker run --rm --network none \
        -v "$SCRIPT_DIR:/work:ro" -w /work \
        "$PUBLIC_IMAGE" \
        sh -eu -c '
            gcc -std=c11 -Wall -Wextra -Werror -O2 \
                /work/mcu_bridge_core.c \
                /work/mcu_bridge_core_test.c \
                -o /tmp/mcu_bridge_core_test
            /tmp/mcu_bridge_core_test
            MCU_BRIDGE_TEST_BIN=/tmp/mcu_bridge_core_test lua5.4 /work/test-lua.lua
        '
fi

echo "=== [3/7] Akai MPC 3.11 strict controller script validator ==="
SDK_DIR="${MPC_SDK_DIR:-$HOME/src/mpc-sdk}"
SDK_VALIDATOR_REL="features/code/midi-controller-scripts/skills/write-mpc-controller-script/check_controller_script.py"
if [ -f "$SDK_DIR/$SDK_VALIDATOR_REL" ]; then
    SDK_ABS=$(CDPATH= cd -- "$SDK_DIR" && pwd)
    if [ "$USE_CONTAINER_LUA" -eq 0 ]; then
        python3 "$SDK_ABS/$SDK_VALIDATOR_REL" --strict "$SCRIPT_DIR/mpcMcuBridge.ini"
    else
        ensure_public_image
        docker run --rm --network none \
            -v "$SCRIPT_DIR:/work:ro" \
            -v "$SDK_ABS:/mpc-sdk:ro" \
            -w /work \
            "$PUBLIC_IMAGE" \
            python3 "/mpc-sdk/$SDK_VALIDATOR_REL" --strict /work/mpcMcuBridge.ini
    fi
elif [ "${MPC_MCU_REQUIRE_SDK:-0}" = "1" ]; then
    echo "ERROR: Akai MPC SDK validator not found at $SDK_DIR/$SDK_VALIDATOR_REL (MPC_MCU_REQUIRE_SDK=1)" >&2
    exit 1
else
    echo "Skipping optional Akai MPC SDK strict validator ($SDK_DIR/$SDK_VALIDATOR_REL not found; set MPC_SDK_DIR to enable)."
fi

echo "=== [4/7] Static Linux ELF zero-NEEDED & armhf/aarch64 self-tests ==="
for elf_bin in \
    "$PKG_DIR/mpc-mcu-bridge-armhf" \
    "$PKG_DIR/mcu-loopback-alsa-armhf" \
    "$PKG_DIR/mpc-mcu-bridge-aarch64" \
    "$PKG_DIR/mcu-loopback-alsa-aarch64"; do
    file_out=$(file "$elf_bin")
    printf '  %s\n' "$file_out"
    case "$file_out" in
        *"statically linked"*) ;;
        *)
            echo "ERROR: $elf_bin is not statically linked!" >&2
            exit 1
            ;;
    esac
done

docker run --rm --network none \
    -v "$SCRIPT_DIR:/work:ro" -w /work \
    "$ARMHF_IMAGE" \
    sh -eu -c '
        for b in package/mpc-mcu-bridge-armhf package/mcu-loopback-alsa-armhf; do
            out=$(arm-linux-gnueabihf-readelf -d "$b")
            printf "%s\n" "$out" | grep -Fq "no dynamic section"
            if printf "%s\n" "$out" | grep -Fq "NEEDED"; then
                echo "ERROR: NEEDED dynamic entry in $b" >&2
                exit 1
            fi
        done
    '

docker run --rm --network none \
    -v "$SCRIPT_DIR:/work:ro" -w /work \
    "$AARCH64_IMAGE" \
    sh -eu -c '
        for b in package/mpc-mcu-bridge-aarch64 package/mcu-loopback-alsa-aarch64; do
            out=$(aarch64-linux-gnu-readelf -d "$b")
            printf "%s\n" "$out" | grep -Fq "no dynamic section"
            if printf "%s\n" "$out" | grep -Fq "NEEDED"; then
                echo "ERROR: NEEDED dynamic entry in $b" >&2
                exit 1
            fi
        done
        if [ "$(uname -m)" = "aarch64" ]; then
            ./package/mpc-mcu-bridge-aarch64 --self-test
            ./package/mcu-loopback-alsa-aarch64 --self-test
        else
            qemu-aarch64-static ./package/mpc-mcu-bridge-aarch64 --self-test
            qemu-aarch64-static ./package/mcu-loopback-alsa-aarch64 --self-test
        fi
        qemu-arm-static ./package/mpc-mcu-bridge-armhf --self-test
        qemu-arm-static ./package/mcu-loopback-alsa-armhf --self-test
    '

echo "=== [5/7] Standalone Launchers & macOS installer tests ==="
sh "$SCRIPT_DIR/test-launchers.sh"

if [ "$(uname -s)" = "Darwin" ]; then
    echo "=== [6/7] Universal macOS lipo check, self-test & live CoreMIDI round-trip ==="
    for mac_bin in "$PKG_DIR/mpc-mcu-bridge-macos" "$PKG_DIR/mcu-loopback-macos"; do
        lipo_out=$(lipo -info "$mac_bin")
        printf '  %s\n' "$lipo_out"
        case "$lipo_out" in
            *x86_64*arm64*|*arm64*x86_64*) ;;
            *)
                echo "ERROR: $mac_bin is not universal (arm64 + x86_64)!" >&2
                exit 1
                ;;
        esac
    done
    "$PKG_DIR/mpc-mcu-bridge-macos" --self-test
    "$PKG_DIR/mcu-loopback-macos" --full-peer-test "$PKG_DIR/mpc-mcu-bridge-macos"
else
    echo "=== [6/7] Skipping macOS CoreMIDI runtime checks on non-Darwin host ==="
fi

echo "=== [7/7] ASCII / LF hygiene & README lint ==="
python3 - "$SCRIPT_DIR" <<'PY'
import sys
from pathlib import Path

root = Path(sys.argv[1]).resolve()
skip_parts = {".git", "dist", "package"}
checked = 0
for p in sorted(root.rglob("*")):
    rel_parts = p.relative_to(root).parts
    if any(part in skip_parts for part in rel_parts):
        continue
    if p.name == ".DS_Store" or p.name.endswith(".DS_Store"):
        continue
    if not p.is_file():
        continue
    data = p.read_bytes()
    if b"\r" in data:
        raise AssertionError(f"CRLF byte found in {p}")
    try:
        data.decode("ascii")
    except UnicodeDecodeError as exc:
        raise AssertionError(f"Non-ASCII byte found in {p}: {exc}")
    checked += 1
print(f"ASCII + LF check: PASS ({checked} source files)")
PY

if [ -f "$HOME/.agents/skills/ste-writing/scripts/ste_lint.py" ]; then
    python3 "$HOME/.agents/skills/ste-writing/scripts/ste_lint.py" \
        --mode flavored "$SCRIPT_DIR/README.md"
fi

echo "check.sh: ALL CHECKS PASSED"
