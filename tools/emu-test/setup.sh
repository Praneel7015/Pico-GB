#!/bin/sh
# Fetch and build the dual-core RP2040 emulator used by run-picogb.ts.
#  - rp2040js with core-1 support: wokwi/rp2040js PR #112 (mingpepe/rp2040js, branch core1)
#  - plus rp2040js-spi-dma.patch: SPI DMA requests, backported from upstream rp2040js
#  - dmg-acid2.gb: MIT-licensed Game Boy PPU test ROM by Matt Currie
set -e
cd "$(dirname "$0")"
if [ ! -d rp2040js-core1 ]; then
  git clone https://github.com/mingpepe/rp2040js.git rp2040js-core1
  git -C rp2040js-core1 checkout 23bf9d337b9dbbc69fa22b0689f3736553c902b3
  git -C rp2040js-core1 apply ../rp2040js-spi-dma.patch
fi
(cd rp2040js-core1 && npm install && npm run build)
npm install
[ -f dmg-acid2.gb ] || curl -L -o dmg-acid2.gb \
  https://github.com/mattcurrie/dmg-acid2/releases/download/v1.0/dmg-acid2.gb
