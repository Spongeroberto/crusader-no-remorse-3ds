#!/bin/bash
# run-emu.sh SCENE.bin...: runs the spike (build-3ds-gpusprites) in Lime3DS, hidden (xvfb), waits for its
# stats, stops it. LIME3DS: the AppImage (default: ~/Downloads/lime3ds-2118.2-linux-appimage/lime3ds.AppImage).
D=~/.local/share/lime3ds-emu/sdmc/3ds/gpusprites
mkdir -p $D
rm -f $D/scene*.bin $D/out*.ppm $D/stats.txt $D/lut.txt
n=0
for f in "$@"; do cp "$f" $D/scene$n.bin; n=$((n + 1)); done
REPO="$(cd "$(dirname "$0")/../../.." && pwd)"
LIME3DS="${LIME3DS:-$HOME/Downloads/lime3ds-2118.2-linux-appimage/lime3ds.AppImage}"
xvfb-run -a -s "-screen 0 1280x1024x24" "$LIME3DS" "$REPO/build-3ds-gpusprites/crusader-gpusprites.3dsx" \
    > "$REPO/build-3ds-gpusprites/emu.log" 2>&1 &
pid=$!
for i in $(seq 1 100); do
    sleep 3
    grep -qx done $D/stats.txt 2>/dev/null && break
done
sleep 1
pkill -P $pid 2>/dev/null
kill $pid 2>/dev/null
pkill -f "$LIME3DS" 2>/dev/null
pkill -x lime3ds 2>/dev/null
cat $D/stats.txt 2>/dev/null || { echo "no stats"; tail -5 "$REPO/build-3ds-gpusprites/emu.log"; }
