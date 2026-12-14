#!/usr/bin/env bash
# Installs a savagewind.desktop and the game icon for the current user, so a build from source gets a menu entry and
# the right window icon (KDE / Wayland match the window to savagewind.desktop through the app_id, "savagewind").
# The entry runs build/savagewind from the repo root (dev mode, see docs/linux.md). Writes only two files:
# $XDG_DATA_HOME/applications/savagewind.desktop and
# $XDG_DATA_HOME/icons/hicolor/scalable/apps/savagewind.svg (XDG_DATA_HOME defaults to ~/.local/share).
#
#   tools/linux/install_desktop.sh              install (needs build/savagewind built)
#   tools/linux/install_desktop.sh --uninstall  remove both files
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
BIN=$ROOT/build/savagewind
DATA=${XDG_DATA_HOME:-$HOME/.local/share}
DESKTOP=$DATA/applications/savagewind.desktop
ICON=$DATA/icons/hicolor/scalable/apps/savagewind.svg

[ $# -le 1 ] || { echo "usage: tools/linux/install_desktop.sh [--uninstall]" >&2; exit 2; }
case "${1:-}" in
    "") ;;
    --uninstall)
        for f in "$DESKTOP" "$ICON"; do
            [ -e "$f" ] && rm -f "$f" && echo "$f"
        done
        exit 0 ;;
    *) echo "usage: tools/linux/install_desktop.sh [--uninstall]" >&2; exit 2 ;;
esac

[ -x "$BIN" ] && [ -f "$BIN" ] || { echo "build/savagewind not found: build first (docs/linux.md)" >&2; exit 1; }
case "$ROOT" in
    *[\"\`\$\\%]*) echo "repo path contains a character a .desktop Exec cannot hold: $ROOT" >&2; exit 1 ;;
esac

mkdir -p "$(dirname "$DESKTOP")" "$(dirname "$ICON")"
cp "$ROOT/docs/icon/icon.svg" "$ICON"
awk -v bin="$BIN" -v root="$ROOT" '
    /^Exec=savagewind --config$/ { print "Exec=\"" bin "\" --config"; next }
    /^Exec=savagewind$/ { print "Exec=\"" bin "\""; if (!done) { print "Path=" root; done = 1 }; next }
    { print }
    /^Exec=/ && !done { print "Path=" root; done = 1 }
' "$ROOT/tools/linux/savagewind.desktop" > "$DESKTOP"
if command -v update-desktop-database > /dev/null; then
    update-desktop-database "$DATA/applications" || true
fi
echo "$DESKTOP"
echo "$ICON"
