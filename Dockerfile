FROM debian:bookworm-slim@sha256:88200866dfff7ea7f5cbcb6ec7c8a701889efe6fe859fe64d6990e4b07ea4171

RUN set -eu; \
    host_arch="$(dpkg --print-architecture)"; \
    dpkg --add-architecture armhf; \
    dpkg --add-architecture arm64; \
    apt-get update; \
    pkgs="gcc libc6-dev binutils file lua5.4 python3 qemu-user-static gcc-arm-linux-gnueabihf binutils-arm-linux-gnueabihf libc6-dev-armhf-cross libc6-dev:armhf"; \
    if [ "$host_arch" = "arm64" ]; then \
        pkgs="$pkgs binutils-aarch64-linux-gnu libc6-dev:arm64"; \
    else \
        pkgs="$pkgs gcc-aarch64-linux-gnu binutils-aarch64-linux-gnu libc6-dev-arm64-cross libc6-dev:arm64"; \
    fi; \
    apt-get install -y --no-install-recommends $pkgs; \
    if [ "$host_arch" = "arm64" ]; then \
        [ -x /usr/bin/aarch64-linux-gnu-gcc ] || ln -s gcc /usr/bin/aarch64-linux-gnu-gcc; \
        [ -x /usr/bin/aarch64-linux-gnu-readelf ] || ln -s readelf /usr/bin/aarch64-linux-gnu-readelf; \
    fi; \
    for tool in \
        gcc \
        arm-linux-gnueabihf-gcc \
        arm-linux-gnueabihf-readelf \
        aarch64-linux-gnu-gcc \
        aarch64-linux-gnu-readelf \
        qemu-arm-static \
        qemu-aarch64-static \
        lua5.4 \
        luac5.4 \
        python3 \
        file; do \
        command -v "$tool" >/dev/null; \
    done; \
    rm -rf /var/lib/apt/lists/*

WORKDIR /work
