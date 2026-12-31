#!/usr/bin/env bash
#
# setup.sh install|remove -- the KWin effect that shows Resolve's viewer in HDR.
# Per user, KDE Plasma 6 only.
#
set -euo pipefail
ID=rlp_resolve_hdr
SRC="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)/$ID"
DST="${XDG_DATA_HOME:-$HOME/.local/share}/kwin/effects/$ID"

QDBUS="$(command -v qdbus6 || command -v qdbus-qt6 || true)"
kwin() { if [ -n "$QDBUS" ]; then "$QDBUS" org.kde.KWin /Effects "org.kde.kwin.Effects.$1" "$ID" >/dev/null 2>&1 || true; fi; }

case "${1:-}" in
    install)
        command -v kwriteconfig6 >/dev/null 2>&1 || { echo "KDE Plasma 6 not found" >&2; exit 1; }
        kwin unloadEffect
        mkdir -p "$(dirname "$DST")"
        rm -rf "$DST"; cp -r "$SRC" "$DST"
        kwriteconfig6 --file kwinrc --group Plugins --key "${ID}Enabled" true
        kwin loadEffect ;;
    remove)
        [ -d "$DST" ] || exit 0
        kwin unloadEffect
        rm -rf "$DST"
        if command -v kwriteconfig6 >/dev/null 2>&1; then
            kwriteconfig6 --file kwinrc --group Plugins --key "${ID}Enabled" --delete
        fi ;;
    *) echo "usage: $0 install|remove" >&2; exit 2 ;;
esac
