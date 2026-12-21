# Pico-GB for the 1.8" ST7735 display, with Game Boy Color

This fork of [YouMakeTech/Pico-GB](https://github.com/YouMakeTech/Pico-GB) adds a driver for the cheap and common **1.8" 128x160 ST7735 SPI display**, as an alternative to the 2.2" ILI9225 the original build uses, and **Game Boy Color support** on a regular Raspberry Pi Pico. Everything else (buttons, SD card, I2S sound, menu, palettes) is unchanged, and the ILI9225 build still works.

> **AI assistance:** the ST7735 driver, the scaling code, the emulator test bench and this documentation were written with the help of an AI assistant (Anthropic's Claude), then checked by building them, running the firmware on an RP2040 emulator, and an independent AI review. Test it on your own hardware before relying on it, and please report problems in the issues.

## Download

Ready-made files are on the [releases page](https://github.com/Praneel7015/Pico-GB/releases/latest):
`handheld_loader.uf2` (the SD boot loader, flashed once), `GameBoy.uf2` (for
the SD card) and `Pico-GB-ST7735.uf2` (Game Boy on its own). The other
systems' files are in their own releases (see the table below). Every push
is built by GitHub Actions (`.github/workflows/handheld.yml`), and a tag like
`st7735-v1.2` publishes a release; `PICO_SDK_PATH=/path/to/pico-sdk
.github/scripts/build-handheld.sh` builds the same files on a PC.

## What's new
* **ST7735 driver** (`src/mk_st7735.c`), drop-in for the existing `mk_ili9225_*` calls.
* **No cropping.** The Game Boy picture is 160x144 and the panel is 160x128. The default *fit* mode scales it by 8/9 both ways to 143x128 and keeps the aspect ratio, with bars on the sides. Every ninth line and column is blended with its neighbour instead of dropped, so thin details (text) stay visible.
* **Bar colour and scaling mode** are build options.
* **Faster display path.** Each line goes into a 24-line ring buffer and DMA sends it to the panel in the background. There's one draw window per frame instead of three commands per line, so the emulator core no longer waits on the SPI bus line by line.
* **SPI clock fixed.** Upstream overclocks to 266 MHz but tells the SDK the peripheral clock is 125 MHz, so its "30 MHz" SPI really ran at 44.3 MHz. The ST7735 build sets the divider directly: 22.2 MHz by default, which still keeps full speed. The ST7735 datasheet rates the bus at 15 MHz; most modules run well above that, and `ST7735_SPI_DIV=18` gives an in-spec 14.8 MHz at about 50 fps.
* **Backlight:** GP22 drives the BL pin directly. If your screen is dim, connect BL to 3V3 instead.
* **Game Boy Color games** (`.gbc`), using the colour extension of Peanut-GB by froggestspirit, as packaged in [tobigun/Pico-GB](https://github.com/tobigun/Pico-GB). See [Game Boy Color](#game-boy-color) below.
* **Faster emulation:** ROM reads, including every instruction fetch, skip the read callback (about 6% faster on Color games).
* **Automatic frame skip:** if emulation falls behind (heavy double-speed scenes in some Color games), only every other frame is drawn until it catches up. Game speed and sound are kept. SELECT+A is still fast-forward.
* **ROM loader fixes:** ROMs too big for the flash are refused instead of overwriting the firmware, the flash read-back check works, and the menu and loader no longer overflow the 4 KiB stack.
* **SD-card boot loader** (`loader/`): keep several games on the SD card (this Game Boy emulator, Doom, ...) and pick one from the list shown at power-on. Its list includes the `.gb`/`.gbc` ROMs, which start straight away. Build with `-DHANDHELD_APP=ON` to get the Game Boy `.uf2` for it. See [loader/README.md](loader/README.md).
* **Auto-save:** when a game saves (writes its battery RAM), the save is copied to the SD card 1 to 5 seconds later, so switching off or changing games a few seconds after saving doesn't lose it. (Upstream only saved on SELECT+START, which still works.) The sound pauses for a moment while the card is written.
* **Other emulators and Doom** for the same handheld live in their own forks and go on the SD card next to this one (see the table below and [loader/README.md](loader/README.md)).
* **Emulator test bench** (`tools/emu-test/`): runs the real firmware on a dual-core RP2040 emulator with a model of the ST7735, checks the SPI protocol, and saves screenshots.

### Everything the handheld runs

| System | File on the card | Games | Saves on the SD card | Repository (branch `st7735`) | Licence |
|---|---|---|---|---|---|
| Game Boy / Color | `Game Boy.uf2` | `.gb` `.gbc` | yes | this one | MIT |
| NES | `NES.uf2` | `.nes` (mappers InfoNES supports) | yes (battery saves) | [Praneel7015/PicoSystem_InfoNes](https://github.com/Praneel7015/PicoSystem_InfoNes) | GPL-3 |
| Master System / Game Gear / SG-1000 | `SMS.uf2` | `.sms` `.gg` `.sg` | yes (battery saves) | [Praneel7015/pico-smsplus](https://github.com/Praneel7015/pico-smsplus) | GPL-3 |
| ZX Spectrum 48K | `ZX.uf2` | `.z80` snapshots | no (the machine had none) | [Praneel7015/zx2040](https://github.com/Praneel7015/zx2040) | MIT |
| Doom | `Doom.uf2` (one per WAD) | shareware Doom; the full games and small vanilla mods on boards with more flash (Freedoom's levels are too big for the RAM) | yes (6 slots per WAD) | [Praneel7015/rp2040-doom](https://github.com/Praneel7015/rp2040-doom) | GPL-2 |

Bring your own games: the repositories include no commercial ROMs or WADs.
The Doom repository keeps upstream's copy of the shareware Doom episode in
its compressed format (`doom1.whx`), which comes under id Software's
shareware licence, not the GPL. The ZX Spectrum ROM in zx2040 is
Amstrad's, who allow its use with emulators.

| Boot loader | Doom (E1M1) |
|---|---|
| ![loader](doc/loader-menu.png) | ![doom](doc/doom-st7735.png) |

*Emulator screenshots, 3x.*

| Fit (default) | Stretch | Crop |
|---|---|---|
| ![fit](doc/st7735-fit.png) | ![stretch](doc/st7735-stretch.png) | ![crop](doc/st7735-crop.png) |

*Emulator screenshots of the [dmg-acid2](https://github.com/mattcurrie/dmg-acid2) test ROM, 3x.*

## Game Boy Color

Copy `.gbc` files next to your `.gb` files on the SD card. Colour games start in colour mode; original Game Boy games keep the usual palettes.

| cgb-acid2 | µCity title |
|---|---|
| ![cgb-acid2](doc/st7735-cgb-acid2.png) | ![uCity](doc/st7735-ucity.png) |

*Emulator screenshots, 3x. [cgb-acid2](https://github.com/mattcurrie/cgb-acid2) by Matt Currie (MIT), [µCity](https://github.com/AntonioND/ucity) by AntonioND (GPL-3.0); the ROMs are not included.*

How it performs (emulator measurements on a stock RP2040 at Pico-GB's 266 MHz):
* Colour games at normal CPU speed run at full speed, 59.7 fps (cgb-acid2, µCity's title, menus and city screens).
* Games that switch the Color CPU to **double speed** for heavy work can fall behind. In µCity's map generation, emulating the CPU alone takes about 18 ms of a 16.7 ms frame. Automatic frame skip keeps it at about 90% speed. Expect similar slowdowns in such scenes, not in normal play.
* For double-speed-heavy games, a Pico 2 (RP2350) is the better board. This port targets the RP2040; a Pico 2 port has not been done yet.

Limits:
* **ROM size:** ROMs are copied to the flash after the first 1 MiB, so a 2 MB Pico takes ROMs up to 1 MiB. Larger ROMs (many Color games are 2 MiB) need a board with more flash; build with `-DPICO_BOARD=` matching it, or report your board in the issues.
* **Save RAM:** 32 KiB is kept. Games with 128 KiB (rare) see 32 KiB, like a smaller cartridge.
* RAM is tight: the colour build uses about 258 KB of the RP2040's 264 KB. `-DPICO_GB_COLOR=OFF` gives the original Game Boy-only build.
* Peanut-GB's colour support is not cycle-accurate. The validator found several small accuracy gaps (HDMA timing, OAM DMA source range) that do not affect the tested games. The two that did (the real-time clock and frame timing in double speed) are fixed here.

## Wiring (ST7735 module to Pico)

![Wiring diagram](doc/wiring.svg)

*`doc/wiring.svg`, generated by `doc/wiring.py`. The same wiring is used for every game on this handheld.*

ST7735 boards label the SPI pins "SCL/SDA", but they are SPI, not I2C. Match the module's pins by their printed label: the order differs between makers.

| Module pin (ILI9225 name) | Pico | Physical pin |
|---|---|---|
| VCC | 3V3 | 36 |
| GND | GND | 28 (any GND) |
| LED / BL / BLK (LED) | GP22 | 29 |
| SCL / SCK (CLK) | GP18 | 24 |
| SDA / MOSI / DIN (SDI) | GP19 | 25 |
| A0 / DC / RS (RS) | GP20 | 26 |
| RESET / RST (RST) | GP21 | 27 |
| CS (CS) | GP17 | 22 |
| SD_CS | GP13 | 17 |
| SD_MOSI | GP15 | 20 |
| SD_MISO | GP12 | 16 |
| SD_SCK | GP14 | 19 |

**SD card:** use the microSD slot on the back of the display module. Its four SD pins go to the Pico's second SPI bus (SPI1) and share nothing with the display, so no separate SD module is needed. Format the card FAT32 and put the games in the root folder.

**Orientation:** the picture is the right way up with the module's SD slot on top. To turn it 180°, build with `-DST7735_MADCTL=0xA0` (see [Display options](#building)).

| Other part | Pin | Pico | Physical pin |
|---|---|---|---|
| Buttons UP, DOWN, LEFT, RIGHT | one side | GP2, GP3, GP4, GP5 | 4, 5, 6, 7 |
| Buttons A, B, SELECT, START | one side | GP6, GP7, GP8, GP9 | 9, 10, 11, 12 |
| All buttons | other side | GND | 8 |
| MAX98357A I2S amplifier | DIN, BCLK, LRC | GP26, GP27, GP28 | 31, 32, 34 |
| | VIN, GND | VBUS (5 V), GND | 40, 38 |

Most red 1.8" modules run from 3.3 V on VCC. Some have a 5 V regulator and a jumper (often J1) that must be closed for 3.3 V; if the screen stays blank, check the jumper.

## Building
```sh
export PICO_SDK_PATH=/path/to/pico-sdk
cmake -S . -B build -DUSE_ST7735=ON
make -C build -j8          # build/RP2040_GB.uf2
```
Options (pass with `-D`):

| Option | Default | Meaning |
|---|---|---|
| `USE_ST7735` | `OFF` | `ON` for the ST7735, `OFF` for the original ILI9225 |
| `PICO_GB_COLOR` | `ON` | Game Boy Color support. `OFF` for the Game Boy-only build (64 KiB ROM cache in RAM) |
| `ST7735_GB_MODE` | `0` | `0` fit with bars, `1` stretch to full width, `2` crop top and bottom |
| `ST7735_BAR_COLOR` | `0x0000` | Bar colour, RGB565 (`0x2104` dark grey, `0xFFFF` white) |
| `ST7735_MADCTL` | `0x60` | Landscape with the SD slot on top. Upside down: `0xA0`. Red and blue swapped (yellow shows as cyan): `0x68` (or `0xA8` upside down) |
| `ST7735_XOFF`, `ST7735_YOFF` | `0` | Garbage line on an edge (some "green tab" panels): try `1`/`2` |
| `ST7735_INVERT` | `0` | `1` if colours look like a photo negative |
| `ST7735_SPI_DIV` | `12` | SPI clock = 266 MHz / this (even). `12` = 22.2 MHz (full speed). Garbled pixels: `18` = 14.8 MHz, within the datasheet spec, about 50 fps. Faster panels: `8` = 33.25 MHz |

If you build with a host GCC 16 or newer and the SDK's `pioasm` tool fails to compile, add `CXXFLAGS="-include cstdint"`.

## Testing without hardware
See [`tools/emu-test/README.md`](tools/emu-test/README.md). On the emulator the default build runs dmg-acid2 at the Game Boy's 59.7 fps (16.73 ms per frame, paced by audio), with no SPI protocol errors, including quitting to the menu and relaunching a game. An independent review found and fixed two freezes in that relaunch path and an inverted-colour bug in the serial colour command before release. For Game Boy Color, cgb-acid2 matches its reference image (scaled the same way), Game Boy games give byte-identical output to the Game Boy-only build, and µCity was played through its menus and map generation with `KEYS` scripted input. A second review of the colour work found the cartridge-RAM and menu-stack problems and the double-speed timing bugs listed above.

## Credits
* [deltabeard (Mahyar Koshkouei)](https://github.com/deltabeard): [Peanut-GB](https://github.com/deltabeard/Peanut-GB), [RP2040-GB](https://github.com/deltabeard/RP2040-GB) and the ILI9225 driver whose font this driver reuses
* [YouMakeTech (Vincent Mistler)](https://github.com/YouMakeTech/Pico-GB): Pico-GB hardware, buttons, sound, SD card and menu
* [Alex Baines](https://github.com/baines): minigb_apu; [carlk3](https://github.com/carlk3/no-OS-FatFS-SD-SPI-RPi-Pico): FatFs SD driver; ChaN: FatFs
* [wokwi/rp2040js](https://github.com/wokwi/rp2040js) and [mingpepe's core-1 support](https://github.com/wokwi/rp2040js/pull/112): the emulator behind the test bench
* froggestspirit: the Game Boy Color extension of Peanut-GB; [tobigun](https://github.com/tobigun/Pico-GB): the packaged header used here
* [Matt Currie](https://github.com/mattcurrie/dmg-acid2): dmg-acid2 and cgb-acid2 test ROMs
* [AntonioND](https://github.com/AntonioND/ucity): µCity (GPL-3.0), the Color game used to test double speed on the emulator (not included)
* ST7735 init sequence values follow Adafruit's [Adafruit-ST7735-Library](https://github.com/adafruit/Adafruit-ST7735-Library)

See [LICENSE](LICENSE) for the licences of each part.

---

# Original README

# RP2040-GB for Pico-GB

This is a fork of the [RP2040-GB Game Boy (DMG) emulator from deltabeard](https://github.com/deltabeard/RP2040-GB). RP2040-GB is a Game Boy (DMG) emulator Peanut-GB on the Raspberry Pi RP2040 microcontroller, using an ILI9225 screen. Runs at more than 70 fps without audio emulation. With frame skip and interlacing, can run at up to 120 fps.

This fork includes changes done by me for [Pico-GB](https://www.youmaketech.com/pico-gb-gameboy-emulator-handheld-for-raspberry-pi-pico/):
* push buttons support
* overclocking to 266MHz for more accurate framerate (~60 FPS)
* I2S sound support (44.1kHz 16 bits stereo audio)
* SD card support (store roms and save games) + game selection menu
* automatic color palette selection for some games (emulation of Game Boy Color Bootstrap ROM) + manual color palette selection

Pico-GB is a [3d-printed Game Boy emulator handheld gaming console for Raspberry Pi Pico](https://www.youmaketech.com/pico-gb-gameboy-emulator-handheld-for-raspberry-pi-pico/) that ressembles to the original Nintendo Game Boy released in 1989.

# Videos
* [Let's build a Game Boy Emulator on a Breadboard!](https://youtu.be/ThmwXpIsGWs)
* [Build the ULTIMATE GameBoy Emulator for Raspberry Pi Pico](https://youtu.be/yauNQSS6nC4)

# Hardware
## What you need
* (1x) [Raspberry Pi Pico](https://amzn.to/3rAcmDy)
* (1x) [2.2inch ILI9225 176×220 LCD Display Module](https://amzn.to/3aNAMD7)
* (1x) [FAT 32 formatted Micro SD card + adapter](https://amzn.to/3ICKzcm) with roms you legally own. Roms must have the .gb extension and must be copied to the root folder.
* (1x) [MAX98357A amplifier](https://www.youmaketech.com/max98357)
* (1x) [2W 8ohms speaker](https://amzn.to/3ikDy6S)
* (8x) [Micro Push Button Switch, Momentary Tactile Tact Touch, 6x6x6 mm, 4 pins](https://amzn.to/3dyXBsx)
* (1x) [Solderable Breadboard](https://amzn.to/3lwvfDi)
* [Dupont Wires Assorted Kit (Male to Female + Male to Male + Female to Female)](https://amzn.to/3HtbvdO)
* [Preformed Breadboard Jumper Wires](https://amzn.to/3rxwVjM)

DISCLAIMER: Some links are affiliate links. As an Amazon Associate I receive a small commission (at no extra cost to you) if you make a purchase after clicking one of the affiliate links. Thanks for your support!

## Setting up the hardware
[Pico-GB assembly instructions, circuit diagrams, 3d printed files etc.](https://www.youmaketech.com/pico-gb-gameboy-emulator-handheld-for-raspberry-pi-pico/)

# Pinout
* UP = GP2
* DOWN = GP3
* LEFT = GP4
* RIGHT = GP5
* BUTTON A = GP6
* BUTTON B = GP7
* SELECT = GP8
* START = GP9
* SD MISO = GP12
* SD CS = GP13
* SD CSK = GP14
* SD MOSI = GP15
* LCD CS = GP17
* LCD CLK = GP18
* LCD SDI = GP19
* LCD RS = GP20
* LCD RST = GP21
* LCD LED = GP22
* MAX98357A DIN = GP26
* MAX98357A BCLK = GP27
* MAX98357A LRC = GP28

# Flashing the firmware
* Download RP2040_GB.uf2 from the [releases page](https://github.com/YouMakeTech/Pico-GB/releases)
* Push and hold the BOOTSEL button on the Pico, then connect to your computer using a micro USB cable. Release BOOTSEL once the drive RPI-RP2 appears on your computer.
* Drag and drop the UF2 file on to the RPI-RP2 drive. The Raspberry Pi Pico will reboot and will now run the emulator.

# Preparing the SD card
The SD card is used to store game roms and save game progress. For this project, you will need a FAT 32 formatted Micro SD card with roms you legally own. Roms must have the .gb extension.

* Insert your SD card in a Windows computer and format it as FAT 32
* Copy your .gb files to the SD card root folder (subfolders are not supported at this time)
* Insert the SD card into the ILI9225 SD card slot using a Micro SD adapter

# Building from source
The [Raspberry Pi Pico SDK](https://github.com/raspberrypi/pico-sdk) is required to build this project. Make sure you are able to compile an [example project](https://github.com/raspberrypi/pico-examples#first--examples) before continuing.

# Known issues and limitations
* No copyrighted games are included with Pico-GB / RP2040-GB. For this project, you will need a FAT 32 formatted Micro SD card with roms you legally own. Roms must have the .gb extension.
* The RP2040-GB emulator is able to run at full speed on the Pico, at the expense of emulation accuracy. Some games may not work as expected or may not work at all. RP2040-GB is still experimental and not all features are guaranteed to work.
* RP2040-GB is only compatible with [original Game Boy DMG games](https://en.wikipedia.org/wiki/List_of_Game_Boy_games) (not compatible with Game Boy Color or Game Boy Advance games)
* Repeatedly flashing your Pico will eventually wear out the flash memory (Pico is qualified for min. 100K flash/erase cycles)
* The emulator overclocks the Pico in order to get the emulator working fast enough. Overclocking can reduce the Pico’s lifespan.
* Use this software and instructions at your own risk! I will not be responsible in any way for any damage to your Pico and/or connected peripherals caused by using this software. I also do not take responsibility in any way when damage is caused to the Pico or display due to incorrect wiring or voltages.

# License
MIT
