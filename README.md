<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/images/hero-dark.png">
    <img src="docs/images/hero-light.png" alt="tab5-doom-enhanced: Doom running on an M5Stack Tab5 held in landscape, a mini-map and the clock on the left, touch buttons on the right" width="100%">
  </picture>
</p>

<p align="center">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-GPL--2.0--or--later-8b0000?style=flat-square" alt="GPL-2.0-or-later"></a>
  <img src="https://img.shields.io/badge/ESP--IDF-5.5.1-8b0000?style=flat-square" alt="ESP-IDF 5.5.1">
  <img src="https://img.shields.io/badge/tested%20on-M5Stack%20Tab5%20%C2%B7%20ESP32--P4-8b0000?style=flat-square" alt="Tested on M5Stack Tab5, ESP32-P4">
  <img src="https://img.shields.io/badge/fps-35-8b0000?style=flat-square" alt="35 fps">
</p>

**`tab5-doom-enhanced`** is Doom on the **M5Stack Tab5** that uses the whole tablet: it runs at
the engine's full 35 frames a second, plays the sound effects and the music, loads any WAD from
the microSD card, aims when you tilt the tablet, takes a USB gamepad, and puts **your own face**,
from the front camera, in the status bar. The two bands beside the game hold a live map, the
clock, the battery and touch buttons, all drawn with Doom's own graphics.

> [!IMPORTANT]
> Only the **M5Stack Tab5** (ESP32-P4, ST7123 panel) has been tested. No game data is included:
> bring your own `DOOM1.WAD` (the shareware is free), `DOOM.WAD`, `DOOM2.WAD`… or use
> [Freedoom](https://freedoom.github.io/).

## Features

| Area | What you get |
|---|---|
| **Speed** | 35 fps, the engine's own rate (the port it comes from ran at about 8): each frame goes straight into the panel's frame buffers, scaled and turned by the P4's pixel processor, in a task of its own on the second core |
| **Sound** | sound effects and **OPL music**, the AdLib / Sound Blaster sound of the DOS original, through the Tab5's speaker or headphone jack. Muted at every start; `+` and `-` set the volume |
| **Games** | a menu at start-up lists the WADs in `/doom/` on the microSD card: Doom, Ultimate Doom, Doom II, TNT, Plutonia, Freedoom, and PWADs (mods) to tick on top. The shareware in flash is always there |
| **Your face** | the front camera replaces Doomguy's face in the status bar. When you die, it takes your picture, framed in red: *YOU DIED* |
| **Aim by tilting** | the gyroscope turns the view, 1:1 with the tablet at sensitivity 1. On/off, sensitivity and axis from the keyboard, kept across restarts |
| **Side bands** | on the left, the clock, a map seen from above that turns with you (rooms in the colour of their floor, locked doors in their key's colour), the battery and the volume. On the right, six touch buttons that light up under the finger |
| **Controls** | the M5Stack Tab5 Keyboard, any USB HID gamepad on the USB-A port, and the touchscreen. `K` shows every control on screen |
| **Face down** | lay the tablet face down: the game pauses and goes silent. Turn it back up to go on |
| **Battery** | the battery charges while you play on USB (the original port left charging off) |

## A look at it

<p align="center">
  <img src="docs/images/play.png" alt="In game: the player's own face in the status bar, the mini-map on the left, the touch buttons on the right" width="100%">
  <br><sub>Playing: your face in the status bar, the map and the clock on the left, the buttons on the right.</sub>
</p>

<p align="center">
  <img src="docs/images/death-selfie.png" alt="YOU DIED: the front camera's picture of the player, framed in red, over the game" width="100%">
  <br><sub>Dying: the camera takes your picture.</sub>
</p>

<p align="center">
  <img src="docs/images/help.png" alt="The help screen over the game: keyboard, touch, tablet and USB pad controls" height="300">
  <img src="docs/images/minimap.png" alt="The mini-map, enlarged: rooms filled with the colour of their floor, light walls, the player's arrow and cone of view" height="300">
  <br><sub><code>K</code> shows every control. The mini-map, enlarged: only the rooms you have seen.</sub>
</p>

## Compared with the other Doom ports for the Tab5

| | [M5DOOM](https://github.com/RiviaRammer/M5DOOM) (where this comes from) | [Tab5Doom2](https://github.com/tpklge/Tab5Doom2) | [ESP32-P4 Launcher](https://github.com/giltal/ESP32_P4_Launcher) | **tab5-doom-enhanced** |
|---|---|---|---|---|
| Engine | PrBoom | doomgeneric (Chocolate Doom) | PrBoom (retro-go) | PrBoom |
| Speed | ~8 fps | ~36 fps | ~33 fps (on its reference board) | 35 fps |
| Sound effects | no | yes | yes | yes |
| Music | no | no | OPL | OPL |
| WADs | in flash | one, from the SD card | from the SD card | menu of the SD card's WADs and mods, flash as a fallback |
| Tab5 Keyboard | yes | yes | not said | yes |
| USB gamepad | no | no | yes | yes |
| Gyro, camera, side bands | no | no | no | yes |

Read from their pages and code on 30 November 2026; corrections welcome.

## Hardware

- **M5Stack Tab5** (ESP32-P4, 32 MB PSRAM, 720×1280 MIPI-DSI panel), held in landscape.
- Optional: the **M5Stack Tab5 Keyboard**, a **USB HID gamepad** (not Xbox: those speak XInput,
  not HID), a **microSD card** for more WADs, the NP-F550 battery.

## Build

ESP-IDF **5.5.1** exactly: the registry components are pinned to what builds with it
(`main/idf_component.yml`, `dependencies.lock`).

```sh
cd src/Tab5DOOM
idf.py set-target esp32p4
idf.py build
```

## Flash

```sh
cd src/Tab5DOOM
# firmware, partition table, and the WAD of the flash partition (the shareware DOOM1.WAD, or Freedoom)
idf.py -p /dev/ttyACM0 -DDOOM_WAD=/path/to/DOOM1.WAD flash
```

Without `-DDOOM_WAD`, `flash` leaves the WAD partition as it is; `app-flash` only writes the
firmware and keeps the savegames. The partition table keeps 8 MB for that WAD. Larger games go on the microSD card, in `/doom/`;
the card is only ever read, and unmounted before the game starts.

## Controls

| | Keyboard | Touch (landscape) | USB pad |
|---|---|---|---|
| Move, turn | `E` `A` `S` `D` (on the Tab5 Keyboard `E` sits above `S`), arrows | left half of the game | stick, hat |
| Fire | `Ctrl`, `F`, `Enter` | **FIRE** | button 1, L2, R2 |
| Open | `Space` | **OPEN** | button 2 |
| Run | `Aa` (Shift) | **RUN** | button 4, R1 |
| Strafe | `Alt` + `A` / `D` | right half | L1 |
| Weapons | `1`–`9`, `0` | **GUN** | button 3 |
| Map, menu | `Tab`, `Esc` | **MAP**, **MENU** | select, start |
| Volume | `+`, `-` | | |
| Gyro | `G` on/off, `[` `]` sensitivity, `H` axis | | right stick turns |
| Help | `K` | **? KEYS** | |

## Limits

- 35 fps is the engine's ceiling; there is no frame interpolation.
- One gamepad at a time, HID only.
- No multiplayer.
- The clock is set from the build time the first time, if it was never set.
- The battery level is read from its voltage: a guide, not a gauge.
- The 2024 re-release WADs (wider title pictures) have not been tried.

## Acknowledgements

id Software for Doom and its source code; the PrBoom team; RiviaRammer for
[M5DOOM](https://github.com/RiviaRammer/M5DOOM), the Tab5 port this one starts from, and Espressif
for the ESP32 PrBoom port behind it; [retro-go](https://github.com/ducalex/retro-go) for its OPL
music path; [Chocolate Doom](https://github.com/chocolate-doom/chocolate-doom) for the OPL MIDI
player and the DOSBox team for the OPL emulator; the
[ESP32-P4 Launcher](https://github.com/giltal/ESP32_P4_Launcher) for its HID report parser (MIT)
and its measurements; [Tab5Doom2](https://github.com/tpklge/Tab5Doom2) for showing the Tab5 could
do 35 fps; M5Stack for the Tab5 demo's camera and IMU paths (MIT); Jibb Smart's GyroWiki for gyro
aiming done right; Daniel Hepper's public-domain 8×8 font. The Tab5 in the picture at the top is The Pi Hut's product photo of M5Stack's device, with this port's screen put in.

## Legal

Doom is a trademark of id Software. This project includes no game data: the WAD is yours.

## License

GPL-2.0-or-later, as PrBoom. Files taken from other projects keep their licences: see
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
