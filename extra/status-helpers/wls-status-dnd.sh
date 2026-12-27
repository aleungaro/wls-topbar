#!/bin/sh
# wls-status-dnd.sh — Do-Not-Disturb status helper for wls-topbar status_file
# Queries or toggles makoctl do-not-disturb mode and writes atomically to status_file.
set -eu

if [ -n "${WLS_STATUS_FILE:-}" ]; then
    OUT_FILE="$WLS_STATUS_FILE"
elif [ -n "${XDG_RUNTIME_DIR:-}" ]; then
    OUT_FILE="${XDG_RUNTIME_DIR}/wls-status.txt"
else
    OUT_FILE="/tmp/wls-status-$(id -u).txt"
fi
MODE_NAME="${WLS_DND_MODE:-do-not-disturb}"
TOGGLE=0
CUR_TMP=""

usage() {
    cat <<'EOF'
Usage: wls-status-dnd.sh [-o|--output PATH] [--toggle] [-h|--help]

Queries (or toggles) makoctl do-not-disturb mode and updates wls-topbar's status_file.
Default output path: ${WLS_STATUS_FILE:-${XDG_RUNTIME_DIR}/wls-status.txt} (or /tmp/wls-status-<uid>.txt)
EOF
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        -o|--output)
            shift
            [ "$#" -gt 0 ] || { echo "wls-status-dnd: missing path" >&2; exit 1; }
            OUT_FILE="$1"
            ;;
        --toggle)
            TOGGLE=1
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "wls-status-dnd: unknown option '$1'" >&2
            exit 1
            ;;
    esac
    shift
done

case "$MODE_NAME" in
    ''|-*)
        echo "wls-status-dnd: invalid WLS_DND_MODE '$MODE_NAME'" >&2
        exit 1
        ;;
esac

if ! command -v makoctl >/dev/null 2>&1; then
    echo "wls-status-dnd: makoctl not found in PATH" >&2
    exit 1
fi

cleanup_tmp() {
    if [ -n "${CUR_TMP:-}" ]; then
        rm -f -- "$CUR_TMP"
        CUR_TMP=""
    fi
}

trap 'cleanup_tmp' EXIT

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

if [ "$TOGGLE" -eq 1 ]; then
    makoctl mode -t "$MODE_NAME" >/dev/null 2>&1 || true
fi

if makoctl mode 2>/dev/null | grep -Fxq -- "$MODE_NAME"; then
    write_status "DND"
else
    write_status ""
fi
