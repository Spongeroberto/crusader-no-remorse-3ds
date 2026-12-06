# Crusader: No Remorse — 3DS

*Crusader: No Remorse* (Origin, 1995) on the **Nintendo 3DS**: the original 3DS and 2DS as well as the New models. It is a port of [sebsebseb1982's reimplementation of the game's engine](https://github.com/sebsebseb1982/crusader-no-remorse-decomp).

<p>
<img src="docs/images/3ds-play.png" alt="In play: the Silencer in a base on the top screen, his weapons and items on the touch screen" width="260">
<img src="docs/images/3ds-cutscene.png" alt="The intro movie on the top screen, the controls on the touch screen" width="260">
<img src="docs/images/3ds-menu.png" alt="The main menu on the top screen, the controls on the touch screen" width="260">
</p>

The game runs at about 30 fps on an original 3DS, with its sound, music and cutscenes. The world is on the top screen, and your weapons and items are on the touch screen, where a tap picks one. When you leave with HOME or POWER the game saves where you are, and it carries on from there the next time you start it.

> **Beta.** The whole engine runs on the console, but nobody has played the game through from start to finish on a 3DS yet. Please report what you find (see [Reporting bugs](#reporting-bugs)).

This repository contains **no game files**: you need your own copy of the game.

## What you need

- A 3DS with custom firmware, set up with [3ds.hacks.guide](https://3ds.hacks.guide/), which also installs FBI.
- **`sd:/3ds/dspfirm.cdc`** for sound. Run [DSP1](https://github.com/zoogie/DSP1/releases) once on the console to create it. Many 3DS homebrew games need it, so it may already be there. Without it the game runs silent and says so under the controls on the touch screen.
- Your own copy of *Crusader: No Remorse*, in one of these versions:
  - **English 1.01**, sold by GOG and Steam (its CD image `GAME.GOG`, or `GAME.BIN` on Steam)
  - **US 1.23**, **French 1.08** or **German 1.07**, from the CD
- A Windows or Linux computer on the same network as the 3DS. It can also be done without the network by copying a file to the SD card.

## Installing

1. Download the installer for your computer from the [releases](https://github.com/Spongeroberto/crusader-no-remorse-3ds/releases) (`crusader-3ds-installer-…-windows-x64.zip` or `…-linux-x64.tar.gz`), unpack it and start `crusader-3ds-installer`. On Linux it needs SDL2 (`libsdl2-2.0-0`), and zenity or kdialog for its *Browse…* buttons; most desktops have them.
2. **Your copy of the game:** the installer finds GOG, GOG Galaxy, Heroic and Steam installs on its own. Otherwise click *Browse…* and pick the folder where the game is installed, or drop that folder or its CD image (`.iso`, `.bin`/`.cue`, `GAME.GOG`) on the window.
3. **Make the CIA:** leave *Include the cutscenes* on for the full game (about 515 MB, 60 MB without them). It takes under a minute. The CIA holds your copy of the game, so it is for your console only: don't share it.
4. **Install it:** on the 3DS, open FBI, then *Remote Install* › *Receive URLs over the network*. Type the address FBI shows into the installer and click *Send to the 3DS*. With the cutscenes the transfer takes about 25 minutes, and about 5 without them. If the first try breaks off, FBI tries again by itself. On Windows, allow the installer through the firewall when asked.
   Or copy `crusader-3ds-personal.cia` to the SD card and install it from FBI's *SD* menu.

Crusader 3DS then appears on the HOME Menu. Your saves and settings are kept in `sd:/3ds/crusader`. To update, install a newer CIA the same way: it replaces the old one and keeps your saves.

## Controls

| In play | |
| --- | --- |
| Circle Pad | move; push it all the way to run |
| R (hold) + Circle Pad | aim |
| A | fire |
| B | jump |
| L | kneel / stand |
| X | select an object near you |
| Y | use the item (or the selected object) |
| D-pad ← / → | step aside; hold to roll |
| D-pad ↑ / ↓ | energy cube / medkit |
| SELECT | pick up everything near you; hold to set off the detpacs |
| START | menu |
| Touch screen | choose the weapon or item |

In menus, the D-pad or Circle Pad moves, A confirms, B or START goes back and X answers "yes". In the shop, Y switches between weapons and ammunition. The touch screen lists these controls whenever a menu is open.

## Known limits

- The upstream PC version's 3D lighting, and its enhancements that need a mouse or keyboard, are not on the 3DS.
- After a crash, or if the battery runs out, the game starts from its menu: load your last save.
- The bottom line of the touch screen shows the frame timings, for testing.

## Reporting bugs

- If the problem only happens on the 3DS, or with the installer, report it in [this repository's issues](https://github.com/Spongeroberto/crusader-no-remorse-3ds/issues).
- If it also happens in the PC version, report it [upstream](https://github.com/sebsebseb1982/crusader-no-remorse-decomp/issues).

## How the port works

The reimplementation of the game itself, its fixes and its enhancements are all upstream's work. This fork adds what the 3DS needs:

- **Display:** the world is drawn in an 800×480 view and shown at half size on the 400×240 top screen, through the console's GPU ([display.md](docs/3ds/display.md), [gpu-sprites.md](docs/3ds/gpu-sprites.md)).
- **Touch screen:** in play it shows the status and everything you carry, and a tap picks a weapon or item. In menus it shows the controls ([bottom-screen.md](docs/3ds/bottom-screen.md)).
- **Memory:** an original 3DS gives a game about 64 MB, against 69 MB for the PC version. Graphics are read from the game files when they are needed, into a cache of fixed size, instead of all at start-up.
- **Speed:** the console's processor runs at 268 MHz. The sprite drawing was rewritten, and only the map cells near the view are visited each frame. Sound, music and part of the display run on the second core ([baseline.md](docs/3ds/baseline.md) has the measurements, from 5.6 fps at the start to about 37 now).
- **Controls** for the Circle Pad, the buttons and the touch screen, and **quick resume** on HOME or POWER ([quick-resume.md](docs/3ds/quick-resume.md)).
- **The installer** ([platform/3ds/installer](platform/3ds/installer)), which builds the CIA from the player's own copy, so that the releases hold no game data.

Changes that help every platform are offered upstream. The fork's `master` branch mirrors upstream, and the 3DS work lives on `3ds`, the default branch. For the PC version and its documentation, see [upstream's README](https://github.com/sebsebseb1982/crusader-no-remorse-decomp#readme).

## Building

**The 3DS game** needs [devkitPro](https://devkitpro.org/wiki/Getting_Started) with devkitARM, libctru and citro3d:

```sh
cmake -S platform/3ds/game -B build-3ds-game -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_TOOLCHAIN_FILE="$DEVKITPRO/cmake/3DS.cmake" \
      -DCRUSADER_3DS_TOOLS=<folder with makerom and bannertool>
cmake --build build-3ds-game --parallel
```

This builds `crusader-3ds.3dsx`. With [makerom](https://github.com/3DSGuy/Project_CTR) and [bannertool](https://github.com/diasurgical/bannertool) in `CRUSADER_3DS_TOOLS`, it also gathers in `build-3ds-game/installer-files/` the files the installer uses. Add `-DCRUSADER_PERSONAL_DATA=<your game data folder>` to build a CIA with your game inside directly (`-DCRUSADER_3DS_MOVIES=OFF` leaves out the cutscenes).

**The installer** builds with the computer's own compiler, like the upstream PC version:

```sh
cmake -S platform/3ds/installer -B build-3ds-installer -DCMAKE_BUILD_TYPE=Release \
      -DCRUSADER_INSTALLER_FILES_DIR="$PWD/build-3ds-game/installer-files"
cmake --build build-3ds-installer --parallel --target crusader-3ds-installer
```

`crusader-3ds-installer --game <folder> --out game.cia [--no-movies] [--send <3DS address>]` does the same without its window.

**Releases:** pushing a `3ds-vX.Y.Z` tag builds the installer for Windows and Linux and publishes it ([release-3ds.yml](.github/workflows/release-3ds.yml)).

**Merging upstream:** this README is the fork's own. `.gitattributes` keeps it on upstream merges once the `ours` merge driver is enabled in your clone:

```sh
git config merge.ours.driver true
```

## License and credits

The engine is by sebsebseb1982 and its contributors; see the [upstream project](https://github.com/sebsebseb1982/crusader-no-remorse-decomp). This port is released under the same license, the [GNU GPL v3](LICENSE) or (at your option) any later version. The installer ships [makerom](https://github.com/3DSGuy/Project_CTR) under its own MIT license.

*Crusader: No Remorse* remains the property of its rights holders. You must own a copy of the game to play it.
