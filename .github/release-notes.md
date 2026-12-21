Game Boy and Game Boy Color for the Pico-GB handheld with a 1.8" ST7735 display, plus the SD-card boot loader that runs every game on the handheld (Game Boy, NES, Master System, ZX Spectrum, Doom).

**New in this release:** the picture is the right way up with the display module's SD slot on top; colours are in RGB order (on BGR panels yellow shows as cyan: build with `-DST7735_MADCTL=0x68`); the boot loader shows its game list at every power-on (no more holding SELECT); fixed: the Game Boy couldn't read some SD cards (its SD clock ran 2.1x too fast, at 26.6 MHz), which emptied its ROM list ("Can't load this ROM") and lost saves.

| File | What it is |
|---|---|
| `handheld_loader.uf2` | the SD-card boot loader: flash it once with BOOTSEL |
| `GameBoy.uf2` | Game Boy / Color for the boot loader: copy it to the SD card |
| `Pico-GB-ST7735.uf2` | Game Boy / Color on its own, without the boot loader (flash with BOOTSEL) |

**Getting started (SD card):**
1. Flash `handheld_loader.uf2` once: hold BOOTSEL, plug in USB, drop the file on the RPI-RP2 drive.
2. Copy `GameBoy.uf2` and your `.gb`/`.gbc` ROMs to the root folder of a FAT32 SD card. Add the other systems' files from their releases: [NES](https://github.com/Praneel7015/PicoSystem_InfoNes/releases/latest), [Master System / Game Gear](https://github.com/Praneel7015/pico-smsplus/releases/latest), [ZX Spectrum](https://github.com/Praneel7015/zx2040/releases/latest), [Doom](https://github.com/Praneel7015/rp2040-doom/releases/latest).
3. Switch on, choose a game from the list, press A.

Wiring, controls and saves: [README](https://github.com/Praneel7015/Pico-GB#readme) and [loader/README.md](https://github.com/Praneel7015/Pico-GB/blob/master/loader/README.md). Building it yourself: `.github/scripts/build-handheld.sh` does exactly what this release did.

No games are included: bring your own ROMs.

Built by GitHub Actions from this tag. Tested on real hardware (a Raspberry Pi Pico on a breadboard with the red 1.8" ST7735 module (microSD slot on the back) and a 2 GB card): the boot loader, Game Boy and Game Boy Color games, and save files written to the card. Please report problems in the issues. Written with the help of an AI assistant (Anthropic's Claude).
