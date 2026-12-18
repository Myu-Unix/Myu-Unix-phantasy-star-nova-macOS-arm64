#!/bin/sh
# Build the English text overlay (menus, dialogue, names, UI art) from your own copy of the game, with the English
# localization of the aggc01/phantasy-star-nova-recomp fork (packs/PCSG00351/english; RESEARCH.md §38).
#
#   git clone --depth 1 -b psnova https://github.com/aggc01/phantasy-star-nova-recomp <fork>
#   tools/localize_en.sh <fork> [--font F]
#
# Writes out/lang/en/NOVA_FileList_Vita_patch.cpk, which the VFS (hle_io.c) serves in place of the update's archive
# (NOVA_LANG=original plays the game's own files again). rom/ is only read. Works from an unmodified 1.05 update or
# from an Arks-Layer fan-translated one: the fan translation is removed first (the fork's text/fan_restore.py).
# The movies are left as they are (the fork's movie step, build_movies.py, is not run).
# Needs in venv/: pillow numpy opencv-python-headless (UI art inpainting).
set -e
cd "$(dirname "$0")/.."
[ -n "$1" ] || { echo "usage: tools/localize_en.sh <fork checkout> [--font F]" >&2; exit 2; }
E="$1/packs/PCSG00351/english"; shift
FONT="$E/fonts/NotoSans-ExtraCondensedMedium.ttf"
[ "$1" = "--font" ] && FONT="$2"
PY=venv/bin/python
BASE=rom/app/PCSG00351/NOVA_FileList_Vita.cpk
PATCH=rom/patch/PCSG00351/NOVA_FileList_Vita_patch.cpk
OUT=out/lang/en/NOVA_FileList_Vita_patch.cpk
WORK=out/lang/.work
# the unmodified 1.05 update archive (the fork's localize.py, ORIGINALS)
PATCH_SHA=ddd82122dd8cb6436566266879251b85c0b41cd758791bfd4f1e16239d9f9ba9

[ -f "$E/build_text.py" ] || { echo "localize_en: $E/build_text.py not found (is $E the fork's English pack?)" >&2; exit 1; }
[ -f "$FONT" ] || { echo "localize_en: font not found: $FONT" >&2; exit 1; }
$PY -c 'import PIL, numpy, cv2' 2>/dev/null || {
    echo "localize_en: run: venv/bin/python -m pip install pillow numpy opencv-python-headless" >&2; exit 1; }

# build_text.py wants Windows' Segoe UI Bold for one fallback drawing path: give it a macOS bold font in its place
mkdir -p "$WORK/winfonts/Fonts"
for f in "/System/Library/Fonts/Supplemental/Arial Bold.ttf" "/Library/Fonts/Arial Bold.ttf"; do
    [ -f "$f" ] && { ln -sf "$f" "$WORK/winfonts/Fonts/segoeuib.ttf"; break; }
done
[ -e "$WORK/winfonts/Fonts/segoeuib.ttf" ] || { echo "localize_en: no Arial Bold to stand in for Segoe UI Bold" >&2; exit 1; }

echo "Checking the update archive..."
UPDATE=$PATCH
if [ "$(shasum -a 256 "$PATCH" | cut -d' ' -f1)" != $PATCH_SHA ]; then
    echo "The update archive is not the original 1.05 one (a fan translation): removing the fan translation first"
    $PY -I -B "$E/text/fan_restore.py" "$PATCH" "$BASE" "$WORK/NOVA_FileList_Vita_patch.cpk"
    UPDATE="$WORK/NOVA_FileList_Vita_patch.cpk"
    ALLOW=--allow-missing-textures
fi
echo "Building the English menus, dialogue and UI art (font: $(basename "$FONT"))..."
WINDIR="$PWD/$WORK/winfonts" $PY -I -B "$E/build_text.py" "$BASE" "$UPDATE" "$OUT" --font "$FONT" $ALLOW
rm -rf "$WORK"
echo "English overlay ready: $OUT (NOVA_LANG=original for the game's own text)"
