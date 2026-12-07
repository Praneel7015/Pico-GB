#!/usr/bin/env bash
# Builds the release files into $1 (default dist/). Needs PICO_SDK_PATH and
# arm-none-eabi-gcc on the PATH; used by .github/workflows/handheld.yml and
# works the same on a PC.
set -euo pipefail
out=$(realpath -m "${1:-dist}")
b=build-ci
mkdir -p "$out"
gen=(); command -v ninja >/dev/null && gen=(-G Ninja)

# SD-card boot loader
cmake -S loader -B $b/loader "${gen[@]}" -DPICO_BOARD=pico -DCMAKE_BUILD_TYPE=Release
cmake --build $b/loader
cp $b/loader/handheld_loader.uf2 "$out/handheld_loader.uf2"

# Game Boy / Color for the boot loader (GameBoy.uf2 on the card)
cmake -S . -B $b/app "${gen[@]}" -DPICO_BOARD=pico -DCMAKE_BUILD_TYPE=Release -DUSE_ST7735=ON -DHANDHELD_APP=ON
cmake --build $b/app
cp $b/app/RP2040_GB.uf2 "$out/GameBoy.uf2"

# Game Boy / Color on its own, without the boot loader
cmake -S . -B $b/st "${gen[@]}" -DPICO_BOARD=pico -DCMAKE_BUILD_TYPE=Release -DUSE_ST7735=ON
cmake --build $b/st
cp $b/st/RP2040_GB.uf2 "$out/Pico-GB-ST7735.uf2"

ls -l "$out"
