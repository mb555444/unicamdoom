#!/bin/bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
DOOM_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
cd "$DOOM_DIR"

export DISPLAY="${DISPLAY:-:0}"
if [ -z "${XAUTHORITY:-}" ] && [ -f "$HOME/.Xauthority" ]; then
    export XAUTHORITY="$HOME/.Xauthority"
fi

# Check whether --warm or --no-load was passed
need_reset=1
for arg in "$@"; do
    case "$arg" in
        --warm|--no-load)
            need_reset=0
            ;;
    esac
done

if [ ! -d /sys/module/unicam_fast ]; then
    echo "Loading unicam_fast kernel module..."
    if ! sudo modprobe unicam_fast 2>/dev/null; then
        UNICAM_FAST_KO="${UNICAM_FAST_KO:-}"
        if [ -n "$UNICAM_FAST_KO" ] && [ -f "$UNICAM_FAST_KO" ]; then
            sudo insmod "$UNICAM_FAST_KO"
        else
            echo "ERROR: unicam_fast module not loaded (set UNICAM_FAST_KO=/path/to/unicam_fast.ko)." >&2
            exit 1
        fi
    fi
    sleep 1
fi

if [ "$need_reset" -eq 1 ]; then
    echo "Resetting PCMCIA Socket 0..."
    sudo pccardctl reset 0
    sleep 2
fi

if [ ! -e /dev/unicam_fast ]; then
    echo "ERROR: /dev/unicam_fast not found. Is the UniCam inserted in Socket 0?" >&2
    exit 1
fi

if [ ! -r /dev/unicam_fast ] || [ ! -w /dev/unicam_fast ]; then
    sudo chgrp plugdev /dev/unicam_fast 2>/dev/null || true
    sudo chmod 660 /dev/unicam_fast 2>/dev/null || true
fi

exec "$DOOM_DIR/host/doom_x11" "$@"
