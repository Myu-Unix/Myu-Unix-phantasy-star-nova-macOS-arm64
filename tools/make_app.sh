#!/bin/sh
# Build a thin macOS launcher bundle, build/Nova.app, for running the recompiled game from Finder or the Dock.
#
#   tools/make_app.sh            write build/Nova.app (rerun after moving the repository)
#
# The bundle holds no game data and no copy of the binary: Contents/MacOS/nova-bin is a symlink to this
# checkout's build/full/nova (so a rebuild is picked up without remaking the app), and the launcher script
# runs it from the repository root, where it finds rom/, out/ and build/ as with start.sh. Homebrew's
# dylibs are used in place. It only works on this machine, with this checkout where it was when the app
# was made. The icon is made from the game's own sce_sys/icon0.png when present: build/ is gitignored,
# and the app must not be shared anyway (it points at local game data).
#
# Environment variables (NOVA_*) are not inherited from a shell when launched from Finder: put them in
# out/app.env (one "export NAME=value" per line), which the launcher sources if it exists.
# stderr goes to out/logs/nova-<date>-<time>.log as with start.sh (the last 20 are kept).
set -e
cd "$(dirname "$0")/.."
repo=$(pwd -P)
app=build/Nova.app

rm -rf "$app"
mkdir -p "$app/Contents/MacOS" "$app/Contents/Resources"

cat > "$app/Contents/MacOS/Nova" <<EOF
#!/bin/sh
# Launcher written by tools/make_app.sh for the checkout at $repo
repo='$repo'
here=\$(cd "\$(dirname "\$0")" && pwd)
fail() { osascript -e "display alert \"Nova\" message \"\$1\" as critical" >/dev/null 2>&1; exit 1; }
cd "\$repo" 2>/dev/null || fail "Repository not found at \$repo. Rerun tools/make_app.sh."
[ -d rom/app/PCSG00351 ] && [ -d rom/patch/PCSG00351 ] || fail "Game data missing: expected rom/app/PCSG00351 and rom/patch/PCSG00351."
[ -x build/full/nova ] || fail "build/full/nova is not built. Run ./start.sh --build in a terminal first."
[ -f out/app.env ] && . ./out/app.env
if [ "\${NOVA_DEBUG:-0}" != 0 ]; then export NOVA_HEAPLOG="\${NOVA_HEAPLOG:-1}"; fi
mkdir -p out/logs
log="out/logs/nova-\$(date +%Y%m%d-%H%M%S).log"
ls -1t out/logs/nova-*.log 2>/dev/null | tail -n +20 | while read -r old; do rm -f "\$old"; done
# exec through the symlink in the bundle, so the game process is the app (one Dock icon, app menu name)
exec "\$here/nova-bin" "\$@" >>"\$log" 2>&1
EOF
chmod +x "$app/Contents/MacOS/Nova"
# Not "nova": APFS is case-insensitive by default, so it would be the launcher itself (and writing the
# launcher after the link would write through it into build/full/nova).
ln -s "$repo/build/full/nova" "$app/Contents/MacOS/nova-bin"

icon=
src=rom/app/PCSG00351/sce_sys/icon0.png
if [ -f "$src" ]; then
    set_=build/Nova.iconset
    rm -rf "$set_"; mkdir -p "$set_"
    for s in 16 32 128 256 512; do
        sips -z $s $s "$src" --out "$set_/icon_${s}x${s}.png" >/dev/null
        d=$((s * 2))
        sips -z $d $d "$src" --out "$set_/icon_${s}x${s}@2x.png" >/dev/null
    done
    iconutil -c icns "$set_" -o "$app/Contents/Resources/Nova.icns" && icon=Nova
    rm -rf "$set_"
fi

cat > "$app/Contents/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleName</key>               <string>Nova</string>
    <key>CFBundleDisplayName</key>        <string>Nova</string>
    <key>CFBundleIdentifier</key>         <string>local.nova-recomp.launcher</string>
    <key>CFBundleExecutable</key>         <string>Nova</string>
    <key>CFBundlePackageType</key>        <string>APPL</string>
    <key>CFBundleVersion</key>            <string>1</string>
    <key>CFBundleShortVersionString</key> <string>0.1</string>
    <key>CFBundleIconFile</key>           <string>$icon</string>
    <key>LSMinimumSystemVersion</key>     <string>13.0</string>
    <key>LSApplicationCategoryType</key>  <string>public.app-category.games</string>
    <key>NSHighResolutionCapable</key>    <true/>
    <key>NSSupportsAutomaticGraphicsSwitching</key> <true/>
</dict>
</plist>
EOF

echo "make_app.sh: wrote $app${icon:+ (icon from $src)}"
