# Portal for LG webOS TVs

A webOS port of Portal on nillerusr's source-engine. `pack.py` cross-compiles the engine with clang and writes a
ready-to-install IPK (`org.sourceengine.portal`). Game data is not included: you need your own copy of Portal.

## Prerequisites

- Linux x86-64 host with Python 3 and clang/LLD.
- webOS NDK: `arm-webos-linux-gnueabi_sdk-buildroot-x86_64.tar.gz` from
  [openlgtv/buildroot-nc4](https://github.com/openlgtv/buildroot-nc4/releases) (tested: `2026.08-webos`). It provides
  the TV system headers and libraries and the GCC runtime. To build with the NDK's cross-GCC instead of clang, use
  `--compiler gcc`.
- SDL2 for webOS: the `-webos-abi` build from [webosbrew/SDL-webOS](https://github.com/webosbrew/SDL-webOS/releases)
  (tested: `release-2.30.12-webos.5`). It matches the ABI of the TV firmware's SDL and is bundled in the IPK.

## Build

    python3 webos/pack.py --sdk <NDK dir> --sdl <SDL dir> [--pgo webos/pgo/portal.profdata.xz]

Output: `build-webos/org.sourceengine.portal_<version>_arm.ipk`. See `--help` for all options.

`--pgo` builds with the included clang profile, recorded from first ~45 mins of Portal on an LG CX. Cuts main-thread CPU
time by about 10%. Limitations: clang only (made with clang 23; older versions may not read it). Made for Portal only, e.g HL2 would benefit only little (probably) by using it.

Compiler optimisations: Thumb-2 (`-mthumb`, the default), about 15% shorter frames in the
menu.

## Install

- Developer Mode: `ares-install -d <tv> build-webos/org.sourceengine.portal_0.1.0_arm.ipk`
- Rooted TV: see the Homebrew Channel's
  [install service](https://github.com/webosbrew/webos-homebrew-channel#luna-service).

Put the game data (the folder that contains `portal/gameinfo.txt`) on a USB drive as `portal-webos` or
`Portal`, or in `/media/developer/portal-webos`. On a rooted TV it can also live under `/home/root`.

## ASTC texture pack (recommended)

The TV's GPU has no DXT support, so without the pack every compressed texture is expanded to RGBA8 at load (4-8x the
memory and bandwidth). `astcpack.py` re-encodes all DXT textures of your game files to ASTC:

    python3 webos/astcpack.py build <Portal folder> textures.wastc

Copy the result to `<game data>/astc/textures.wastc`. It needs ARM's
[astcenc](https://github.com/ARM-software/astc-encoder/releases) (on `PATH`, or `--astcenc <path>`) plus numpy and
Pillow.
