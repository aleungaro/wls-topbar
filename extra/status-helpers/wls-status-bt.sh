#!/bin/sh
# wls-status-bt.sh — Bluetooth status helper for wls-topbar status_file
# Reports connected Bluetooth devices via bluetoothctl (or /sys/class/bluetooth fallback).
set -eu

RUNTIME_BASE="${XDG_RUNTIME_DIR:-/tmp/wls-topbar-$(id -u)}"
if [ -n "${WLS_STATUS_FILE:-}" ]; then
    OUT_FILE="$WLS_STATUS_FILE"
else
    OUT_FILE="${RUNTIME_BASE}/wls-topbar/status.txt"
fi
ONCE=0
INTERVAL=10
CUR_TMP=""

usage() {
    cat <<'EOF'
Usage: wls-status-bt.sh [-o|--output PATH] [--once] [--interval SEC] [-h|--help]

Writes connected Bluetooth device info to wls-topbar's status_file.
Uses bluetoothctl when available, falling back to /sys/class/bluetooth adapter check.
Default output path: ${WLS_STATUS_FILE:-${XDG_RUNTIME_DIR:-/tmp/wls-topbar-<uid>}/wls-topbar/status.txt}
EOF
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        -o|--output)
            shift
            [ "$#" -gt 0 ] || { echo "wls-status-bt: missing path" >&2; exit 1; }
            OUT_FILE="$1"
            ;;
        --once)
            ONCE=1
            ;;
        --interval)
            shift
            [ "$#" -gt 0 ] || { echo "wls-status-bt: missing interval" >&2; exit 1; }
            case "$1" in
                ''|*[!0-9]*) echo "wls-status-bt: interval must be a positive integer" >&2; exit 1 ;;
            esac
            [ "$1" -ge 1 ] || { echo "wls-status-bt: interval must be >= 1" >&2; exit 1; }
            INTERVAL="$1"
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "wls-status-bt: unknown option '$1'" >&2
            exit 1
            ;;
    esac
    shift
done

cleanup_tmp() {
    if [ -n "${CUR_TMP:-}" ]; then
        rm -f -- "$CUR_TMP"
        CUR_TMP=""
    fi
}

ensure_dir() {
    d="$1"
    if [ -z "${XDG_RUNTIME_DIR:-}" ] && [ -z "${WLS_STATUS_FILE:-}" ]; then
        mkdir -p -- "$RUNTIME_BASE"
        chmod 700 -- "$RUNTIME_BASE" 2>/dev/null || true
    fi
    if [ ! -d "$d" ]; then
        mkdir -p -- "$d"
    fi
    case "$d" in
        */wls-topbar|*/wls-topbar-*)
            chmod 700 -- "$d" 2>/dev/null || true
            ;;
    esac
}

write_status() {
    dir=$(dirname -- "$OUT_FILE")
    ensure_dir "$dir"
    CUR_TMP=$(mktemp "$dir/.wls-status.XXXXXX")
    if [ -n "$1" ]; then
        if ! printf '%s\n' "$1" > "$CUR_TMP"; then
            cleanup_tmp
            return 1
        fi
    else
        if ! : > "$CUR_TMP"; then
            cleanup_tmp
            return 1
        fi
    fi
    if ! mv -f -- "$CUR_TMP" "$OUT_FILE"; then
        cleanup_tmp
        return 1
    fi
    CUR_TMP=""
}

probe_bt() {
    if command -v bluetoothctl >/dev/null 2>&1; then
        devs=$(bluetoothctl devices Connected 2>/dev/null || true)
        if [ -z "$devs" ]; then
            printf ''
            return
        fi
        count=0
        first=""
        while IFS= read -r line; do
            [ -n "$line" ] || continue
            # Format: "Device AA:BB:CC:DD:EE:FF Name Here"
            name=$(printf '%s' "$line" | cut -d' ' -f3-)
            if [ -z "$first" ]; then
                first=$(printf '%s' "$name" | tr '\t\r\n' '   ' | tr -d '\000-\037\177')
            fi
            count=$((count + 1))
        done <<EOF
$devs
EOF
        if [ "$count" -eq 1 ] && [ -n "$first" ]; then
            printf 'BT %s' "$first" | cut -c1-48
        elif [ "$count" -gt 1 ]; then
            printf 'BT %d' "$count"
        fi
        return
    fi

    # Fallback: check sysfs for active HCI adapter
    for hci in /sys/class/bluetooth/hci*; do
        [ -e "$hci" ] || continue
        for rf in "$hci"/rfkill*/state; do
            if [ -r "$rf" ] && [ "$(cat "$rf" 2>/dev/null || printf '0')" = "1" ]; then
                printf 'BT On'
                return
            fi
        done
    done
    printf ''
}

if [ "$ONCE" -eq 1 ]; then
    trap 'cleanup_tmp' EXIT
    write_status "$(probe_bt)"
    exit 0
fi

trap 'cleanup_tmp; write_status ""; exit 0' INT TERM HUP
trap 'cleanup_tmp' EXIT

while :; do
    write_status "$(probe_bt)"
    sleep "$INTERVAL"
done
