#!/bin/sh
# wls-status-media.sh — Zero-DBus media status helper for wls-topbar status_file
# Streams MPRIS track info via playerctl and writes atomically to status_file.
set -eu

RUNTIME_BASE="${XDG_RUNTIME_DIR:-/tmp/wls-topbar-$(id -u)}"
if [ -n "${WLS_STATUS_FILE:-}" ]; then
    OUT_FILE="$WLS_STATUS_FILE"
else
    OUT_FILE="${RUNTIME_BASE}/wls-topbar/status.txt"
fi
ONCE=0
CUR_TMP=""
PLAYERCTL_PID=""
FIFO_DIR=""
CLEANED=0

usage() {
    cat <<'EOF'
Usage: wls-status-media.sh [-o|--output PATH] [--once] [-h|--help]

Writes compact media playback status from playerctl to wls-topbar's status_file.
Default output path: ${WLS_STATUS_FILE:-${XDG_RUNTIME_DIR:-/tmp/wls-topbar-<uid>}/wls-topbar/status.txt}
EOF
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        -o|--output)
            shift
            [ "$#" -gt 0 ] || { echo "wls-status-media: missing path" >&2; exit 1; }
            OUT_FILE="$1"
            ;;
        --once)
            ONCE=1
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "wls-status-media: unknown option '$1'" >&2
            exit 1
            ;;
    esac
    shift
done

if ! command -v playerctl >/dev/null 2>&1; then
    echo "wls-status-media: playerctl not found in PATH" >&2
    exit 1
fi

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

sanitize_text() {
    printf '%s' "$1" | tr '\t\r\n' '   ' | tr -d '\000-\037\177'
}

format_line() {
    status="$1"
    artist=$(sanitize_text "$2")
    title=$(sanitize_text "$3")
    case "$status" in
        Playing) prefix=">" ;;
        Paused)  prefix="||" ;;
        *)       printf ''; return ;;
    esac
    if [ -n "$artist" ] && [ -n "$title" ]; then
        text="${prefix} ${artist} - ${title}"
    elif [ -n "$title" ]; then
        text="${prefix} ${title}"
    else
        text="${prefix} Media"
    fi
    printf '%s' "$text" | cut -c1-60
}

US=$(printf '\037')
FMT="{{status}}${US}{{artist}}${US}{{title}}"

if [ "$ONCE" -eq 1 ]; then
    trap 'cleanup_tmp' EXIT
    raw=$(playerctl metadata --format "$FMT" 2>/dev/null || true)
    if [ -n "$raw" ]; then
        IFS="$US" read -r st ar ti <<EOF
$raw
EOF
        write_status "$(format_line "${st:-}" "${ar:-}" "${ti:-}")"
    else
        write_status ""
    fi
    exit 0
fi

cleanup_stream() {
    [ "$CLEANED" -eq 0 ] || return 0
    CLEANED=1
    if [ -n "${PLAYERCTL_PID:-}" ]; then
        kill "$PLAYERCTL_PID" 2>/dev/null || true
        wait "$PLAYERCTL_PID" 2>/dev/null || true
        PLAYERCTL_PID=""
    fi
    cleanup_tmp
    if [ -n "${FIFO_DIR:-}" ]; then
        rm -rf -- "$FIFO_DIR"
        FIFO_DIR=""
    fi
    write_status "" || true
}

OUT_DIR=$(dirname -- "$OUT_FILE")
ensure_dir "$OUT_DIR"
FIFO_DIR=$(mktemp -d "$OUT_DIR/.wls-media.XXXXXX")
chmod 700 -- "$FIFO_DIR"
FIFO_PATH="${FIFO_DIR}/stream.fifo"
mkfifo -m 600 -- "$FIFO_PATH"

trap 'cleanup_stream; exit 0' INT TERM HUP
trap 'cleanup_stream' EXIT

playerctl --follow metadata --format "$FMT" > "$FIFO_PATH" 2>/dev/null &
PLAYERCTL_PID=$!

while IFS="$US" read -r st ar ti; do
    write_status "$(format_line "${st:-}" "${ar:-}" "${ti:-}")"
done < "$FIFO_PATH"
