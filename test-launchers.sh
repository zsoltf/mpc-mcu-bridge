#!/bin/sh
# Automated validator and functional test suite for Standalone Launchers and install-macos.sh.
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname "$0")" && pwd)

exec python3 - "$SCRIPT_DIR" <<'PY'
import json
import os
import shutil
import signal
import stat
import subprocess
import sys
import tempfile
import time
from pathlib import Path

root = Path(sys.argv[1]).resolve()
launchers_dir = root / "Launchers"
bridge_launcher_dir = launchers_dir / "MPC MCU Bridge"
stop_launcher_dir = launchers_dir / "MPC MCU Stop"
install_macos_sh = root / "install-macos.sh"
src_ini = root / "mpcMcuBridge.ini"
src_lua = root / "mpcMcuBridge.lua"

assertions = 0


def check(cond: bool, msg: str) -> None:
    global assertions
    if not cond:
        raise AssertionError(msg)
    assertions += 1


def pid_alive(pid: int) -> bool:
    try:
        os.kill(pid, 0)
        return True
    except OSError:
        return False


def wait_pid_dead(pid: int, timeout: float = 3.0) -> bool:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if not pid_alive(pid):
            return True
        time.sleep(0.05)
    return not pid_alive(pid)


# 1. Static validation against Akai MPC 3.11 Launcher specification
expected_launchers = [
    (bridge_launcher_dir, "MCU Bridge", "launch.sh"),
    (stop_launcher_dir, "MCU Stop", "stop.sh"),
]

for ldir, expected_name, expected_file in expected_launchers:
    check(ldir.is_dir(), f"Missing launcher directory: {ldir}")
    for entry in ldir.rglob("*"):
        check(not entry.is_symlink(), f"Symlinks forbidden in launcher bundle: {entry}")

    manifest_path = ldir / "launcher.json"
    check(manifest_path.is_file(), f"Missing launcher.json in {ldir}")
    raw_manifest = manifest_path.read_bytes()
    check(b"\r" not in raw_manifest, f"CRLF forbidden in {manifest_path}")
    try:
        raw_manifest.decode("ascii")
        check(True, "ASCII manifest")
    except UnicodeDecodeError as exc:
        raise AssertionError(f"Non-ASCII bytes in {manifest_path}: {exc}")

    manifest = json.loads(raw_manifest.decode("utf-8"))
    check(isinstance(manifest, dict), f"launcher.json must be JSON object: {manifest_path}")
    check(manifest.get("name") == expected_name, f"Unexpected name in {manifest_path}: {manifest}")
    rel_file = manifest.get("file")
    check(rel_file == expected_file, f"Unexpected file in {manifest_path}: {manifest}")
    check(
        isinstance(rel_file, str)
        and rel_file.endswith(".sh")
        and not rel_file.startswith("/")
        and ".." not in Path(rel_file).parts,
        f"Unsafe relative script path in {manifest_path}: {rel_file}",
    )

    script_path = ldir / rel_file
    check(script_path.is_file(), f"Missing entry script: {script_path}")
    raw_script = script_path.read_bytes()
    check(b"\r" not in raw_script, f"CRLF forbidden in {script_path}")
    check(raw_script.startswith(b"#!/bin/sh\n"), f"Entry script must start with #!/bin/sh: {script_path}")
    try:
        raw_script.decode("ascii")
        check(True, "ASCII script")
    except UnicodeDecodeError as exc:
        raise AssertionError(f"Non-ASCII bytes in {script_path}: {exc}")

    syntax = subprocess.run(["/bin/sh", "-n", str(script_path)], capture_output=True, text=True)
    check(syntax.returncode == 0, f"sh -n failed on {script_path}: {syntax.stderr}")

# Check install-macos.sh syntax & LF/ASCII
check(install_macos_sh.is_file(), f"Missing {install_macos_sh}")
raw_install = install_macos_sh.read_bytes()
check(b"\r" not in raw_install, "CRLF forbidden in install-macos.sh")
raw_install.decode("ascii")
syntax_install = subprocess.run(["/bin/sh", "-n", str(install_macos_sh)], capture_output=True, text=True)
check(syntax_install.returncode == 0, f"sh -n failed on install-macos.sh: {syntax_install.stderr}")

# 2. Functional tests in isolated TemporaryDirectory sandbox
spawned_pids = set()
ro_dirs = []

with tempfile.TemporaryDirectory(prefix="mpc-mcu-launcher-test-") as tmp_str:
    try:
        tmp = Path(tmp_str)
        stage_tmp = tmp / "tmp_stage"
        usb_root = tmp / "usb_drive" / "Launchers"
        sim_bridge_dir = usb_root / "MPC MCU Bridge"
        sim_stop_dir = usb_root / "MPC MCU Stop"
        shutil.copytree(bridge_launcher_dir, sim_bridge_dir)
        shutil.copytree(stop_launcher_dir, sim_stop_dir)

        # Populate staged launcher bundle layout (bin/ + Devices/MPC MCU Bridge/)
        (sim_bridge_dir / "bin").mkdir(parents=True, exist_ok=True)
        dummy_bin = sim_bridge_dir / "bin" / "mpc-mcu-bridge-test"
        args_record = tmp / "bridge_last_args.txt"
        dummy_bin.write_text(
            "#!/bin/sh\n"
            f"printf '%s\\n' \"$*\" > \"{args_record}\"\n"
            "pf=''\n"
            "prev_pf=0\n"
            "for a in \"$@\"; do\n"
            "    if [ \"$prev_pf\" -eq 1 ]; then pf=\"$a\"; prev_pf=0; continue; fi\n"
            "    case \"$a\" in\n"
            "        --pid-file) prev_pf=1 ;;\n"
            "        --pid-file=*) pf=\"${a#--pid-file=}\" ;;\n"
            "    esac\n"
            "done\n"
            "if [ -n \"$pf\" ]; then\n"
            "    printf '%s\\n' \"$$\" > \"${pf}.tmp\" && mv -f \"${pf}.tmp\" \"$pf\"\n"
            "fi\n"
            "sl_pid=''\n"
            "cleanup_dummy() {\n"
            "    [ -n \"$sl_pid\" ] && kill \"$sl_pid\" 2>/dev/null || true\n"
            "    if [ -n \"$pf\" ] && [ -f \"$pf\" ]; then\n"
            "        cur=$(cat \"$pf\" 2>/dev/null | tr -d ' \\t\\r\\n')\n"
            "        [ \"$cur\" = \"$$\" ] && rm -f \"$pf\" 2>/dev/null || true\n"
            "    fi\n"
            "    exit 0\n"
            "}\n"
            "trap cleanup_dummy TERM INT\n"
            "while :; do sleep 30 & sl_pid=$!; wait \"$sl_pid\" || exit 0; done\n",
            encoding="ascii",
        )
        dummy_bin.chmod(0o755)

        bundle_dev_dir = sim_bridge_dir / "Devices" / "MPC MCU Bridge"
        bundle_dev_dir.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src_ini, bundle_dev_dir / "mpcMcuBridge.ini")
        shutil.copy2(src_lua, bundle_dev_dir / "mpcMcuBridge.lua")

        # Simulated internal storage mount with space in mountpoint (\040 in /proc/mounts)
        internal_mount = tmp / "mnt" / "User Drive"
        mpc_docs = internal_mount / "MPC Documents"
        mpc_docs.mkdir(parents=True, exist_ok=True)
        mounts_file = tmp / "proc_mounts"
        escaped_mp = str(internal_mount).replace(" ", "\\040")
        mounts_file.write_text(
            f"/dev/mmcblk0p2 {escaped_mp} exfat rw,relatime 0 0\n",
            encoding="ascii",
        )

        base_env = os.environ.copy()
        base_env.update(
            {
                "MPC_MCU_ARCH": "test",
                "MPC_MCU_NO_SYSTEMD": "1",
                "MPC_MCU_TMPDIR": str(stage_tmp),
                "MPC_MCU_MOUNTS": str(mounts_file),
            }
        )

        def run_launcher(script: Path, srcdir: Path, extra_env=None) -> subprocess.CompletedProcess:
            env = base_env.copy()
            env["AZ0X_SCRIPT_SRCDIR"] = str(srcdir)
            if extra_env:
                env.update(extra_env)
            return subprocess.run(
                ["/bin/sh", str(script)],
                cwd=str(srcdir),
                env=env,
                capture_output=True,
                text=True,
                timeout=10,
            )

        # Test A: Clean first-time launch & automatic MPC Documents script install
        res1 = run_launcher(sim_bridge_dir / "launch.sh", sim_bridge_dir)
        check(res1.returncode == 0, f"First launch.sh failed: {res1.stdout} {res1.stderr}")

        pid_file = stage_tmp / "bridge.pid"
        staged_exe = stage_tmp / "mpc-mcu-bridge"
        check(staged_exe.is_file(), "Staged executable missing in MPC_MCU_TMPDIR")
        check(bool(staged_exe.stat().st_mode & stat.S_IXUSR), "Staged executable not chmod +x")
        check(pid_file.is_file(), "bridge.pid not created")
        pid1 = int(pid_file.read_text(encoding="ascii").strip())
        spawned_pids.add(pid1)
        check(pid_alive(pid1), f"Daemon pid1={pid1} is not alive")

        installed_ini = mpc_docs / "Devices" / "MPC MCU Bridge" / "mpcMcuBridge.ini"
        installed_lua = mpc_docs / "Devices" / "MPC MCU Bridge" / "mpcMcuBridge.lua"
        check(installed_ini.is_file(), "mpcMcuBridge.ini not installed into discovered MPC Documents")
        check(installed_lua.is_file(), "mpcMcuBridge.lua not installed into discovered MPC Documents")
        check(installed_ini.read_bytes() == src_ini.read_bytes(), "Installed ini bytes mismatch")
        check(installed_lua.read_bytes() == src_lua.read_bytes(), "Installed lua bytes mismatch")

        usb_log = sim_bridge_dir / "mpc-mcu-bridge.log"
        check(usb_log.is_file(), "mpc-mcu-bridge.log not created in writable SRCDIR")
        log_text1 = usb_log.read_text(encoding="ascii")
        check("SCRIPT_INSTALL status=updated" in log_text1, f"Missing updated status in log: {log_text1}")
        check("Unverified Controller Scripts" in log_text1, f"Missing reload notice in log: {log_text1}")
        check(f"LAUNCH_OK pid={pid1}" in log_text1, f"Missing LAUNCH_OK in log: {log_text1}")

        # Test B: Idempotent restart + config.ini propagation
        args_record.unlink(missing_ok=True)
        (sim_bridge_dir / "config.ini").write_text("profile=xtouch-mini\n", encoding="ascii")
        res2 = run_launcher(sim_bridge_dir / "launch.sh", sim_bridge_dir)
        check(res2.returncode == 0, f"Second launch.sh failed: {res2.stderr}")
        check(wait_pid_dead(pid1), f"Prior pid1={pid1} was not stopped on restart")
        pid2 = int(pid_file.read_text(encoding="ascii").strip())
        spawned_pids.add(pid2)
        check(pid2 != pid1 and pid_alive(pid2), f"New pid2={pid2} not alive after restart")

        deadline_args = time.monotonic() + 2.0
        while not args_record.is_file() and time.monotonic() < deadline_args:
            time.sleep(0.05)
        check(args_record.is_file(), f"Daemon did not write {args_record}; script={dummy_bin.read_text()}")

        log_text2 = usb_log.read_text(encoding="ascii")
        check(f"STOP_PRIOR pid={pid1}" in log_text2, "Missing STOP_PRIOR on idempotent restart")
        check("SCRIPT_INSTALL status=current" in log_text2, "Expected status=current when scripts match")
        recorded_args = args_record.read_text(encoding="ascii")
        check("--config" in recorded_args, f"Expected --config in daemon args, got: {recorded_args}")

        # Test C: 64 KiB (65536-byte) log cap & .1 rotation
        filler = ("X" * 99 + "\n") * 654  # 65,400 bytes
        usb_log.write_text(filler, encoding="ascii")
        check(usb_log.stat().st_size == 65400, "Pre-rotation size mismatch")
        res3 = run_launcher(sim_bridge_dir / "launch.sh", sim_bridge_dir)
        check(res3.returncode == 0, f"Third launch.sh failed: {res3.stderr}")
        check(wait_pid_dead(pid2), f"Prior pid2={pid2} not stopped")
        pid3 = int(pid_file.read_text(encoding="ascii").strip())
        spawned_pids.add(pid3)
        check(pid_alive(pid3), f"pid3={pid3} not alive")

        rotated_log = sim_bridge_dir / "mpc-mcu-bridge.log.1"
        check(rotated_log.is_file(), "Expected mpc-mcu-bridge.log.1 after crossing 64 KiB")
        check(rotated_log.stat().st_size <= 65536, "Rotated .1 log exceeded 64 KiB")
        check(usb_log.stat().st_size <= 65536, "Active log exceeded 64 KiB")
        check(usb_log.stat().st_size < 4096, "Active log was not rotated cleanly")

        # Test D: Read-only USB launcher directory fallback to MPC_MCU_TMPDIR/mpc-mcu-bridge.log
        ro_bridge_dir = tmp / "ro_usb" / "MPC MCU Bridge"
        shutil.copytree(sim_bridge_dir, ro_bridge_dir)
        (ro_bridge_dir / "mpc-mcu-bridge.log").unlink(missing_ok=True)
        (ro_bridge_dir / "mpc-mcu-bridge.log.1").unlink(missing_ok=True)
        ro_bridge_dir.chmod(0o555)
        ro_dirs.append(ro_bridge_dir)

        res4 = run_launcher(ro_bridge_dir / "launch.sh", ro_bridge_dir)
        check(res4.returncode == 0, f"Read-only SRCDIR launch.sh failed: {res4.stderr}")
        check(wait_pid_dead(pid3), f"Prior pid3={pid3} not stopped")
        pid4 = int(pid_file.read_text(encoding="ascii").strip())
        spawned_pids.add(pid4)
        check(pid_alive(pid4), f"pid4={pid4} not alive")
        check(not (ro_bridge_dir / "mpc-mcu-bridge.log").exists(), "Log should not exist in read-only dir")
        fallback_log = stage_tmp / "mpc-mcu-bridge.log"
        check(fallback_log.is_file(), "Fallback log not created in MPC_MCU_TMPDIR")
        check(f"LAUNCH_OK pid={pid4}" in fallback_log.read_text(encoding="ascii"), "Fallback log missing LAUNCH_OK")

        # Test E: stop.sh refuses to kill an unrelated non-bridge process, then cleanly stops real bridge
        unrelated = subprocess.Popen(["/bin/sleep", "30"])
        spawned_pids.add(unrelated.pid)
        pid_file.write_text(f"{unrelated.pid}\n", encoding="ascii")
        res_unrel = run_launcher(sim_stop_dir / "stop.sh", sim_stop_dir)
        check(res_unrel.returncode == 0, "stop.sh returned non-zero on stale/unrelated PID")
        check(unrelated.poll() is None, "stop.sh killed an unrelated non-bridge PID!")
        check(not pid_file.exists(), "stop.sh did not clean up stale bridge.pid")
        unrelated.terminate()
        unrelated.wait(timeout=3)

        # Restore pid4 into bridge.pid and verify stop.sh stops the real bridge daemon
        # Also populate a Linux-style /proc/<pid>/cmdline (with /proc/1 directory present)
        # so the BusyBox /proc branch of is_bridge_pid() is exercised without falling back to ps.
        fake_proc = tmp / "fake_proc"
        (fake_proc / "1").mkdir(parents=True, exist_ok=True)
        (fake_proc / str(pid4)).mkdir(parents=True, exist_ok=True)
        (fake_proc / str(pid4) / "cmdline").write_bytes(
            b"/tmp/mpc-mcu-bridge/mpc-mcu-bridge\x00--log\x00/tmp/mpc-mcu-bridge/mpc-mcu-bridge.log\x00"
        )
        pid_file.write_text(f"{pid4}\n", encoding="ascii")
        res_stop = run_launcher(sim_stop_dir / "stop.sh", sim_stop_dir, {"MPC_MCU_PROC": str(fake_proc)})
        check(res_stop.returncode == 0, f"stop.sh failed: {res_stop.stderr}")
        check(wait_pid_dead(pid4), f"stop.sh did not terminate bridge pid4={pid4}")
        check(not pid_file.exists(), "bridge.pid still exists after stop.sh")
        check(f"STOP_OK pid={pid4}" in usb_log.read_text(encoding="ascii"), "Missing STOP_OK in log")

        # Calling stop.sh again when already stopped is a clean exit 0 no-op
        res_stop2 = run_launcher(sim_stop_dir / "stop.sh", sim_stop_dir)
        check(res_stop2.returncode == 0, "Idempotent second stop.sh failed")
        check("STOP_NOOP reason=no_pid_file" in usb_log.read_text(encoding="ascii"), "Missing STOP_NOOP")

        # Test E2: systemd-run ($$ -> $ unescaping fidelity) + missing-bridge.pid /proc recovery
        mock_systemd_run = tmp / "mock-systemd-run"
        mock_systemd_run.write_text(
            "#!/usr/bin/env python3\n"
            "import subprocess, sys\n"
            "args = sys.argv[1:]\n"
            "workdir = None\n"
            "while args and args[0].startswith('-'):\n"
            "    opt = args.pop(0)\n"
            "    if opt.startswith('--property=WorkingDirectory='):\n"
            "        workdir = opt.split('=', 2)[2]\n"
            "    elif opt in ('--property', '-p') and args:\n"
            "        val = args.pop(0)\n"
            "        if val.startswith('WorkingDirectory='):\n"
            "            workdir = val.split('=', 1)[1]\n"
            "# Emulate systemd ExecStart= unescaping: $$ -> literal $\n"
            "cmd = [a.replace('$$', '$') for a in args]\n"
            "subprocess.Popen(\n"
            "    cmd,\n"
            "    cwd=workdir,\n"
            "    stdin=subprocess.DEVNULL,\n"
            "    stdout=subprocess.DEVNULL,\n"
            "    stderr=subprocess.DEVNULL,\n"
            "    start_new_session=True,\n"
            ")\n"
            "sys.exit(0)\n",
            encoding="ascii",
        )
        mock_systemd_run.chmod(0o755)

        res_sd = run_launcher(
            sim_bridge_dir / "launch.sh",
            sim_bridge_dir,
            {"MPC_MCU_NO_SYSTEMD": "0", "MPC_MCU_SYSTEMD_RUN": str(mock_systemd_run)},
        )
        check(res_sd.returncode == 0, f"systemd-run launch.sh failed: {res_sd.stdout} {res_sd.stderr}\nlog={usb_log.read_text(encoding='ascii')}")
        check(pid_file.is_file(), "bridge.pid missing after systemd-run launch")
        raw_sd_pid = pid_file.read_text(encoding="ascii").strip()
        check(raw_sd_pid.isdigit(), f"systemd-run bridge.pid was not numeric: {raw_sd_pid!r}")
        pid5 = int(raw_sd_pid)
        spawned_pids.add(pid5)
        check(pid_alive(pid5), f"systemd-run daemon pid5={pid5} not alive")
        check(f"LAUNCH_OK pid={pid5}" in usb_log.read_text(encoding="ascii"), "Missing LAUNCH_OK for systemd-run pid5")

        # Delete bridge.pid to test orphan recovery via /proc/[0-9]*/cmdline without touching unrelated sleep!
        pid_file.unlink()
        unrelated2 = subprocess.Popen(["/bin/sleep", "30"])
        spawned_pids.add(unrelated2.pid)
        fake_proc2 = tmp / "fake_proc2"
        (fake_proc2 / "1").mkdir(parents=True, exist_ok=True)
        (fake_proc2 / str(pid5)).mkdir(parents=True, exist_ok=True)
        (fake_proc2 / str(pid5) / "cmdline").write_bytes(
            f"{staged_exe}\x00--pid-file\x00{pid_file}\x00--log\x00{usb_log}\x00".encode("ascii")
        )
        (fake_proc2 / str(unrelated2.pid)).mkdir(parents=True, exist_ok=True)
        (fake_proc2 / str(unrelated2.pid) / "cmdline").write_bytes(b"/bin/sleep\x0030\x00")

        res_orphan_stop = run_launcher(
            sim_stop_dir / "stop.sh",
            sim_stop_dir,
            {"MPC_MCU_PROC": str(fake_proc2)},
        )
        check(res_orphan_stop.returncode == 0, f"Orphan recovery stop.sh failed: {res_orphan_stop.stderr}")
        check(wait_pid_dead(pid5), f"stop.sh did not recover & terminate orphan bridge pid5={pid5}")
        check(unrelated2.poll() is None, "Orphan recovery stop.sh touched unrelated /bin/sleep process!")
        check(f"STOP_OK pid={pid5}" in usb_log.read_text(encoding="ascii"), "Missing STOP_OK for recovered orphan pid5")
        unrelated2.terminate()
        unrelated2.wait(timeout=3)

        # Test E3: sh -c '... /tmp/mpc-mcu-bridge/mpc-mcu-bridge' must NEVER be killed by stop.sh or launch.sh!
        sh_c_cmd = f"sleep 30; : # {staged_exe} /tmp/mpc-mcu-bridge/mpc-mcu-bridge"
        sh_c_proc = subprocess.Popen(["/bin/sh", "-c", sh_c_cmd])
        spawned_pids.add(sh_c_proc.pid)

        fake_proc3_linux = tmp / "fake_proc3_linux"
        (fake_proc3_linux / "1").mkdir(parents=True, exist_ok=True)
        (fake_proc3_linux / str(sh_c_proc.pid)).mkdir(parents=True, exist_ok=True)
        (fake_proc3_linux / str(sh_c_proc.pid) / "cmdline").write_bytes(
            f"sh\x00-c\x00{sh_c_cmd}\x00".encode("ascii")
        )

        # 1) stop.sh with Linux /proc/<pid>/cmdline ("sh\0-c\0...") + stale bridge.pid pointing to sh -c
        pid_file.write_text(f"{sh_c_proc.pid}\n", encoding="ascii")
        res_shc_stop1 = run_launcher(
            sim_stop_dir / "stop.sh",
            sim_stop_dir,
            {"MPC_MCU_PROC": str(fake_proc3_linux)},
        )
        check(res_shc_stop1.returncode == 0, "stop.sh failed during sh -c /proc check")
        check(sh_c_proc.poll() is None, "stop.sh (/proc) falsely killed sh -c process mentioning mpc-mcu-bridge!")

        # 2) stop.sh using non-/proc ps fallback when bridge.pid points to sh -c
        pid_file.write_text(f"{sh_c_proc.pid}\n", encoding="ascii")
        res_shc_stop2 = run_launcher(sim_stop_dir / "stop.sh", sim_stop_dir)
        check(res_shc_stop2.returncode == 0, "stop.sh failed during sh -c ps check")
        check(sh_c_proc.poll() is None, "stop.sh (ps) falsely killed sh -c process mentioning mpc-mcu-bridge!")

        # 3) launch.sh with both stale bridge.pid AND /proc/<pid>/cmdline entry for sh -c
        fake_proc3_hybrid = tmp / "fake_proc3_hybrid"
        (fake_proc3_hybrid / str(sh_c_proc.pid)).mkdir(parents=True, exist_ok=True)
        (fake_proc3_hybrid / str(sh_c_proc.pid) / "cmdline").write_bytes(
            f"sh\x00-c\x00{sh_c_cmd}\x00".encode("ascii")
        )
        pid_file.write_text(f"{sh_c_proc.pid}\n", encoding="ascii")
        res_shc_launch = run_launcher(
            sim_bridge_dir / "launch.sh",
            sim_bridge_dir,
            {"MPC_MCU_PROC": str(fake_proc3_hybrid)},
        )
        check(res_shc_launch.returncode == 0, f"launch.sh failed during sh -c check: {res_shc_launch.stderr}")
        check(sh_c_proc.poll() is None, "launch.sh falsely killed sh -c process mentioning mpc-mcu-bridge!")
        pid6 = int(pid_file.read_text(encoding="ascii").strip())
        spawned_pids.add(pid6)
        check(pid6 != sh_c_proc.pid and pid_alive(pid6), f"New bridge pid6={pid6} not alive")

        # Cleanly stop pid6 and sh_c_proc
        res_stop_pid6 = run_launcher(sim_stop_dir / "stop.sh", sim_stop_dir)
        check(res_stop_pid6.returncode == 0 and wait_pid_dead(pid6), "Failed to stop pid6")
        check(sh_c_proc.poll() is None, "Final stop.sh killed sh_c_proc!")
        sh_c_proc.terminate()
        sh_c_proc.wait(timeout=3)

        # Test F: install-macos.sh --prefix <sandbox> install and --uninstall
        mac_prefix = tmp / "macos_app_support"
        res_inst = subprocess.run(
            ["/bin/sh", str(install_macos_sh), "--prefix", str(mac_prefix)],
            capture_output=True,
            text=True,
            timeout=5,
        )
        check(res_inst.returncode == 0, f"install-macos.sh failed: {res_inst.stderr}")
        mac_ini = mac_prefix / "Devices" / "MPC MCU Bridge" / "mpcMcuBridge.ini"
        mac_lua = mac_prefix / "Devices" / "MPC MCU Bridge" / "mpcMcuBridge.lua"
        check(mac_ini.is_file() and mac_ini.read_bytes() == src_ini.read_bytes(), "macOS install ini mismatch")
        check(mac_lua.is_file() and mac_lua.read_bytes() == src_lua.read_bytes(), "macOS install lua mismatch")
        check("Preferences > MIDI / Sync" in res_inst.stdout, "install-macos.sh missing instructions")

        res_uninst = subprocess.run(
            ["/bin/sh", str(install_macos_sh), "--prefix", str(mac_prefix), "--uninstall"],
            capture_output=True,
            text=True,
            timeout=5,
        )
        check(res_uninst.returncode == 0, f"install-macos.sh --uninstall failed: {res_uninst.stderr}")
        check(not mac_ini.exists() and not mac_lua.exists(), "install-macos.sh --uninstall left files behind")

    finally:
        for d in ro_dirs:
            try:
                d.chmod(0o755)
            except OSError:
                pass
        for pid in spawned_pids:
            if pid_alive(pid):
                try:
                    os.kill(pid, signal.SIGKILL)
                except OSError:
                    pass

print(f"test-launchers: PASS ({assertions} assertions)")
PY