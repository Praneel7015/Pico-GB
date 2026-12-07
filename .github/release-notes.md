Game Boy and Game Boy Color for the Pico-GB handheld with a 1.8" ST7735 display, plus the SD-card boot loader that runs every game on the handheld (Game Boy, NES, Master System, ZX Spectrum, Doom).

| File | What it is |
|---|---|
| `handheld_loader.uf2` | the SD-card boot loader: flash it once with BOOTSEL |
| `GameBoy.uf2` | Game Boy / Color for the boot loader: copy it to the SD card |
| `Pico-GB-ST7735.uf2` | Game Boy / Color on its own, without the boot loader (flash with BOOTSEL) |

**Getting started (SD card):**
1. Flash `handheld_loader.uf2` once: hold BOOTSEL, plug in USB, drop the file on the RPI-RP2 drive.
2. Copy `GameBoy.uf2` and your `.gb`/`.gbc` ROMs to the root folder of a FAT32 SD card. Add the other systems' files from their releases: [NES](https://github.com/Praneel7015/PicoSystem_InfoNes/releases/latest), [Master System / Game Gear](https://github.com/Praneel7015/pico-smsplus/releases/latest), [ZX Spectrum](https://github.com/Praneel7015/zx2040/releases/latest), [Doom](https://github.com/Praneel7015/rp2040-doom/releases/latest).
3. Switch on while holding SELECT, choose a game, press A.

Wiring, controls and saves: [README](https://github.com/Praneel7015/Pico-GB#readme) and [loader/README.md](https://github.com/Praneel7015/Pico-GB/blob/master/loader/README.md). Building it yourself: `.github/scripts/build-handheld.sh` does exactly what this release did.

No games are included: bring your own ROMs.

Built by GitHub Actions from this tag. Tested on an RP2040 emulator with a model of the display; not yet on real hardware, so please report problems in the issues. Written with the help of an AI assistant (Anthropic's Claude).
