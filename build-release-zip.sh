#!/bin/sh
# Stages and packages mpc-mcu-bridge-<version>.zip + SHA256SUMS, then extracts
# and verifies the archive across macOS CoreMIDI and Linux armhf/aarch64 containers.
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname "$0")" && pwd)

if [ ! -f "$SCRIPT_DIR/VERSION" ]; then
    echo "ERROR: missing $SCRIPT_DIR/VERSION" >&2
    exit 1
fi
VERSION=$(tr -d ' \t\r\n' < "$SCRIPT_DIR/VERSION")
case "$VERSION" in
    v[0-9]*.[0-9]*.[0-9]*) ;;
    *)
        echo "ERROR: invalid VERSION '$VERSION' in $SCRIPT_DIR/VERSION (expected vX.Y.Z)" >&2
        exit 1
        ;;
esac

if [ -n "${MPC_MCU_OUT_DIR:-}" ]; then
    OUT_DIR="$MPC_MCU_OUT_DIR"
else
    PARENT_PAIR="$(basename "$(dirname "$SCRIPT_DIR")")/$(basename "$SCRIPT_DIR")"
    ANCIENT_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/../.." 2>/dev/null && pwd || printf '')
    if [ "$PARENT_PAIR" = "controllers/mcu-lua-bridge" ] && \
       [ -n "$ANCIENT_ROOT" ] && \
       [ -f "$ANCIENT_ROOT/release/mcu-bridge-public-files.json" ]; then
        OUT_DIR="$ANCIENT_ROOT/artifacts/mcu-bridge-release-${VERSION}"
    else
        OUT_DIR="$SCRIPT_DIR/dist"
    fi
fi

if [ "${MPC_MCU_SKIP_BUILD:-0}" != "1" ]; then
    sh "$SCRIPT_DIR/build.sh"
fi

PUBLIC_IMAGE="${MPC_MCU_PUBLIC_IMAGE:-mpc-mcu-bridge-build:local}"
ARMHF_IMAGE="${MPC_MCU_ARMHF_IMAGE:-mpclearn-controls-build:latest}"
AARCH64_IMAGE="${MPC_MCU_AARCH64_IMAGE:-mpclearn-build:local}"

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

if [ ! -f "$SCRIPT_DIR/package/mpc-mcu-bridge-macos" ]; then
    echo "ERROR: missing $SCRIPT_DIR/package/mpc-mcu-bridge-macos; packaging the multi-platform release archive requires macOS + Docker." >&2
    exit 1
fi

mkdir -p "$OUT_DIR"

exec python3 - "$SCRIPT_DIR" "$OUT_DIR" "$VERSION" "$ARMHF_IMAGE" "$AARCH64_IMAGE" <<'PY'
import hashlib
import shutil
import stat
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

src_dir = Path(sys.argv[1]).resolve()
out_dir = Path(sys.argv[2]).resolve()
version = sys.argv[3]
armhf_image = sys.argv[4]
aarch64_image = sys.argv[5]
pkg_dir = src_dir / "package"

bundle_name = f"mpc-mcu-bridge-{version}"
zip_path = out_dir / f"{bundle_name}.zip"
sums_path = out_dir / "SHA256SUMS"

FIXED_ZIP_DT = (2026, 1, 1, 0, 0, 0)

# (source_path, archive_rel_under_bundle, unix_mode, is_text)
manifest_items = [
    (src_dir / "README.md", "README.md", 0o644, True),
    (src_dir / "LICENSE", "LICENSE", 0o644, True),
    (
        src_dir / "Launchers" / "MPC MCU Bridge" / "launcher.json",
        "Launchers/MPC MCU Bridge/launcher.json",
        0o644,
        True,
    ),
    (
        src_dir / "Launchers" / "MPC MCU Bridge" / "launch.sh",
        "Launchers/MPC MCU Bridge/launch.sh",
        0o755,
        True,
    ),
    (
        pkg_dir / "mpc-mcu-bridge-aarch64",
        "Launchers/MPC MCU Bridge/bin/mpc-mcu-bridge-aarch64",
        0o755,
        False,
    ),
    (
        pkg_dir / "mpc-mcu-bridge-armhf",
        "Launchers/MPC MCU Bridge/bin/mpc-mcu-bridge-armhf",
        0o755,
        False,
    ),
    (
        src_dir / "mpcMcuBridge.ini",
        "Launchers/MPC MCU Bridge/Devices/MPC MCU Bridge/mpcMcuBridge.ini",
        0o644,
        True,
    ),
    (
        src_dir / "mpcMcuBridge.lua",
        "Launchers/MPC MCU Bridge/Devices/MPC MCU Bridge/mpcMcuBridge.lua",
        0o644,
        True,
    ),
    (
        src_dir / "Launchers" / "MPC MCU Stop" / "launcher.json",
        "Launchers/MPC MCU Stop/launcher.json",
        0o644,
        True,
    ),
    (
        src_dir / "Launchers" / "MPC MCU Stop" / "stop.sh",
        "Launchers/MPC MCU Stop/stop.sh",
        0o755,
        True,
    ),
    (
        pkg_dir / "mpc-mcu-bridge-macos",
        "macOS/mpc-mcu-bridge-macos",
        0o755,
        False,
    ),
    (
        src_dir / "install-macos.sh",
        "macOS/install-macos.sh",
        0o755,
        True,
    ),
    (
        src_dir / "mpcMcuBridge.ini",
        "macOS/Devices/MPC MCU Bridge/mpcMcuBridge.ini",
        0o644,
        True,
    ),
    (
        src_dir / "mpcMcuBridge.lua",
        "macOS/Devices/MPC MCU Bridge/mpcMcuBridge.lua",
        0o644,
        True,
    ),
]


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    return sha256_bytes(path.read_bytes())


for src_path, _, _, is_text in manifest_items:
    if not src_path.is_file():
        raise FileNotFoundError(f"Missing required build input: {src_path}")
    if src_path.is_symlink():
        raise AssertionError(f"Symlink forbidden in package input: {src_path}")
    if is_text:
        raw = src_path.read_bytes()
        if b"\r" in raw:
            raise AssertionError(f"CRLF forbidden in text input: {src_path}")
        raw.decode("ascii")

# Collect explicit directory entries so unzip restores clean 0755 folders everywhere
dir_set = {bundle_name}
for _, rel_arc, _, _ in manifest_items:
    parts = Path(f"{bundle_name}/{rel_arc}").parts[:-1]
    for i in range(1, len(parts) + 1):
        dir_set.add("/".join(parts[:i]))

tmp_zip = out_dir / f".{bundle_name}.zip.tmp"
with zipfile.ZipFile(tmp_zip, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
    for d in sorted(dir_set):
        zdir = zipfile.ZipInfo(f"{d}/", date_time=FIXED_ZIP_DT)
        zdir.create_system = 3  # UNIX
        zdir.external_attr = (stat.S_IFDIR | 0o755) << 16
        zf.writestr(zdir, b"", compress_type=zipfile.ZIP_STORED)

    for src_path, rel_arc, mode, _ in manifest_items:
        arcname = f"{bundle_name}/{rel_arc}"
        zinfo = zipfile.ZipInfo(arcname, date_time=FIXED_ZIP_DT)
        zinfo.create_system = 3  # UNIX
        zinfo.compress_type = zipfile.ZIP_DEFLATED
        zinfo.external_attr = (stat.S_IFREG | mode) << 16
        zf.writestr(zinfo, src_path.read_bytes(), compress_type=zipfile.ZIP_DEFLATED, compresslevel=9)

tmp_zip.replace(zip_path)

zip_digest = sha256_file(zip_path)
sums_path.write_text(f"{zip_digest}  {zip_path.name}\n", encoding="ascii")

# Verify SHA256SUMS using shasum -a 256 -c (or sha256sum -c fallback)
if shutil.which("shasum"):
    shasum_cmd = ["shasum", "-a", "256", "-c", sums_path.name]
else:
    shasum_cmd = ["sha256sum", "-c", sums_path.name]
res_sum = subprocess.run(shasum_cmd, cwd=str(out_dir), capture_output=True, text=True)
if res_sum.returncode != 0:
    raise AssertionError(f"checksum verification failed: {res_sum.stdout} {res_sum.stderr}")

# Extract into an isolated scratch temp dir via real unzip and verify extracted artifacts
with tempfile.TemporaryDirectory(prefix="mpc-mcu-release-verify-") as tmp_str:
    tmp = Path(tmp_str).resolve()
    res_unzip = subprocess.run(
        ["unzip", "-q", str(zip_path), "-d", str(tmp)],
        capture_output=True,
        text=True,
    )
    if res_unzip.returncode != 0:
        raise AssertionError(f"unzip failed: {res_unzip.stdout} {res_unzip.stderr}")

    extracted_root = tmp / bundle_name
    if not extracted_root.is_dir():
        raise AssertionError(f"Extracted bundle directory missing: {extracted_root}")

    for p in extracted_root.rglob("*"):
        if p.is_symlink():
            raise AssertionError(f"Symlink found in extracted archive: {p}")
        if p.name in (".DS_Store", "__MACOSX"):
            raise AssertionError(f"Unwanted OS metadata in archive: {p}")

    for src_path, rel_arc, mode, is_text in manifest_items:
        ext_file = extracted_root / rel_arc
        if not ext_file.is_file():
            raise AssertionError(f"Missing extracted file: {ext_file}")
        if ext_file.read_bytes() != src_path.read_bytes():
            raise AssertionError(f"Byte mismatch in extracted file: {ext_file}")
        actual_exec = bool(ext_file.stat().st_mode & stat.S_IXUSR)
        expect_exec = bool(mode & stat.S_IXUSR)
        if actual_exec != expect_exec:
            raise AssertionError(f"Executable permission mismatch on {ext_file}: mode={oct(ext_file.stat().st_mode)}")
        if is_text and rel_arc.endswith(".sh"):
            res_sh = subprocess.run(["/bin/sh", "-n", str(ext_file)], capture_output=True, text=True)
            if res_sh.returncode != 0:
                raise AssertionError(f"sh -n failed on extracted {ext_file}: {res_sh.stderr}")

    # Test extracted macOS universal binary & installer
    ext_mac_bin = extracted_root / "macOS" / "mpc-mcu-bridge-macos"
    ext_mac_inst = extracted_root / "macOS" / "install-macos.sh"
    if sys.platform == "darwin":
        lipo_res = subprocess.run(["lipo", "-info", str(ext_mac_bin)], capture_output=True, text=True)
        if lipo_res.returncode != 0 or "arm64" not in lipo_res.stdout or "x86_64" not in lipo_res.stdout:
            raise AssertionError(f"Extracted macOS binary failed lipo check: {lipo_res.stdout}")
        st_res = subprocess.run([str(ext_mac_bin), "--self-test"], capture_output=True, text=True, timeout=10)
        if st_res.returncode != 0:
            raise AssertionError(f"Extracted mpc-mcu-bridge-macos --self-test failed: {st_res.stderr}")

    prefix_dir = tmp / "sandbox_mpc3"
    inst_res = subprocess.run(
        ["/bin/sh", str(ext_mac_inst), "--prefix", str(prefix_dir)],
        capture_output=True,
        text=True,
    )
    if inst_res.returncode != 0:
        raise AssertionError(f"Extracted install-macos.sh failed: {inst_res.stderr}")
    if not (prefix_dir / "Devices" / "MPC MCU Bridge" / "mpcMcuBridge.lua").is_file():
        raise AssertionError("Extracted install-macos.sh did not copy mpcMcuBridge.lua")
    uninst_res = subprocess.run(
        ["/bin/sh", str(ext_mac_inst), "--prefix", str(prefix_dir), "--uninstall"],
        capture_output=True,
        text=True,
    )
    if uninst_res.returncode != 0:
        raise AssertionError(f"Extracted install-macos.sh --uninstall failed: {uninst_res.stderr}")

    # Verify extracted ARM static binaries via Docker readelf -d + --self-test
    ext_armhf = "Launchers/MPC MCU Bridge/bin/mpc-mcu-bridge-armhf"
    ext_aarch64 = "Launchers/MPC MCU Bridge/bin/mpc-mcu-bridge-aarch64"

    res_armhf = subprocess.run(
        [
            "docker",
            "run",
            "--rm",
            "--network",
            "none",
            "-v",
            f"{extracted_root}:/bundle:ro",
            armhf_image,
            "arm-linux-gnueabihf-readelf",
            "-d",
            f"/bundle/{ext_armhf}",
        ],
        capture_output=True,
        text=True,
    )
    if res_armhf.returncode != 0 or "no dynamic section" not in res_armhf.stdout or "NEEDED" in res_armhf.stdout:
        raise AssertionError(f"Extracted armhf readelf check failed: {res_armhf.stdout} {res_armhf.stderr}")

    res_aarch64 = subprocess.run(
        [
            "docker",
            "run",
            "--rm",
            "--network",
            "none",
            "-v",
            f"{extracted_root}:/bundle:ro",
            aarch64_image,
            "sh",
            "-eu",
            "-c",
            f"out=$(aarch64-linux-gnu-readelf -d '/bundle/{ext_aarch64}') && "
            "printf '%s\\n' \"$out\" | grep -Fq 'no dynamic section' && "
            "! printf '%s\\n' \"$out\" | grep -Fq 'NEEDED' && "
            "if [ \"$(uname -m)\" = 'aarch64' ]; then "
            f"'/bundle/{ext_aarch64}' --self-test; "
            "else "
            f"qemu-aarch64-static '/bundle/{ext_aarch64}' --self-test; "
            "fi && "
            f"qemu-arm-static '/bundle/{ext_armhf}' --self-test",
        ],
        capture_output=True,
        text=True,
    )
    if res_aarch64.returncode != 0:
        raise AssertionError(f"Extracted ARM container check failed: {res_aarch64.stdout} {res_aarch64.stderr}")

print(f"Created and verified release archive: {zip_path} ({zip_path.stat().st_size} bytes)")
print(f"SHA256SUMS ({sums_path}):")
print(f"  {zip_digest}  {zip_path.name}")
print("Payload component SHA-256 digests:")
for src_path, rel_arc, mode, _ in manifest_items:
    print(f"  {sha256_file(src_path)}  {bundle_name}/{rel_arc} ({oct(mode)})")
PY
