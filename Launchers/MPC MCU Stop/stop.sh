#!/bin/sh
# Standalone MPC 3.11 Launcher entry point to stop MPC MCU Bridge cleanly.
# Portable POSIX sh (BusyBox ash compatible), LF line endings, no bashisms, no symlinks.
set -u

SRCDIR="${AZ0X_SCRIPT_SRCDIR:-$(pwd)}"
STAGE_DIR="${MPC_MCU_TMPDIR:-/tmp/mpc-mcu-bridge}"
STAGE_BIN="$STAGE_DIR/mpc-mcu-bridge"
PROC_DIR="${MPC_MCU_PROC:-/proc}"
LOG_MAX=65536

LOG_FILE=""
if [ -d "$SRCDIR/../MPC MCU Bridge" ] && ( : >> "$SRCDIR/../MPC MCU Bridge/mpc-mcu-bridge.log" ) 2>/dev/null; then
    LOG_FILE="$SRCDIR/../MPC MCU Bridge/mpc-mcu-bridge.log"
elif ( : >> "$SRCDIR/mpc-mcu-bridge.log" ) 2>/dev/null; then
    LOG_FILE="$SRCDIR/mpc-mcu-bridge.log"
elif [ -d "$STAGE_DIR" ] && ( : >> "$STAGE_DIR/mpc-mcu-bridge.log" ) 2>/dev/null; then
    LOG_FILE="$STAGE_DIR/mpc-mcu-bridge.log"
else
    LOG_FILE="/dev/null"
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
    append_log "$tb_tag pid=$tb_pid"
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

PID_FILE="$STAGE_DIR/bridge.pid"
HAD_PID_FILE=0
STOPPED_COUNT=0
STALE_PID=""

if [ -f "$PID_FILE" ]; then
    HAD_PID_FILE=1
    TARGET_PID=$(cat "$PID_FILE" 2>/dev/null | tr -d ' \t\r\n')
    if terminate_bridge_pid "$TARGET_PID" "STOP_OK"; then
        STOPPED_COUNT=$((STOPPED_COUNT + 1))
    else
        STALE_PID="$TARGET_PID"
    fi
    rm -f "$PID_FILE" 2>/dev/null || true
fi

scan_proc_bridge_pids "STOP_OK"
STOPPED_COUNT=$((STOPPED_COUNT + sp_found))
rm -f "$PID_FILE" 2>/dev/null || true

if [ "$STOPPED_COUNT" -eq 0 ]; then
    if [ "$HAD_PID_FILE" -eq 1 ]; then
        append_log "STOP_NOOP reason=stale_or_unverified_pid pid=\"$STALE_PID\""
    else
        append_log "STOP_NOOP reason=no_pid_file"
    fi
fi
exit 0
