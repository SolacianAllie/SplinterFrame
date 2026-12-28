#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Stop and remove SplinterFrame from the current user's ~/.local installation.
set -euo pipefail

HOME="${HOME:?HOME must be set}"
PREFIX="$HOME/.local"
CLI="$PREFIX/bin/frame-nightvision"
PANEL="$PREFIX/lib/frame-nightvision-app/frame-nightvision-panel"
VIEWER="$PREFIX/lib/frame-sidecam/sidecam_viewer"
DROPIN="$HOME/.config/systemd/user/steamvr.service.d/sidecam.conf"
APPSHARE="$PREFIX/share/frame-nightvision-app"
MANIFEST="$APPSHARE/nightvision.vrmanifest"

KEEP_CONFIG=0
RESTART_STEAMVR=0

usage() {
    cat <<'EOF'
Usage: ./uninstall.sh [options]

Stops SplinterFrame, restores saved Night Vision/SteamVR settings, removes the
SteamVR dashboard registration, preload drop-in, installed binaries, state,
and saved preferences. Run as the desktop user (on Steam Frame: steamos), not
with sudo.

Options:
  --keep-config      Keep ~/.config/frame-nightvision and ~/.config/frame-sidecam
  --restart-steamvr  Restart steamvr.service after uninstalling, if it is running
  -h, --help         Show this help
EOF
}

warn() {
    echo "uninstall.sh: $*" >&2
}

for arg in "$@"; do
    case "$arg" in
        --keep-config) KEEP_CONFIG=1 ;;
        --restart-steamvr) RESTART_STEAMVR=1 ;;
        -h|--help) usage; exit 0 ;;
        *)
            warn "unknown option: $arg"
            echo >&2
            usage >&2
            exit 2
            ;;
    esac
done

if [ "$(id -u)" -eq 0 ]; then
    warn "do not run as root or with sudo; run as the user who owns SteamVR (on Steam Frame: steamos)."
    exit 1
fi

if [ -z "${XDG_RUNTIME_DIR:-}" ] && [ -d "/run/user/$(id -u)" ]; then
    export XDG_RUNTIME_DIR="/run/user/$(id -u)"
fi

steamvr_running() {
    if command -v pgrep >/dev/null 2>&1; then
        pgrep -x vrserver >/dev/null 2>&1
    elif command -v systemctl >/dev/null 2>&1; then
        systemctl --user is-active --quiet steamvr.service 2>/dev/null
    else
        return 1
    fi
}

systemctl_user() {
    if command -v systemctl >/dev/null 2>&1; then
        systemctl --user "$@" >/dev/null 2>&1 || true
    fi
}

is_installed_exe() {
    local pid="$1" path="$2" exe
    exe="$(readlink "/proc/$pid/exe" 2>/dev/null || true)"
    [ "$exe" = "$path" ] || [ "$exe" = "$path (deleted)" ]
}

stop_program() {
    local label="$1" path="$2" pids="" pid lock_pid i alive
    if [ "$path" = "$PANEL" ] && [ -r /tmp/frame-nightvision-panel.lock ]; then
        lock_pid="$(tr -dc '0-9' < /tmp/frame-nightvision-panel.lock 2>/dev/null || true)"
        if [ -n "$lock_pid" ] && [ -d "/proc/$lock_pid" ] && is_installed_exe "$lock_pid" "$PANEL"; then
            pids="$pids $lock_pid"
        fi
    fi
    if command -v pgrep >/dev/null 2>&1; then
        while IFS= read -r pid; do
            [ -n "$pid" ] || continue
            if is_installed_exe "$pid" "$path"; then
                case " $pids " in
                    *" $pid "*) ;;
                    *) pids="$pids $pid" ;;
                esac
            fi
        done < <(pgrep -f -- "$path" 2>/dev/null || true)
    fi
    pids="${pids# }"
    if [ -z "$pids" ]; then
        return 0
    fi
    echo "Stopping $label..."
    for pid in $pids; do
        kill -TERM "$pid" 2>/dev/null || true
    done
    for i in $(seq 1 50); do
        alive=0
        for pid in $pids; do
            if kill -0 "$pid" 2>/dev/null; then
                alive=1
                break
            fi
        done
        if [ "$alive" -eq 0 ]; then
            return 0
        fi
        sleep 0.1
    done
    for pid in $pids; do
        kill -KILL "$pid" 2>/dev/null || true
    done
}

cleanup_openvr_config() {
    if ! command -v python3 >/dev/null 2>&1; then
        warn "python3 is missing; could not remove the manifest path from OpenVR config."
        return 0
    fi
    python3 - "$MANIFEST" \
        "$HOME/.config/openvr/config/appconfig.json" \
        "$HOME/.local/share/Steam/config/appconfig.json" <<'PY'
import json
import os
import pathlib
import sys

manifest = sys.argv[1]
for raw in sys.argv[2:]:
    path = pathlib.Path(raw)
    if not path.is_file():
        continue
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        continue
    entries = data.get("manifest_paths") if isinstance(data, dict) else None
    if not isinstance(entries, list):
        continue
    kept = [entry for entry in entries if entry != manifest]
    if len(kept) == len(entries):
        continue
    data["manifest_paths"] = kept
    try:
        mode = path.stat().st_mode & 0o777
        tmp = path.with_name(f".{path.name}.tmp.{os.getpid()}")
        tmp.write_text(json.dumps(data, indent=3) + "\n", encoding="utf-8")
        os.chmod(tmp, mode)
        os.replace(tmp, path)
    except OSError as exc:
        print(f"uninstall.sh: warning: could not update {path}: {exc}", file=sys.stderr)
PY
}

# Stop the dashboard first so it cannot reassert Night Vision settings while the
# backend restores them.
stop_program "dashboard panel" "$PANEL"

if [ -x "$CLI" ]; then
    echo "Turning off Night Vision and restoring saved settings..."
    if ! "$CLI" off; then
        warn "'frame-nightvision off' reported errors; aborting before deleting state or snapshots."
        warn "Fix the restore warning(s), then rerun uninstall.sh."
        exit 1
    fi
    if ! "$CLI" side off; then
        warn "side-camera cleanup reported warnings; continuing."
    fi
elif [ -e "$HOME/.local/state/frame-nightvision/state.json" ] || \
     [ -e "$HOME/.local/state/frame-nightvision/sidecam.json" ]; then
    warn "installed backend is missing; cannot restore saved Night Vision/side-camera state."
fi

echo "Stopping background units..."
systemctl_user stop frame-nightvision-watchdog.service frame-sidecam-viewer.service
systemctl_user reset-failed frame-nightvision-watchdog.service frame-sidecam-viewer.service
stop_program "side-camera viewer" "$VIEWER"

UNREGISTERED=0
if [ -x "$PANEL" ] && steamvr_running; then
    if LC_ALL=C grep -aq -- '--unregister' "$PANEL" 2>/dev/null; then
        echo "Unregistering SplinterFrame from the SteamVR dashboard..."
        if "$PANEL" --unregister; then
            UNREGISTERED=1
        else
            warn "SteamVR unregister command failed; cleaning OpenVR config files instead."
        fi
    else
        warn "installed panel does not support --unregister; cleaning OpenVR config files instead."
    fi
fi
if [ "$UNREGISTERED" -ne 1 ]; then
    cleanup_openvr_config
fi
rm -f \
    "$HOME/.config/openvr/config/vrappconfig/dev.framenv.app.vrappconfig" \
    "$HOME/.local/share/Steam/config/vrappconfig/dev.framenv.app.vrappconfig" \
    2>/dev/null || true

echo "Removing preload drop-in and installed files..."
rm -f "$DROPIN"
rmdir "$(dirname "$DROPIN")" 2>/dev/null || true
systemctl_user daemon-reload

rm -f "$PREFIX/bin/frame-nightvision" \
    "$PREFIX/share/applications/frame-nightvision.desktop"
rm -rf "$PREFIX/lib/frame-nightvision-app" \
    "$PREFIX/lib/frame-sidecam" \
    "$APPSHARE" \
    "$HOME/.local/state/frame-nightvision"

if [ "$KEEP_CONFIG" -eq 0 ]; then
    rm -rf "$HOME/.config/frame-nightvision" "$HOME/.config/frame-sidecam"
else
    echo "Kept config directories: ~/.config/frame-nightvision ~/.config/frame-sidecam"
fi

# Hooks may still be mapped by a running SteamVR; removing the files is safe
# and the next SteamVR start will not recreate them.
rm -f /tmp/frame-nightvision-panel.sock \
    /tmp/frame-nightvision-panel.lock \
    /tmp/sidecam-hook.log \
    /tmp/frame-fallback-hook.log \
    /dev/shm/frame-sidecam \
    /dev/shm/frame-nightvision-fallback \
    /dev/shm/frame-nightvision-exposure \
    2>/dev/null || true

echo
echo "SplinterFrame uninstalled."
rc=0
if steamvr_running; then
    if [ "$RESTART_STEAMVR" -eq 1 ]; then
        echo "Restarting SteamVR to unload the preload hook..."
        if command -v systemctl >/dev/null 2>&1 && systemctl --user restart steamvr.service; then
            echo "SteamVR restarted."
        else
            warn "could not restart steamvr.service; restart SteamVR manually."
            rc=1
        fi
    else
        echo "SteamVR is still running with the old preload hook loaded."
        if [ "$UNREGISTERED" -ne 1 ]; then
            echo "Restart SteamVR to finish removing the dashboard manifest registration and hook:"
        else
            echo "Restart SteamVR once to unload the hook:"
        fi
        echo "  systemctl --user restart steamvr.service"
    fi
fi
exit "$rc"
