# SRB2Kart for Wii

SRB2Kart v1.6, the Sonic kart racer built on [Sonic Robo Blast 2](https://srb2.org/), running on a real Nintendo Wii.

This is an unofficial port and a work in progress. It is not made or supported by Kart Krew, so please don't send them bug reports about it.

## What it does

- Uses the Wii's own graphics chip, and aims for 60 frames per second. Most of the original tracks get there or close to it; the busiest spots still dip.
- Plays online on regular SRB2Kart v1.6 servers, and downloads the addons a server asks for.
- Controllers: Wii Remote with tilt steering, Classic Controller, and wired DualShock 3 and DualShock 4 pads over USB.

## Known problems

- Online races can lose sync or time out, mostly on servers with a lot of addons.
- Some third-party Nunchuks and USB pads don't work properly.
- Xbox USB pads are not supported.

## What you need

- A Wii with the Homebrew Channel, and an SD card.
- The data files from the official SRB2Kart v1.6 release. They are not included here.

## Installing

1. Download the zip from the [Releases page](https://github.com/PaulAtreides67/srb2kart-wii/releases) and copy its `apps` folder to the root of your SD card.
2. Copy these files from SRB2Kart v1.6 next to `boot.dol`: `srb2.srb`, `gfx.kart`, `textures.kart`, `chars.kart`, `maps.kart`, `sounds.kart`, `music.kart`, and `bonuschars.kart` if you have it.
3. Start SRB2Kart from the Homebrew Channel.

## Building it yourself

You need [Docker](https://www.docker.com/). On Windows, run this from Git Bash:

```
./build-wii.sh
```

The finished app is in `bin/Wii/Release/apps/srb2kart/`. To start over, run `./build-wii.sh clean` first.

## Credits and license

- SRB2Kart by Kart Krew, based on Sonic Robo Blast 2 by Sonic Team Junior, which is based on [Doom Legacy](http://doomlegacy.sourceforge.net/). Original source: [STJr/Kart-Public](https://github.com/STJr/Kart-Public).
- Wii port by PaulAtreides67 and Claude (Anthropic's AI model).
- Built with devkitPro, libogc and SDL2. Secure connections use [BearSSL](https://www.bearssl.org/) by Thomas Pornin (MIT license, in `libs/bearssl`).

The game's source is under the GNU General Public License, version 2. See [LICENSE](LICENSE).

Kart Krew is in no way affiliated with SEGA or Sonic Team. We do not claim ownership of any of SEGA's intellectual property used in SRB2.
