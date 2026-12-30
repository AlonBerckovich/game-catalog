#!/bin/sh
# Regenerates firmware/main/fonts/*.c (Heebo, SIL OFL 1.1) for the kiosk UI.
# Needs: npm i lv_font_conv @fontsource/heebo   (run from that npm folder)
#        pip install fonttools brotli            (the package ships woff2 only)
# Usage: sh make_fonts.sh <path to lvgl> <output folder>
set -e
LVGL="$1"; OUT="$2"
F=node_modules/@fontsource/heebo/files
ICONS="$LVGL/scripts/built_in_font/FontAwesome5-Solid+Brands+Regular.woff"
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
for w in 500 700; do for s in latin hebrew; do
    fonttools ttLib.woff2 decompress -o "$TMP/$s-$w.ttf" "$F/heebo-$s-$w-normal.woff2"
done; done
gen() { # name size weight latin-range hebrew-range [icon-range]
    npx lv_font_conv --size "$2" --bpp 4 --format lvgl --no-compress --lv-include lvgl.h \
        --font "$TMP/latin-$3.ttf" -r "$4" \
        --font "$TMP/hebrew-$3.ttf" -r "$5" \
        ${6:+--font "$ICONS" -r "$6"} \
        --lv-font-name "$1" -o "$OUT/$1.c"
}
ALL=0x20-0x7E,0xB7,0xD7
HEB=0x5D0-0x5EA,0x20AA
ICO=0xF002,0xF00D,0xF00E,0xF021,0xF02B,0xF077,0xF078,0xF0DC,0xF55A
gen gd_font_14 14 500 $ALL $HEB
gen gd_font_16 16 500 $ALL $HEB $ICO
gen gd_font_20 20 700 $ALL $HEB $ICO
gen gd_font_24 24 700 $ALL $HEB $ICO
gen gd_font_32 32 700 $ALL $HEB
gen gd_font_48 48 700 0x20,0x2C,0x2D,0x30-0x39,0x3F $HEB
