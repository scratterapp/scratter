#!/bin/sh
# Builds the icons in icons/ from the logo (needs ImageMagick): sh packaging/linux/make-icons.sh
set -eu
here=$(dirname "$0")
logo="$here/../../docs/assets/scratter-logo.png"
if command -v magick >/dev/null 2>&1; then convert="magick"; else convert="convert"; fi
mkdir -p "$here/icons"
for size in 16 22 24 32 48 64 128 256; do
    # -strip drops timestamps, so reruns give the same bytes.
    "$convert" "$logo" -filter Lanczos -resize "${size}x${size}" -strip \
        "$here/icons/${size}.png"
done
