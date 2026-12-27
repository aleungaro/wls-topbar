#!/bin/sh
# wls-status-media.sh — Zero-DBus media status helper for wls-topbar status_file
# Streams MPRIS track info via playerctl and writes atomically to status_file.
set -eu

if [ -n "${WLS_STATUS_FILE:-}" ]; then
    OUT_FILE="$WLS_STATUS_FILE"
elif [ -n "${XDG_RUNTIME_DIR:-}" ]; then
    OUT_FILE="${XDG_RUNTIME_DIR}/wls-status.txt"
else
    OUT_FILE="/tmp/wls-status-$(id -u).txt"
fi
ONCE=0
CUR_TMP=""

usage() {
    cat <<'EOF'
Usage: wls-status-media.sh [-o|--output PATH] [--once] [-h|--help]

Writes compact media playback status from playerctl to wls-topbar's status_file.
Default output path: ${WLS_STATUS_FILE:-${XDG_RUNTIME_DIR}/wls-status.txt} (or /tmp/wls-status-<uid>.txt)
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

write_status() {
    dir=$(dirname -- "$OUT_FILE")
    mkdir -p -- "$dir"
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

trap 'cleanup_tmp; write_status ""; exit 0' INT TERM HUP
trap 'cleanup_tmp' EXIT

playerctl --follow metadata --format "$FMT" 2>/dev/null | \
while IFS="$US" read -r st ar ti; do
    write_status "$(format_line "${st:-}" "${ar:-}" "${ti:-}")"
done
