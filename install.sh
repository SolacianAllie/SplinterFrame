#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Build, install, and register SplinterFrame in the current user's ~/.local.
set -euo pipefail

REPO_DIR="$(CDPATH= cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
HOME="${HOME:?HOME must be set}"
PREFIX="$HOME/.local"
CLI="$PREFIX/bin/frame-nightvision"
PANEL="$PREFIX/lib/frame-nightvision-app/frame-nightvision-panel"
DROPIN="$HOME/.config/systemd/user/steamvr.service.d/sidecam.conf"

REGISTER=1
RESTART_STEAMVR=0

usage() {
    cat <<'EOF'
Usage: ./install.sh [options]

Builds and installs SplinterFrame for the current user (~/.local), creates the
dormant SteamVR preload drop-in, and registers the dashboard app when SteamVR
is running. Run as the desktop user (on Steam Frame: steamos), not with sudo.

Options:
  --no-register      Skip registering the SteamVR dashboard app
  --restart-steamvr  Restart steamvr.service after installing, if it is running
  -h, --help         Show this help

Environment:
  OPENVR_INC         Directory containing openvr.h (auto-detected on Steam Frame)
  OPENVR_LIBDIR      Directory containing libopenvr_api.so (auto-detected)
EOF
}

for arg in "$@"; do
    case "$arg" in
        --no-register) REGISTER=0 ;;
        --restart-steamvr) RESTART_STEAMVR=1 ;;
        -h|--help) usage; exit 0 ;;
        *)
            echo "install.sh: unknown option: $arg" >&2
            echo >&2
            usage >&2
            exit 2
            ;;
    esac
done

if [ "$(id -u)" -eq 0 ]; then
    echo "install.sh: do not run as root or with sudo; run as the user who owns SteamVR (on Steam Frame: steamos)." >&2
    exit 1
fi

if [ -z "${XDG_RUNTIME_DIR:-}" ] && [ -d "/run/user/$(id -u)" ]; then
    export XDG_RUNTIME_DIR="/run/user/$(id -u)"
fi

for tool in gcc g++ make pkg-config python3; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "install.sh: missing required build tool: $tool" >&2
        exit 1
    fi
done

if ! pkg-config --exists freetype2 zlib; then
    echo "install.sh: missing FreeType 2 or zlib development files (pkg-config freetype2 zlib)." >&2
    exit 1
fi

find_openvr_inc() {
    local dir candidate
    if [ -n "${OPENVR_INC:-}" ]; then
        dir="$(CDPATH= cd -- "$OPENVR_INC" 2>/dev/null && pwd)" || return 1
        if [ -f "$dir/openvr.h" ]; then
            printf '%s\n' "$dir"
            return 0
        fi
        return 1
    fi
    for candidate in \
        /opt/steamvr/tools/hellovr_vulkan_linux/src/openvr/headers \
        /opt/steamvr/include/openvr \
        /opt/steamvr/headers \
        "$HOME/.local/include/openvr" \
        "$HOME/.local/include"; do
        if [ -f "$candidate/openvr.h" ]; then
            printf '%s\n' "$candidate"
            return 0
        fi
    done
    return 1
}

find_openvr_libdir() {
    local dir candidate
    if [ -n "${OPENVR_LIBDIR:-}" ]; then
        dir="$(CDPATH= cd -- "$OPENVR_LIBDIR" 2>/dev/null && pwd)" || return 1
        if [ -f "$dir/libopenvr_api.so" ]; then
            printf '%s\n' "$dir"
            return 0
        fi
        return 1
    fi
    for candidate in \
        /opt/steamvr/bin/linuxarm64 \
        /opt/steamvr/bin/linux64 \
        /opt/steamvr/lib/linuxarm64 \
        /opt/steamvr/lib \
        "$HOME/.local/lib/frame-nightvision-app" \
        "$HOME/.local/lib"; do
        if [ -f "$candidate/libopenvr_api.so" ]; then
            printf '%s\n' "$candidate"
            return 0
        fi
    done
    return 1
}

steamvr_running() {
    if command -v pgrep >/dev/null 2>&1; then
        pgrep -x vrserver >/dev/null 2>&1
    elif command -v systemctl >/dev/null 2>&1; then
        systemctl --user is-active --quiet steamvr.service 2>/dev/null
    else
        return 1
    fi
}

if ! OPENVR_INC_FOUND="$(find_openvr_inc)"; then
    cat >&2 <<'EOF'
install.sh: could not find openvr.h.
Set OPENVR_INC to the directory containing openvr.h, for example:
  OPENVR_INC=/opt/steamvr/tools/hellovr_vulkan_linux/src/openvr/headers ./install.sh
EOF
    exit 1
fi

if ! OPENVR_LIBDIR_FOUND="$(find_openvr_libdir)"; then
    cat >&2 <<'EOF'
install.sh: could not find libopenvr_api.so.
Set OPENVR_LIBDIR to the directory containing libopenvr_api.so, for example:
  OPENVR_LIBDIR=/opt/steamvr/bin/linuxarm64 ./install.sh
EOF
    exit 1
fi

echo "Building and installing SplinterFrame into $PREFIX ..."
make -C "$REPO_DIR" \
    OPENVR_INC="$OPENVR_INC_FOUND" \
    OPENVR_LIBDIR="$OPENVR_LIBDIR_FOUND" \
    install

# The backend owns the exact drop-in format and asks systemd to reload when it
# changes. Calling a read-only status command is enough to ensure it exists.
echo "Ensuring SteamVR preload drop-in..."
"$CLI" side status >/dev/null 2>&1 || true
if [ ! -f "$DROPIN" ]; then
    echo "install.sh: warning: SteamVR preload drop-in was not created: $DROPIN" >&2
    echo "  Run '$CLI side status' (or enable side cameras once) to create it." >&2
fi

if [ "$REGISTER" -eq 0 ]; then
    echo "Skipped SteamVR dashboard registration (--no-register)."
elif steamvr_running; then
    echo "Registering SplinterFrame in the SteamVR dashboard..."
    if ! "$PANEL" --register; then
        echo "install.sh: warning: dashboard registration failed." >&2
        echo "  With SteamVR running, retry: $PANEL --register" >&2
    fi
else
    echo "SteamVR is not running; dashboard registration was skipped."
    echo "Start SteamVR, then run: $PANEL --register"
fi

echo
echo "SplinterFrame installed."
rc=0
if steamvr_running; then
    if [ "$RESTART_STEAMVR" -eq 1 ]; then
        echo "Restarting SteamVR so XRService and vrcompositor load the hook..."
        if command -v systemctl >/dev/null 2>&1 && systemctl --user restart steamvr.service; then
            echo "SteamVR restarted."
        else
            echo "install.sh: warning: could not restart steamvr.service; restart SteamVR manually." >&2
            rc=1
        fi
    else
        echo "Restart SteamVR once so XRService and vrcompositor load the hook:"
        echo "  systemctl --user restart steamvr.service"
    fi
fi
exit "$rc"
