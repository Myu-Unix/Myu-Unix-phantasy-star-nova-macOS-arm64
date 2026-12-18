#!/bin/sh
# SceJpegUser HLE test (runtime/hle_jpeg.c). Needs Homebrew FFmpeg (library and CLI); no game data.
# Makes test JPEGs (4:4:4, 4:2:2, 4:2:0, grayscale, odd sizes, a downscale mode), decodes them through
# the HLE the way the game's loader does, and compares with FFmpeg: the YCbCr planes exactly, RGB within a tolerance.
set -e
cd "$(dirname "$0")/../.."
T=build/tests/jpeg
mkdir -p $T
clang -std=c11 -O1 -Wall -Wno-unused-function -Wno-nullability-completeness -Irecomp/runtime -I/opt/homebrew/include \
    -o $T/jpeg_test recomp/tests/jpeg_test.c recomp/runtime/hle_jpeg.c -L/opt/homebrew/lib -lavcodec -lavutil
fails=0
# name  size  pix_fmt  decode-mode  lowres  expected-size
while read -r name size pf mode lowres exp; do
    w=${exp%x*}; h=${exp#*x}
    if [ "$pf" = gray ]; then   # FFmpeg's mjpeg encoder writes gray as 4:4:4; sips writes 1 component
        ffmpeg -v error -y -f lavfi -i "testsrc2=size=$size:duration=1" -frames:v 1 -pix_fmt gray "$T/$name.png"
        sips -s format jpeg "$T/$name.png" --out "$T/$name.jpg" > /dev/null
        yuvfmt=yuvj444p         # the HLE reports grayscale as 4:4:4 with Cb = Cr = 0x80
    else
        ffmpeg -v error -y -f lavfi -i "testsrc2=size=$size:duration=1" -frames:v 1 -pix_fmt "$pf" -q:v 2 "$T/$name.jpg"
        yuvfmt=$pf
    fi
    ffmpeg -v error -y -lowres "$lowres" -i "$T/$name.jpg" -pix_fmt bgra -f rawvideo "$T/$name.bgra"
    ffmpeg -v error -y -lowres "$lowres" -i "$T/$name.jpg" -pix_fmt "$yuvfmt" -f rawvideo "$T/$name.yuv"
    $T/jpeg_test "$T/$name.jpg" "$T/$name.bgra" "$w" "$h" "$mode" "$T/$name.yuv" || fails=$((fails + 1))
done <<EOF
y444   256x128  yuvj444p  0     0  256x128
y422   320x240  yuvj422p  0     0  320x240
y420   512x256  yuvj420p  3     0  512x256
odd    334x178  yuvj420p  3     0  334x178
gray   200x100  gray      0     0  200x100
half   640x480  yuvj420p  0x10  1  320x240
eighth 334x178  yuvj420p  0x43  3  42x23
EOF
[ $fails = 0 ] && echo "PASS: SceJpeg HLE" || { echo "FAIL: SceJpeg HLE ($fails)"; exit 1; }
