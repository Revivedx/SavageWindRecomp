#!/bin/bash
# macOS release disk image: build/dist/Savage Wind-<release tag>-macOS.dmg holding "Savage Wind.app" next to an
# Applications shortcut (drag the app onto it to install - how Mac users expect to install). Run after `make app`.
set -e
cd "$(dirname "$0")/.."
APP="build/Savage Wind.app"
[ -d "$APP" ] || { echo "no $APP - run make app first" >&2; exit 1; }
VERSION=$(sed -n 's/^#define SAVAGEWIND_VERSION "\(.*\)"/\1/p' runtime/ui/launcher.mm)  # (the release tag)
VERSION=$VERSION${NIGHTLY:+-nightly.$NIGHTLY}  # (as VERSION in the Makefile)
OUT="build/dist/Savage Wind-$VERSION-macOS.dmg"
STAGE=$(mktemp -d)
trap 'rm -rf "$STAGE"' EXIT
ditto "$APP" "$STAGE/Savage Wind.app"
ln -s /Applications "$STAGE/Applications"
# RecompLauncher sets the game up from the recomplauncher.json next to the app (it copies everything on the image but
# the Applications shortcut and dot files), as next to the exe in the Windows zip. Hidden in the Finder window only.
cp recomplauncher.json "$STAGE/"
chflags hidden "$STAGE/recomplauncher.json"
mkdir -p build/dist
rm -f "$OUT"
# (GitHub's Macs now and then answer "Resource busy" while another program still looks at the new volume: tried again)
for try in 1 2 3; do
    hdiutil create -volname "Savage Wind $VERSION" -srcfolder "$STAGE" -fs HFS+ -format UDZO -imagekey zlib-level=9 \
        -ov "$OUT" >/dev/null && break
    [ $try = 3 ] && exit 1
    sleep 15
done
echo "$OUT ($(du -h "$OUT" | cut -f1))"
