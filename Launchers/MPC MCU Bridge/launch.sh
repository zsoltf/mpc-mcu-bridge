#!/bin/sh
# Standalone MPC 3.11 Launcher entry point for MPC MCU Bridge (Gen1 armhf & Gen2 aarch64).
# Portable POSIX sh (BusyBox ash compatible), LF line endings, no bashisms, no symlinks.
set -u

SRCDIR="${AZ0X_SCRIPT_SRCDIR:-$(pwd)}"
STAGE_DIR="${MPC_MCU_TMPDIR:-/tmp/mpc-mcu-bridge}"
STAGE_BIN="$STAGE_DIR/mpc-mcu-bridge"
MOUNTS_FILE="${MPC_MCU_MOUNTS:-/proc/mounts}"
PROC_DIR="${MPC_MCU_PROC:-/proc}"
SYSTEMD_RUN_BIN="${MPC_MCU_SYSTEMD_RUN:-/usr/bin/systemd-run}"
LOG_MAX=65536

mkdir -p "$STAGE_DIR" 2>/dev/null || exit 1
chmod 0755 "$STAGE_DIR" 2>/dev/null || true

LOG_FILE="$SRCDIR/mpc-mcu-bridge.log"
if ! ( : >> "$LOG_FILE" ) 2>/dev/null; then
    LOG_FILE="$STAGE_DIR/mpc-mcu-bridge.log"
    ( : >> "$LOG_FILE" ) 2>/dev/null || LOG_FILE="/dev/null"
fi

append_log() {
    al_msg="$1"
    if [ "$LOG_FILE" = "/dev/null" ]; then
        return 0
    fi
    al_ts=$(date -u '+%Y-%m-%dT%H:%M:%SZ' 2>/dev/null || date 2>/dev/null || echo "0000-00-00T00:00:00Z")
    al_line="$al_ts $al_msg"
    if [ -f "$LOG_FILE" ]; then
        al_sz=$(wc -c < "$LOG_FILE" 2>/dev/null | tr -d ' \t\r\n')
        case "$al_sz" in
            ''|*[!0-9]*) al_sz=0 ;;
        esac
        al_add=$(printf '%s\n' "$al_line" | wc -c | tr -d ' \t\r\n')
        case "$al_add" in
            ''|*[!0-9]*) al_add=128 ;;
        esac
        if [ $((al_sz + al_add)) -gt "$LOG_MAX" ]; then
            mv -f "$LOG_FILE" "${LOG_FILE}.1" 2>/dev/null || : > "$LOG_FILE"
        fi
    fi
    printf '%s\n' "$al_line" >> "$LOG_FILE" 2>/dev/null || true
}

pause_short() {
    sleep 0.1 2>/dev/null || sleep 1
}

match_bridge_exec_name() {
    case "$1" in
        mpc-mcu-bridge|mpc-mcu-bridge-*) return 0 ;;
    esac
    return 1
}

is_shell_exec_name() {
    case "$1" in
        sh|dash|ash|bash) return 0 ;;
    esac
    return 1
}

# Inspects /proc/<pid>/cmdline NUL-delimited argv[0] and argv[1] only (never -c script text
# or trailing viewer arguments). Returns 0 on match, 1 on non-match, 2 if cmdline unavailable.
match_proc_cmdline() {
    mp_pid="$1"
    mp_exact_stage="$2"
    [ -r "$PROC_DIR/$mp_pid/cmdline" ] || return 2
    mp_arg0=""
    mp_arg1=""
    {
        IFS= read -r mp_arg0 || mp_arg0=""
        IFS= read -r mp_arg1 || mp_arg1=""
    } <<EOF
$(tr '\000' '\n' < "$PROC_DIR/$mp_pid/cmdline" 2>/dev/null)
EOF
    [ -n "$mp_arg0" ] || return 2
    mp_base0="${mp_arg0##*/}"
    if [ "$mp_exact_stage" = "1" ]; then
        if [ "$mp_arg0" = "$STAGE_BIN" ]; then
            return 0
        fi
        if is_shell_exec_name "$mp_base0"; then
            case "$mp_arg1" in
                -*|"") return 1 ;;
            esac
            if [ "$mp_arg1" = "$STAGE_BIN" ]; then
                return 0
            fi
        fi
        return 1
    fi
    if match_bridge_exec_name "$mp_base0"; then
        return 0
    fi
    if is_shell_exec_name "$mp_base0"; then
        case "$mp_arg1" in
            -*|"") return 1 ;;
        esac
        if match_bridge_exec_name "${mp_arg1##*/}"; then
            return 0
        fi
    fi
    return 1
}

is_bridge_pid() {
    ib_pid="$1"
    case "$ib_pid" in
        ''|*[!0-9]*) return 1 ;;
    esac
    if ! kill -0 "$ib_pid" 2>/dev/null; then
        return 1
    fi
    match_proc_cmdline "$ib_pid" 0
    ib_rc=$?
    if [ "$ib_rc" -eq 0 ]; then
        return 0
    fi
    if [ "$ib_rc" -eq 1 ]; then
        return 1
    fi
    if [ -r "$PROC_DIR/$ib_pid/comm" ]; then
        IFS= read -r ib_comm < "$PROC_DIR/$ib_pid/comm" 2>/dev/null || ib_comm=""
        ib_comm=$(printf '%s' "$ib_comm" | tr -d '\r\n')
        if match_bridge_exec_name "$ib_comm"; then
            return 0
        fi
        return 1
    fi
    if [ ! -d "$PROC_DIR/1" ]; then
        ib_pcomm=$(ps -p "$ib_pid" -o comm= 2>/dev/null | tr -d '\r\n')
        ib_pbase0="${ib_pcomm##*/}"
        if match_bridge_exec_name "$ib_pbase0"; then
            return 0
        fi
        if is_shell_exec_name "$ib_pbase0"; then
            ib_pargs=$(ps -p "$ib_pid" -o args= 2>/dev/null | tr -d '\r\n')
            ib_prest="${ib_pargs#* }"
            if [ "$ib_prest" = "$ib_pargs" ]; then
                return 1
            fi
            case "$ib_prest" in
                -*|"") return 1 ;;
                "$STAGE_BIN"|"$STAGE_BIN "*) return 0 ;;
            esac
            ib_parg1="${ib_prest%% *}"
            if match_bridge_exec_name "${ib_parg1##*/}"; then
                return 0
            fi
        fi
    fi
    return 1
}

terminate_bridge_pid() {
    tb_pid="$1"
    tb_tag="$2"
    if [ "$tb_pid" = "$$" ] || ! is_bridge_pid "$tb_pid"; then
        return 1
    fi
    append_log "$tb_tag pid=$tb_pid"
    kill -TERM "$tb_pid" 2>/dev/null || true
    tb_i=0
    while [ "$tb_i" -lt 20 ]; do
        if ! kill -0 "$tb_pid" 2>/dev/null; then
            break
        fi
        pause_short
        tb_i=$((tb_i + 1))
    done
    if kill -0 "$tb_pid" 2>/dev/null; then
        kill -KILL "$tb_pid" 2>/dev/null || true
        pause_short
    fi
    return 0
}

scan_proc_bridge_pids() {
    sp_tag="$1"
    sp_found=0
    for sp_entry in "$PROC_DIR"/[0-9]*; do
        [ -d "$sp_entry" ] || continue
        sp_pid="${sp_entry##*/}"
        case "$sp_pid" in
            ''|*[!0-9]*) continue ;;
        esac
        [ "$sp_pid" = "$$" ] && continue
        if match_proc_cmdline "$sp_pid" 1; then
            if terminate_bridge_pid "$sp_pid" "$sp_tag"; then
                sp_found=$((sp_found + 1))
            fi
        fi
    done
    return 0
}

release_lock_dir() {
    rm -f "$LOCK_DIR/pid" 2>/dev/null || true
    rmdir "$LOCK_DIR" 2>/dev/null || true
}

# Serialize concurrent tile taps via atomic mkdir lock in tmpfs.
LOCK_DIR="$STAGE_DIR/launch.lock"
if ! mkdir "$LOCK_DIR" 2>/dev/null; then
    if [ -f "$LOCK_DIR/pid" ]; then
        lk_pid=$(cat "$LOCK_DIR/pid" 2>/dev/null | tr -d ' \t\r\n')
        case "$lk_pid" in
            ''|*[!0-9]*) release_lock_dir ;;
            *)
                if ! kill -0 "$lk_pid" 2>/dev/null; then
                    release_lock_dir
                fi
                ;;
        esac
    fi
    if ! mkdir "$LOCK_DIR" 2>/dev/null; then
        append_log "LAUNCH_SKIPPED another launch.sh invocation holds $LOCK_DIR"
        exit 0
    fi
fi
printf '%s\n' "$$" > "$LOCK_DIR/pid" 2>/dev/null || true
trap release_lock_dir EXIT INT TERM HUP

UNAME_ALL=$(uname -a 2>/dev/null || echo "unknown")
ARCH="${MPC_MCU_ARCH:-$(uname -m 2>/dev/null || echo unknown)}"
append_log "LAUNCH_BEGIN arch=$ARCH srcdir=\"$SRCDIR\" uname=\"$UNAME_ALL\""

case "$ARCH" in
    aarch64|arm64)
        BIN_REL="mpc-mcu-bridge-aarch64"
        ;;
    armv7*|armv6*|arm*)
        BIN_REL="mpc-mcu-bridge-armhf"
        ;;
    test)
        BIN_REL="mpc-mcu-bridge-test"
        ;;
    *)
        append_log "FATAL unsupported architecture: $ARCH"
        exit 1
        ;;
esac

if [ -f "$SRCDIR/bin/$BIN_REL" ]; then
    SRC_BIN="$SRCDIR/bin/$BIN_REL"
elif [ -f "$SRCDIR/../../package/$BIN_REL" ]; then
    SRC_BIN="$SRCDIR/../../package/$BIN_REL"
else
    append_log "FATAL bridge binary not found for $ARCH ($BIN_REL)"
    exit 1
fi

# Stop any prior verified mpc-mcu-bridge instance (via bridge.pid and /proc scan) before staging replacement.
PID_FILE="$STAGE_DIR/bridge.pid"
if [ -f "$PID_FILE" ]; then
    OLD_PID=$(cat "$PID_FILE" 2>/dev/null | tr -d ' \t\r\n')
    terminate_bridge_pid "$OLD_PID" "STOP_PRIOR" || true
    rm -f "$PID_FILE" 2>/dev/null || true
fi
scan_proc_bridge_pids "STOP_PRIOR"
rm -f "$PID_FILE" 2>/dev/null || true

# Stage executable in tmpfs (/tmp) so noexec FAT32/exFAT drives work cleanly.
if ! cp "$SRC_BIN" "${STAGE_BIN}.new" 2>/dev/null; then
    append_log "FATAL failed to stage $SRC_BIN into $STAGE_DIR"
    exit 1
fi
chmod 0755 "${STAGE_BIN}.new" 2>/dev/null || exit 1
mv -f "${STAGE_BIN}.new" "$STAGE_BIN" 2>/dev/null || exit 1

HAS_CFG=0
if [ -f "$SRCDIR/config.ini" ]; then
    if cp "$SRCDIR/config.ini" "$STAGE_DIR/config.ini" 2>/dev/null; then
        HAS_CFG=1
    fi
fi

# Locate controller script files in launcher folder (or parent repo layout).
SRC_INI=""
SRC_LUA=""
if [ -f "$SRCDIR/Devices/MPC MCU Bridge/mpcMcuBridge.ini" ] && \
   [ -f "$SRCDIR/Devices/MPC MCU Bridge/mpcMcuBridge.lua" ]; then
    SRC_INI="$SRCDIR/Devices/MPC MCU Bridge/mpcMcuBridge.ini"
    SRC_LUA="$SRCDIR/Devices/MPC MCU Bridge/mpcMcuBridge.lua"
elif [ -f "$SRCDIR/../../mpcMcuBridge.ini" ] && [ -f "$SRCDIR/../../mpcMcuBridge.lua" ]; then
    SRC_INI="$SRCDIR/../../mpcMcuBridge.ini"
    SRC_LUA="$SRCDIR/../../mpcMcuBridge.lua"
fi

check_writable_docs() {
    cwd_cand="$1"
    if [ -d "$cwd_cand" ] && [ -w "$cwd_cand" ]; then
        if mkdir -p "$cwd_cand/Devices" 2>/dev/null && [ -w "$cwd_cand/Devices" ]; then
            DOCS_DIR="$cwd_cand"
            return 0
        fi
    fi
    return 1
}

DOCS_DIR=""
if [ -n "${MPC_MCU_DOCS_DIR:-}" ]; then
    check_writable_docs "$MPC_MCU_DOCS_DIR" || true
fi

# 1. Walk $SRCDIR ancestors first without hard-coding /data.
if [ -z "$DOCS_DIR" ]; then
    anc="$SRCDIR"
    while [ -n "$anc" ] && [ "$anc" != "/" ] && [ "$anc" != "." ]; do
        base_anc=$(basename "$anc")
        if [ "$base_anc" = "MPC Documents" ] || [ "$base_anc" = "Force Documents" ]; then
            if check_writable_docs "$anc"; then
                break
            fi
        fi
        if check_writable_docs "$anc/MPC Documents"; then
            break
        fi
        if check_writable_docs "$anc/Force Documents"; then
            break
        fi
        next_anc=$(dirname "$anc")
        if [ "$next_anc" = "$anc" ]; then
            break
        fi
        anc="$next_anc"
    done
fi

# 2. Scan mounted filesystems from /proc/mounts (decoding \040 spaces).
scan_mounts_for_docs() {
    sm_skip_usb="$1"
    if [ ! -r "$MOUNTS_FILE" ]; then
        return 1
    fi
    while IFS=' ' read -r sm_dev sm_raw_mp sm_fs sm_opts sm_rest; do
        [ -n "$sm_raw_mp" ] || continue
        case ",$sm_opts," in
            *,ro,*) continue ;;
        esac
        sm_mp=$(printf '%s\n' "$sm_raw_mp" | sed 's/\\040/ /g')
        case "$sm_mp" in
            /|/proc|/proc/*|/sys|/sys/*|/dev|/dev/*)
                continue
                ;;
        esac
        if [ "$sm_skip_usb" = "1" ]; then
            case "$sm_mp" in
                /media/usb*|/media/sd*|/mnt/usb*)
                    # Check internal non-removable storage mounts before removable drives.
                    continue
                    ;;
            esac
        fi
        sm_base=$(basename "$sm_mp")
        if [ "$sm_base" = "MPC Documents" ] || [ "$sm_base" = "Force Documents" ]; then
            if check_writable_docs "$sm_mp"; then
                return 0
            fi
        fi
        if check_writable_docs "$sm_mp/MPC Documents"; then
            return 0
        fi
        if check_writable_docs "$sm_mp/Force Documents"; then
            return 0
        fi
    done < "$MOUNTS_FILE"
    return 1
}

if [ -z "$DOCS_DIR" ]; then
    scan_mounts_for_docs 1 || scan_mounts_for_docs 0 || true
fi

if [ -n "$DOCS_DIR" ] && [ -n "$SRC_INI" ] && [ -n "$SRC_LUA" ]; then
    DEST_SCRIPT_DIR="$DOCS_DIR/Devices/MPC MCU Bridge"
    NEED_COPY=0
    if [ ! -f "$DEST_SCRIPT_DIR/mpcMcuBridge.ini" ] || [ ! -f "$DEST_SCRIPT_DIR/mpcMcuBridge.lua" ]; then
        NEED_COPY=1
    elif ! cmp -s "$SRC_INI" "$DEST_SCRIPT_DIR/mpcMcuBridge.ini" 2>/dev/null || \
         ! cmp -s "$SRC_LUA" "$DEST_SCRIPT_DIR/mpcMcuBridge.lua" 2>/dev/null; then
        NEED_COPY=1
    fi

    if [ "$NEED_COPY" -eq 1 ]; then
        if mkdir -p "$DEST_SCRIPT_DIR" 2>/dev/null && \
           cp "$SRC_INI" "$DEST_SCRIPT_DIR/mpcMcuBridge.ini.tmp" 2>/dev/null && \
           cp "$SRC_LUA" "$DEST_SCRIPT_DIR/mpcMcuBridge.lua.tmp" 2>/dev/null && \
           chmod 0644 "$DEST_SCRIPT_DIR/mpcMcuBridge.ini.tmp" "$DEST_SCRIPT_DIR/mpcMcuBridge.lua.tmp" 2>/dev/null && \
           mv -f "$DEST_SCRIPT_DIR/mpcMcuBridge.ini.tmp" "$DEST_SCRIPT_DIR/mpcMcuBridge.ini" 2>/dev/null && \
           mv -f "$DEST_SCRIPT_DIR/mpcMcuBridge.lua.tmp" "$DEST_SCRIPT_DIR/mpcMcuBridge.lua" 2>/dev/null; then
            append_log "SCRIPT_INSTALL status=updated dest=\"$DEST_SCRIPT_DIR\" reload_notice=\"Toggle Preferences > Enhancements > Unverified Controller Scripts OFF then ON once\""
        else
            append_log "SCRIPT_INSTALL status=error dest=\"$DEST_SCRIPT_DIR\""
        fi
    else
        append_log "SCRIPT_INSTALL status=current dest=\"$DEST_SCRIPT_DIR\""
    fi
else
    append_log "SCRIPT_INSTALL status=skipped docs_dir=\"$DOCS_DIR\" src_ini=\"$SRC_INI\""
fi

cd "$STAGE_DIR" || exit 1
set -- --pid-file "$PID_FILE" --log "$LOG_FILE"
if [ "$HAS_CFG" -eq 1 ]; then
    set -- "$@" --config "$STAGE_DIR/config.ini"
fi
if [ -n "${MPC_MCU_BRIDGE_ARGS:-}" ]; then
    # Intentional word-splitting for optional test flags
    # shellcheck disable=SC2086
    set -- "$@" $MPC_MCU_BRIDGE_ARGS
fi

# Under Standalone systemd, MPC runs launch.sh in a transient --collect service whose cgroup
# terminates children when launch.sh exits; spawn the daemon directly in its own transient
# systemd unit (passing --pid-file with zero /bin/sh -c or $$ arguments so systemd never
# unescapes $), otherwise detach via nohup.
USE_SYSTEMD=0
if [ "${MPC_MCU_NO_SYSTEMD:-0}" != "1" ]; then
    if [ -n "${MPC_MCU_SYSTEMD_RUN:-}" ] && [ -x "$SYSTEMD_RUN_BIN" ]; then
        USE_SYSTEMD=1
    elif [ -d /run/systemd/system ] && [ -x "$SYSTEMD_RUN_BIN" ]; then
        USE_SYSTEMD=1
    fi
fi

bg_pid=""
if [ "$USE_SYSTEMD" -eq 1 ]; then
    "$SYSTEMD_RUN_BIN" --collect \
        --property="WorkingDirectory=$STAGE_DIR" \
        "$STAGE_BIN" "$@" >/dev/null 2>&1
    sr_rc=$?
    if [ "$sr_rc" -ne 0 ]; then
        append_log "FATAL systemd-run failed rc=$sr_rc"
        exit 1
    fi
else
    nohup "$STAGE_BIN" "$@" </dev/null >/dev/null 2>&1 &
    bg_pid="$!"
fi

# Wait up to 20 x 0.1s iterations for --pid-file registration and verify daemon stayed alive.
st_i=0
NEW_PID=""
while [ "$st_i" -lt 20 ]; do
    if [ -f "$PID_FILE" ]; then
        cand_pid=$(cat "$PID_FILE" 2>/dev/null | tr -d ' \t\r\n')
        if is_bridge_pid "$cand_pid"; then
            NEW_PID="$cand_pid"
            break
        fi
    fi
    pause_short
    st_i=$((st_i + 1))
done

if [ -z "$NEW_PID" ] && [ -n "$bg_pid" ] && is_bridge_pid "$bg_pid"; then
    NEW_PID="$bg_pid"
    printf '%s\n' "$NEW_PID" > "$PID_FILE" 2>/dev/null || true
fi

pause_short
if [ -z "$NEW_PID" ] || ! is_bridge_pid "$NEW_PID"; then
    append_log "FATAL bridge failed to stay alive (pid=$NEW_PID)"
    rm -f "$PID_FILE" 2>/dev/null || true
    exit 1
fi

append_log "LAUNCH_OK pid=$NEW_PID bin=\"$STAGE_BIN\" log=\"$LOG_FILE\""
exit 0
