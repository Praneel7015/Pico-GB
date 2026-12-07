# SD-card boot loader for the Pico handheld

A small boot loader (16 KB) that lets one Pico run several games: Game Boy
(this repository), NES ([Praneel7015/PicoSystem_InfoNes](https://github.com/Praneel7015/PicoSystem_InfoNes),
branch `st7735`), Master System / Game Gear
([Praneel7015/pico-smsplus](https://github.com/Praneel7015/pico-smsplus),
branch `st7735`), ZX Spectrum
([Praneel7015/zx2040](https://github.com/Praneel7015/zx2040), branch
`st7735`), Doom ([Praneel7015/rp2040-doom](https://github.com/Praneel7015/rp2040-doom),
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
   example `Game Boy.uf2`, `NES.uf2`, `SMS.uf2`, `ZX.uf2` and `Doom.uf2`
   (long names are fine), and your ROMs (`.gb`, `.gbc`, `.nes`, `.sms`,
   `.gg`, `.sg`, `.z80`).
3. Switch on while holding **SELECT**. Choose a game with the D-pad and press
   **A**. The loader only rewrites the flash sectors that differ, so going back
   to the game that is already installed is quick.

| When | What happens |
|---|---|
| Switched on | the installed game starts at once |
| Switched on holding SELECT | the game list |
| The game asks for it | the game list (Game Boy: SELECT in the ROM list; NES, Master System, ZX Spectrum: hold SELECT+START 2 s; Doom: Quit Game in the menu) |
| No game installed | the game list |

In the list: **A** installs and starts the selected file, **B** starts the
installed game as it is, **START** reads the card again.

ROMs are in the same list. Choosing one installs its emulator (quick if it
is already installed), copies the ROM to flash and starts the game without
the emulator's own menu. The emulator files must be called `Game Boy.uf2`
(or `GAMEBOY.UF2`) for `.gb`/`.gbc`, `NES.uf2` for `.nes` and `SMS.uf2` (or
`Master System.uf2`) for `.sms`/`.gg`/`.sg` and `ZX.uf2` (or `ZX
Spectrum.uf2`) for `.z80` (48K snapshots).

## Saved games

They are kept on the SD card, so switching games doesn't lose them:

* **Game Boy:** `<ROM TITLE>` files in the root folder (Pico-GB's own
  format). The game's save is copied to the card 1 to 5 seconds after the
  game writes it, and on SELECT+START.
* **NES:** `<ROM file name>.sav` next to the ROM, for games with
  battery-backed save RAM; written about a second after the game stops
  writing to it (at most every 5 s, at the latest after 10 s), and when you
  quit with SELECT+START (hold 2 s). It goes to `<name>.sav.tmp` first and
  then replaces the old file, so a power cut while saving keeps a copy.
* **Master System / Game Gear:** `<ROM file name>.sav` next to the ROM,
  the same way.
* **ZX Spectrum:** none: Spectrum games had no save memory (like on the
  real machine, a game restarts when you start it again).
* **Doom:** `SAVES/<WAD>/SLOT0.DSG` to `SLOT5.DSG`, written every time you
  save. Doom also keeps them in flash after its WAD (that is where it loads
  them from); at start-up it copies saves the flash lost back from the card.
  See the Doom port's README for the details.

Back the card up now and then: it holds the only copy of saves the flash has
lost.

## Flash layout

```
0x10000000  boot2 + loader       16 KB
0x10004000  game (vector table first, no boot2), then its data
            e.g. Doom: code to 0x10044000, then the WAD, then saved games
            e.g. Game Boy: code, then from 0x10100000 the ROM
            e.g. NES, Master System, ZX Spectrum: code, then from 0x10080000 the ROM
end of flash
```

A game for the loader is linked to start at 0x10004000 without its own boot2.
`cmake/handheld_app.cmake` does that for any pico-sdk program:

```cmake
include(path/to/loader/cmake/handheld_app.cmake)
handheld_app(my_game)                           # runs from flash
handheld_app(my_game COPY_TO_RAM)               # copy_to_ram binaries
handheld_app(my_game DATA_START 0x10044000)     # fail the link if the code
                                                # would run into data there
```

To send the player back to the list, include `handheld_boot.h` and call
`handheld_return_to_menu()`.

When the loader starts a ROM, it sets watchdog scratch registers 2 and 3 to
`HH_APP_PLAY` and `~HH_APP_PLAY` before rebooting (the ROM is at the
emulator's fixed address: Game Boy 0x10100000, NES, Sega and ZX Spectrum 0x10080000); the app calls
`handheld_take_play_request()` once at start-up to find out (and clear it).

Other Doom WADs and mods (Ultimate Doom, Doom II, small vanilla community
WADs) are packed with `tools/handheld/doom_wad.py` in the Doom repository,
which also checks they can run; see "Other WADs and mods" in its
`README-st7735.md`. They need a board with more than 2 MB of flash, and
levels about the size of id's own (the RP2040 has about 56 KB for a level,
which Freedoom's levels already exceed).

To put a game and its data (such as a WAD) into one file for the card:

```bash
python3 tools/make_game_uf2.py Doom.uf2 doom_tiny_st7735_loader.uf2 doom1.whx@0x10044000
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
* A game must fit in the flash: 2 MB on a standard Pico, up to 16 MB on
  other RP2040 boards (the loader reads the flash size from the chip). It
  checks every block's address and refuses files that don't fit or would
  overwrite it.
