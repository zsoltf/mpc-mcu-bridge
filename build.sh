#!/bin/sh
# Builds universal macOS CoreMIDI and static Linux ALSA (/dev/snd/seq) MCU bridge
# and loopback binaries into gitignored package/.
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname "$0")" && pwd)
PKG_DIR="$SCRIPT_DIR/package"

PUBLIC_IMAGE="${MPC_MCU_PUBLIC_IMAGE:-mpc-mcu-bridge-build:local}"
ARMHF_IMAGE="${MPC_MCU_ARMHF_IMAGE:-mpclearn-controls-build:latest}"
AARCH64_IMAGE="${MPC_MCU_AARCH64_IMAGE:-mpclearn-build:local}"

PUBLIC_IMAGE_READY=0
ensure_public_image() {
    if [ "$PUBLIC_IMAGE_READY" -eq 0 ]; then
        echo "Building Docker toolchain image $PUBLIC_IMAGE from $SCRIPT_DIR/Dockerfile..." >&2
        docker build -t "$PUBLIC_IMAGE" "$SCRIPT_DIR" >&2
        PUBLIC_IMAGE_READY=1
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

mkdir -p "$PKG_DIR"

echo "[1/4] Building host C11 core unit test ($PKG_DIR/mcu_bridge_core_test)..."
cc -std=c11 -Wall -Wextra -Werror -O2 \
    "$SCRIPT_DIR/mcu_bridge_core.c" \
    "$SCRIPT_DIR/mcu_bridge_core_test.c" \
    -o "$PKG_DIR/mcu_bridge_core_test"

if [ "$(uname -s)" = "Darwin" ]; then
    echo "[2/4] Building universal (arm64 + x86_64) macOS CoreMIDI binaries..."
    cc -std=c11 -Wall -Wextra -Werror -O2 \
        -mmacosx-version-min=10.15 \
        -arch arm64 -arch x86_64 \
        "$SCRIPT_DIR/mcu_bridge_core.c" \
        "$SCRIPT_DIR/mpc_mcu_bridge_macos.c" \
        -framework CoreMIDI -framework CoreFoundation \
        -o "$PKG_DIR/mpc-mcu-bridge-macos"

    cc -std=c11 -Wall -Wextra -Werror -O2 \
        -mmacosx-version-min=10.15 \
        -arch arm64 -arch x86_64 \
        "$SCRIPT_DIR/mcu_bridge_core.c" \
        "$SCRIPT_DIR/mcu_loopback_macos.c" \
        -framework CoreMIDI -framework CoreFoundation \
        -o "$PKG_DIR/mcu-loopback-macos"
else
    echo "[2/4] Skipping macOS CoreMIDI build on non-Darwin host."
fi

echo "[3/4] Building static Linux armhf (Gen1) ALSA /dev/snd/seq binaries via $ARMHF_IMAGE..."
docker run --rm --network none \
    -v "$SCRIPT_DIR:/work" -w /work \
    "$ARMHF_IMAGE" \
    sh -eu -c '
        arm-linux-gnueabihf-gcc -static -std=c11 -Wall -Wextra -Werror -O2 \
            ./mcu_bridge_core.c \
            ./mpc_mcu_bridge_alsa.c \
            -o package/mpc-mcu-bridge-armhf
        arm-linux-gnueabihf-gcc -static -std=c11 -Wall -Wextra -Werror -O2 \
            ./mcu_bridge_core.c \
            ./mcu_loopback_alsa.c \
            -o package/mcu-loopback-alsa-armhf
    '

echo "[4/4] Building static Linux aarch64 (Gen2 / Live III) ALSA /dev/snd/seq binaries via $AARCH64_IMAGE..."
docker run --rm --network none \
    -v "$SCRIPT_DIR:/work" -w /work \
    "$AARCH64_IMAGE" \
    sh -eu -c '
        aarch64-linux-gnu-gcc -static -std=c11 -Wall -Wextra -Werror -O2 \
            ./mcu_bridge_core.c \
            ./mpc_mcu_bridge_alsa.c \
            -o package/mpc-mcu-bridge-aarch64
        aarch64-linux-gnu-gcc -static -std=c11 -Wall -Wextra -Werror -O2 \
            ./mcu_bridge_core.c \
            ./mcu_loopback_alsa.c \
            -o package/mcu-loopback-alsa-aarch64
    '

chmod 0755 \
    "$PKG_DIR/mcu_bridge_core_test" \
    "$PKG_DIR/mpc-mcu-bridge-armhf" \
    "$PKG_DIR/mcu-loopback-alsa-armhf" \
    "$PKG_DIR/mpc-mcu-bridge-aarch64" \
    "$PKG_DIR/mcu-loopback-alsa-aarch64"
if [ -f "$PKG_DIR/mpc-mcu-bridge-macos" ]; then
    chmod 0755 "$PKG_DIR/mpc-mcu-bridge-macos" "$PKG_DIR/mcu-loopback-macos"
fi

echo "build.sh: complete ($PKG_DIR)"
