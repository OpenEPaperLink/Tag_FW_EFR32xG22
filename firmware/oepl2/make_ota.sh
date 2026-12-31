#!/bin/bash
# Make the OEPL2 over-the-air update file from a built firmware.s37.
#
# The file is a GBL file for the Gecko bootloader, LZMA compressed, exactly as
# build_all.sh makes Steven's OEPL1 OTA files (commander gbl create), except
# for the metadata: instead of fwid.bin it carries the OEPL2 marker
# `OEPL2-FW/<build>/<version>\0` (OEPL2_Protocol spec/10), which the
# coordinator and the tag (oepl2_ota.c) look for. GBL keeps the metadata
# uncompressed, so the marker can be found in the file as it is.
#
# Name: oepl2-<chip>-<build>-<VERSION>.bin (spec/10 "File names").
# Usage: oepl2/make_ota.sh [firmware.s37] [output dir]   (needs commander in PATH)
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
S37=${1:-$HERE/../firmware.s37}
OUT=${2:-$HERE/../../ota_files}
CHIP=$(sed -n 's/^#define OEPL2_CHIP  *"\(.*\)"/\1/p' "$HERE/oepl2_ident.h")
BUILD=$(sed -n 's/^#define OEPL2_BUILD  *"\(.*\)"/\1/p' "$HERE/oepl2_ident.h")
VER=$(sed -n 's/^#define OEPL2_FW_VERSION  *0x\([0-9A-Fa-f]*\)/\1/p' "$HERE/oepl2_ident.h" | tr a-f A-F)
mkdir -p "$OUT"
META=$(mktemp)
printf 'OEPL2-FW/%s/%s\0' "$BUILD" "$VER" > "$META"
commander gbl create "$OUT/oepl2-$CHIP-$BUILD-$VER.bin" --app "$S37" --compress lzma --metadata "$META"
rm -f "$META"
echo "$OUT/oepl2-$CHIP-$BUILD-$VER.bin"
