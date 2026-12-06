# Emulator test bench

Runs the real Pico-GB firmware (`.uf2`) on a dual-core RP2040 emulator, with
a model of the ST7735 panel attached to SPI0, and saves what the panel would
show.

* **Emulator:** [rp2040js](https://github.com/wokwi/rp2040js) with core-1
  support ([PR #112](https://github.com/wokwi/rp2040js/pull/112)), plus
  `rp2040js-spi-dma.patch` (SPI DMA requests, backported from upstream).
* **Time** is emulated CPU cycles at Pico-GB's 266 MHz, so SDK timers, DMA,
  PIO (I2S audio) and the SPI bit rate run at hardware speed relative to the
  code. Instruction timing is approximate: flash cache misses are not modelled.
* **ST7735 model:** decodes CASET/RASET/RAMWR/MADCTL/COLMOD into a 160x128
  framebuffer and samples D/C on the last bit of each word, as the panel does.
* **Bus checker:** reports D/C or CS changing while a word is still shifting
  out, data with CS high, commands sent as 16-bit words, and RAMWR before
  SLPOUT/DISPON.
* **Board:** no SD card (the menu finds no files); START is held, so the
  firmware boots the ROM placed in flash at +1 MiB.

## Use
```sh
./setup.sh      # clones and builds the emulator, fetches dmg-acid2.gb
npx tsx run-picogb.ts ../../build/RP2040_GB.uf2 ../../build/RP2040_GB.elf dmg-acid2.gb out 10
```
`arm-none-eabi-nm` must be on `PATH`, or set `NM=/path/to/arm-none-eabi-nm`.
The ELF is used to attribute core-0 time to `lcd_draw_line` and `i2s_dma_write`.

Output: `out/frame*.png` (3x scale) and `out/report.json`: frame times, the
SPI clock the firmware really programmed, MADCTL/COLMOD, protocol errors, and
per frame how long core 0 waited on the LCD and on audio.

`node montage.js out.png a.png b.png ...` puts screenshots side by side.

dmg-acid2 is by Matt Currie (MIT): https://github.com/mattcurrie/dmg-acid2

## Exit/relaunch and fault tests
* `EXIT_AT=8 [EXIT_REPEAT=n]`: at panel frame 8, press SELECT+START (Pico-GB's
  "back to menu") and let the menu relaunch the game. The harness models the
  PSM so `multicore_reset_core1()` really resets core 1 (stock rp2040js
  leaves PSM unimplemented).
* `INJECT_STALE=1`: latch a stale line-DMA completion at the core-1 reset, as
  RP2040-E13 or an unlucky reset can.
* A stall detector prints both cores' PCs if no frame arrives for 300 ms of
  emulated time.
* `ALLPNG=1` saves every frame.
* `KEYS="45:A:3,110:DOWN:3,200:START:3"`: press buttons from a panel frame for
  a number of frames (`A+RIGHT` for several). START, held to boot the ROM, is
  let go after frame 2.
* `PROFILE=380-480 [PROFILE_PCS=1]`: sample core 0's PC during those panel
  frames and print the top functions; `PROFILE_PCS` also writes `pcs.txt` for
  `arm-none-eabi-addr2line`.

Each log line and `report.json` also count emulated Game Boy frames (calls to
`i2s_dma_write`), so frame skipping doesn't hide slowdowns: `game_speed_pct` is
Game Boy frames per second against 59.73. It includes boot time, so it is only
meaningful for long runs.
