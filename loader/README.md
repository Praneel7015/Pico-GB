# SD-card boot loader for the Pico handheld

A small boot loader (14 KB) that lets one Pico run several games: Game Boy
(this repository), Doom ([Praneel7015/rp2040-doom](https://github.com/Praneel7015/rp2040-doom),
branch `st7735`) and anything else built for it. Each game is a `.uf2` file on
the SD card in the display module's slot. The loader copies the one you choose
into flash and starts it.

Written with the help of an AI assistant (Anthropic's Claude). The idea, a
loader in the first 16 KB with apps linked behind it, comes from
[pondahai/rp2040-retro-loader](https://github.com/pondahai/rp2040-retro-loader);
this is a separate implementation under the MIT licence.

## Using it

1. Flash `handheld_loader.uf2` once: hold BOOTSEL, plug in USB, drop the file
   on the RPI-RP2 drive.
2. Copy the game files to the root folder of a FAT16 or FAT32 SD card, for
   example `Game Boy.uf2` and `Doom.uf2` (long names are fine).
3. Switch on while holding **SELECT**. Choose a game with the D-pad and press
   **A**. The loader only rewrites the flash sectors that differ, so going back
   to the game that is already installed is quick.

| When | What happens |
|---|---|
| Switched on | the installed game starts at once |
| Switched on holding SELECT | the game list |
| The game asks for it | the game list (Game Boy: SELECT in the ROM list; Doom: Quit Game) |
| No game installed | the game list |

In the list: **A** installs and starts the selected file, **B** starts the
installed game as it is, **START** reads the card again.

The loader never writes its own 16 KB, so a bad or wrong file cannot break it:
switch on holding SELECT and choose another.

Game Boy ROMs still go on the card as before (`.gb` / `.gbc`); Pico-GB copies
the chosen ROM to flash itself, from 1 MB onwards.

## Flash layout

```
0x10000000  boot2 + loader       16 KB
0x10004000  game (vector table first, no boot2), then its data
            e.g. Doom: code to 0x10042000, then the WAD, then saved games
end of flash
```

A game for the loader is linked to start at 0x10004000 without its own boot2.
`cmake/handheld_app.cmake` does that for any pico-sdk program:

```cmake
include(path/to/loader/cmake/handheld_app.cmake)
handheld_app(my_game)                           # runs from flash
handheld_app(my_game COPY_TO_RAM)               # copy_to_ram binaries
handheld_app(my_game DATA_START 0x10042000)     # fail the link if the code
                                                # would run into data there
```

To send the player back to the list, include `handheld_boot.h` and call
`handheld_return_to_menu()`.

To put a game and its data (such as a WAD) into one file for the card:

```bash
python3 tools/make_game_uf2.py Doom.uf2 doom_tiny_st7735_loader.uf2 doom1.whx@0x10042000
```

## Building

```bash
cmake -S loader -B build-loader -DPICO_BOARD=pico -DPICO_SDK_PATH=/path/to/pico-sdk
cmake --build build-loader          # build-loader/handheld_loader.uf2
```

The build fails if the loader grows past 16 KB. The display settings are the
same as the Game Boy build's: `-DST7735_MADCTL=0x68` and so on.

The Game Boy build for the loader:

```bash
cmake -S . -B build-app -DUSE_ST7735=ON -DHANDHELD_APP=ON
cmake --build build-app             # build-app/RP2040_GB.uf2 -> "Game Boy.uf2" on the card
```

## Wiring

The same as the games: display on SPI0 (GP17-22), the module's SD slot on
SPI1 (MISO GP12, CS GP13, SCK GP14, MOSI GP15), buttons on GP2-GP9. See the
wiring section of the main README.

## Limits

* RP2040 only for now (the Pico 2 needs a different boot block).
* SD cards: SDHC/SDXC and old SDSC, FAT16 or FAT32 (exFAT is not supported:
  format cards over 32 GB as FAT32). Files in the root folder only, up to 64.
* A game must fit in the flash: 2 MB on a standard Pico. The loader checks
  every block's address and refuses files that don't fit or would overwrite
  it.
