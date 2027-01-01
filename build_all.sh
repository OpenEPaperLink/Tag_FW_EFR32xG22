#!/bin/bash

# Build bootloaders
cd bootloader
source build_bootloaders.sh || { echo "Error generating bootloader variants"; exit 1; }
cd ..

# Build firmware
cd firmware
source build_firmware.sh || { echo "Error building firmware"; exit 1; }
cd ..

THIS_VER=$(cat firmware/EFR32xG22_OEPL.slcp | sed 's/\r$//' | awk '/SL_APPLICATION_VERSION/ {gsub(/'"'"'|"|\}|\s/, "", $5);print $5}')

# Assemble bootloader + firmware all-in-one images to flash to stock device
mkdir -p ./full_binaries/v$THIS_VER
for filename in bootloader/variant_binaries/*.s37; do
  commander convert -o ./full_binaries/v$THIS_VER/$(basename "$filename" .s37)_FULL_v$THIS_VER.s37 $filename firmware/firmware.s37 || exit 1
done

mkdir -p ./ota_files
THIS_EDITION=$(cat firmware/fwid.bin)
commander gbl create ./ota_files/upgrade_"$THIS_EDITION"_v"$THIS_VER".ota.bin --app firmware/firmware.s37 --compress lzma --metadata firmware/fwid.bin || exit 1

# OEPL2 (optional for the release): the OEPL2 update file, named and marked as
# OEPL2 coordinators look for it (OEPL2_Protocol spec/10), and its manifest
./firmware/oepl2/make_ota.sh firmware/firmware.s37 ./ota_files || exit 1
python3 ./firmware/oepl2/make_manifest.py ./ota_files/oepl2-*.bin > ./ota_files/manifest.json || exit 1
