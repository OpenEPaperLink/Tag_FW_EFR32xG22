# EFR32xG22_OEPL

## Preface
This software is a side project, driven by spare time and depending on motivation. As such, it comes with no guarantee about future support whatsoever, but any contributions made to it will be highly welcome.

## License
[CC BY-NC-SA 4.0](https://creativecommons.org/licenses/by-nc-sa/4.0/) (same license as parent project) for files not taken/modified from the Silicon Labs SDK. Those files have a separate license header inside the file (mostly Zlib).

## Introduction

This project aims to provide an implementation of [OEPL](https://openepaperlink.de/)
as replacement firmware for ESL tags built around the Silicon Labs EFR32xG22 (MG22/FG22/BG22) SoC.

## Development

### Prerequisites

For building directly from your own environment:
- A local install of [Simplicity Studio](https://www.silabs.com/developers/simplicity-studio)
  with tools and SDK installed for the 32-bit product family. This project currently
  builds with GSDK version 4.4.1.
- A local install of Silicon Labs [SLC-CLI](https://docs.silabs.com/simplicity-studio-5-users-guide/latest/ss-5-users-guide-tools-slc-cli/02-installation)
  and its dependencies (Java runtime).
- make or cmake
- ARM GCC for embedded >= v12 installed on your system

For building in Docker:
- A working Docker install

For flashing firmware:
- [Simplicity Commander](https://www.silabs.com/developers/simplicity-studio/simplicity-commander) or a debug probe of your choice with support for EFR32BG22
  - Note that in order to unlock factory-locked devices (such as Solum), you will preferably need a JLink-based debugger, alternatively a DAPLink (see note on DAPLink support)
- The correct wiring between your debug probe and your device's debug port.
 
See [the wiki](https://github.com/OpenEPaperLink/OpenEPaperLink/wiki/Flashing-SiLabs-based-M3-Newton-Displays) for more details on the firmware flashing process.

### Building firmware

#### Bootloader
The firmware relies on a bootloader which is compiled separately in order to support OTA capabilities. See the [bootloader's own readme](./bootloader/readme.md).

#### Main firmware
See [own readme](./firmware/readme.md).

#### All-in-one Docker build

From a bash-like shell (note you might need to `sudo` docker depending on how your permissions are set up):
- Build the buildsystem container with the Silabs build support tools
  - In this folder, run `docker build . -t silabs-builder -f Dockerfile` to build the container and call it `silabs-builder`
- Launch an interactive shell within the build container
  - In this folder, run `docker run --rm -it --user builder -v $(pwd):/build -v ~/.gitconfig:/home/builder/.gitconfig silabs-builder` to launch a build shell
- Run the build script (`./build_all.sh`) within the container

#### Continuous integration and releases

Every pull request and every commit to `main` is built by the [Github actions workflow](.github/workflows/build.yml)
using a docker build. A pull request needs to pass at least this basic "does it build" check. The binaries from
each build (application, bootloaders, bootloader + application images and the OTA file) can be downloaded from the
workflow run's artifacts if desired.

To cut a release:
- Bump `SL_APPLICATION_VERSION` in `firmware/EFR32xG22_OEPL.slcp` and merge that to `main`
- Tag the commit as `releases/v<version>` (matching `SL_APPLICATION_VERSION`) and push the tag
- The workflow builds the tagged commit and creates a **draft** GitHub release with the binaries attached and a
  changelog generated from the pull requests merged since the previous release tag
- Review (and edit, if needed) the draft on the repository's Releases page, then publish it

## Flashing

The firmware on device consists of a bootloader and a main firmware. Both need to be flashed
to ensure the device runs properly, but the bootloader only needs to be flashed on the initial flash.
Subsequent updates don't need to overwrite the bootloader.

Use a [released image](https://github.com/OpenEPaperLink/Tag_FW_EFR32xG22/releases) for your initial flash
(it's the bootloader + application firmware in one image). Afterwards, you can use the OEPL OTA process.

| Hardware | Bootloader | Main FW | Bootloader + Main |
| -------- | ----------------------- | -------- | -------- |
| Solum M3, EFR32BG22-based (autodetect screen based on userdata content) | SOLUM_AUTODETECT.s37 | firmware.s37 | SOLUM_AUTODETECT_FULL.s37 |
| Pricer HD150 using [modchip](https://github.com/OpenEPaperLink/Hardware/pull/1) | MODCHIP_HD150.s37 | firmware.s37 | MODCHIP_HD150_FULL.s37 |

Unreleased build targets (build locally):
| Hardware | Bootloader | Main FW | Bootloader + Main |
| -------- | ----------------------- | -------- | -------- |
| WSTK + BRD4402B | BRD4402B_WSTK.s37 | firmware.s37 | BRD4402B_WSTK_FULL.s37 |
| WSTK + BRD4402B + Seeed 104030067 | BRD4402B_WSTK_EPD.s37 | firmware.s37 | BRD4402B_WSTK_EPD_FULL.s37 |

## Notes

### Debug-locked devices

Some EFR32xG22 devices are debug-locked by their manufacturer to prevent unauthorised
reading of their (trade secret) firmware. As long as 'unauthenticated debug unlock' is
not disabled on the chip, it is possible to unlock the chip for reflashing. The side-
effect of this is that the original firmware is erased before gaining access to the
chip (as this function intended).

Unlocking is best done using Simplicity Commander (works with any J-Link based probe).
Use 'unlock debug access' in the 'flash' tab in the GUI, or issue the command
`commander device unlock`.

### Using a DAPLink-based debugger
Alternatively, a PyOCD-based script is available, which is less robust, but should be
compatible with any JLink or DAPLink debug adapter.

- First, install the python dependencies:
  - `python -m pip install -r requirements.txt`
- Then you can use `reflash.py` to interact through a JLink or DAPLink connection.
  See the script's help output for more commands.
  - To unlock a device:
    - `python reflash.py -u`
  - To dump the contents of the UserData section:
    - `python reflash.py --dump-ud`
  - To flash the latest SoluM firmware from the `full_binaries` folder:
    - `python reflash.py -f latest`
  - To do all this at once:
    - `python reflash.py -u --dump-ud -f latest`
