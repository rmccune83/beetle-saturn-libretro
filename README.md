# Beetle Saturn libretro

Beetle Saturn is the Saturn emulator from Mednafen, ported to the libretro API. This repository is a fork of [libretro/beetle-saturn-libretro](https://github.com/libretro/beetle-saturn-libretro). It adds a GPU renderer for the VDP1 (the Saturn's sprite and polygon chip), enlarged output, and more deinterlacing. Linux and Windows are tested here. macOS is as upstream, and not tested in this fork.

Software 1x vs Hardware 4x w/transparencies enabled and fill gaps
<img width="2824" height="960" alt="sonic-r_compare-1x-vs-4x" src="https://github.com/user-attachments/assets/2bfabec8-8d8a-4604-afcb-d1dbd457e4a5" />
<img width="2824" height="960" alt="burning-rangers_compare-1x-vs-4x" src="https://github.com/user-attachments/assets/02e2e1aa-cc85-42d6-a6b4-20734b882c48" />
<img width="5640" height="1920" alt="zen-nihon-pro-wres_compare-1x-vs-4x-adaptive" src="https://github.com/user-attachments/assets/94e0c3a6-c6c0-45e7-874d-9d7db6a56202" />

## Beetle Saturn HW

This repository builds one core, Beetle Saturn HW (`mednafen_saturn_hw_libretro`). It is the upstream Beetle Saturn core with the GPU renderer and the output features below. Build it with `make HAVE_VDP1_HWR=1`.

## What the HW core adds

**GPU VDP1 renderer (experimental).** With *VDP1 Renderer* set to OpenGL, sprites and polygons are drawn on the GPU by the VDP1's own rules. The core makes its own offscreen OpenGL context (3.3 with WGL on Windows and EGL on Linux, OpenGL ES 3.0 with EAGL on iOS), so the frontend's video driver doesn't matter. The software renderer still decides everything the emulated system can see, so save states are the same with either renderer. If OpenGL can't start, the core falls back to software.

**Enlarged output (*VDP1 Resolution*, 2x to 8x).** Sprites and polygons are drawn N times larger in each direction, and the VDP2 layers are enlarged to match. The output is N times the normal size. The light-gun crosshair is drawn at the same scale. Horizontal blend is not applied above 1x.

**Fill Gaps (above 1x).** Fills the cracks narrower than one original pixel that show between neighbouring polygons. Only the displayed copy is changed.

**Triangles (experimental, off by default, above 1x).** Draws opaque sprites and polygons as triangles. Much faster on the GPU, but some games have known faults. Primitives that read the framebuffer are still drawn line by line.

**Mesh as transparency (OpenGL, above 1x, off by default).** Shows the checkerboard mesh effects that games use for shadows and see-through effects as half-transparent. This is an enhancement, not what the hardware does.

**Deinterlacing.** *Deinterlace Method* offers the methods below. Adaptive is new in this fork. The other methods were in upstream, and here they also work at enlarged output: in an interlaced picture, the enlarged rows of each VDP1 line are spread over its pair of lines, which removes the hairlines seen at moving edges in interlaced games.

- **Weave** (default): both fields together. Combing shows on moving content.
- **Bob**: the current field only, at half height. No combing, half the vertical resolution.
- **Bob (Offset)**: the current field doubled to full height, with a one-line offset between fields.
- **FastMAD (Motion Adaptive)**: per-pixel motion detection. The most CPU work.
- **Adaptive (New)**: weaves where the picture is still, so menus and text keep their detail. Where it moves, lines are kept within the range of the current field's neighbours, so motion does not comb.
- **Progressive**: renders both fields in the same frame, giving full-height output.
- **Off**: writes both rows of every pair each frame. Full resolution, at twice the write work.

## Installing on Batocera (v44, x86_64)

The installer and its updater are in the release. You need internet access on the box.

1. Open Batocera's Xterm (it runs as root) and run:

   ```sh
   curl -fsSL https://github.com/rmccune83/beetle-saturn-libretro/releases/latest/download/saturn-hw-update | bash
   ```

   This downloads the latest release, checks its SHA-256 sums, and installs the core as an extra Saturn core. Batocera's own Saturn core and its settings are not changed. The installer puts the core under `/userdata/system/mednafen-saturn-hw/`, and a boot service puts its links back after each reboot.

2. Put your Saturn BIOS files in `/userdata/bios`: `sega_101.bin` (Japan) and `mpr-17933.bin` (North America and Europe). They are not included.

3. Choose the core for a game. Open the game's options (*Advanced Game Options* or *Edit This Game's Options*), set Emulator to `libretro` and Core to `mednafen_saturn_hw`. To use it for every Saturn game, pick it in the Saturn system settings. If it is not in the list, restart EmulationStation.

4. Turn the renderer on. In a game, press Hotkey + South to open RetroArch's Quick Menu, then *Core Options > Video*:
   - *VDP1 Renderer* = OpenGL (experimental)
   - *VDP1 Resolution* = 2x, 3x or 4x

   Quit the game and start it again, because both options take effect at load. Batocera keeps them between launches. To set them for all Saturn games, add these lines to `/userdata/system/batocera.conf`:

   ```
   saturn.retroarchcore.beetle_saturn_vdp1_renderer=opengl
   saturn.retroarchcore.beetle_saturn_vdp1_scale=2x
   ```

**Update:** in EmulationStation, open Ports and start *Beetle Saturn HW Update*. Or run `bash /userdata/system/mednafen-saturn-hw/saturn-hw-update`. Add `--check` to see whether an update is available without installing it. Its log is `/userdata/system/logs/saturn-hw-update.log`.

**Remove:** `bash /userdata/system/mednafen-saturn-hw/uninstall.sh`. Saves, save states and BIOS files are left alone.

**If a game runs Batocera's own Saturn core:** `/userdata/system/logs/batocera-launch.log` says "libretro core mednafen_saturn_hw is not installed, using ...". Check that the core was selected and that EmulationStation was restarted.

## Installing in RetroArch (Windows and Linux)

The release page has a zip for each platform: `beetle-saturn-hw-windows-x86_64.zip` and `beetle-saturn-hw-linux-x86_64.zip`. Each has the core, its `.info` file, `COPYING` and a README. Or build it yourself (see Building below).

**Windows:** close RetroArch, copy the `.dll` to RetroArch's `cores` folder and the `.info` to its `info` folder. Put the BIOS in RetroArch's `system` folder.

**Linux:** copy the `.so` to `~/.config/retroarch/cores/` and the `.info` to `~/.config/retroarch/info/`. Put the BIOS in `~/.config/retroarch/system/`. The core needs glibc 2.38 or newer, plus libEGL and libGL with OpenGL 3.3. The release zip was built on Ubuntu 26.04. Build from source if your system is older.

Then load a game with *Sega - Saturn (Beetle Saturn HW)*, and set the options as in step 4 above.

## Running

To run the core, the "system directory" must be defined if running in RetroArch. The Saturn BIOS must be placed there, `$sysdir/{sega_101,mpr-17933}.bin` for Japanese, NA and EU regions respectively.

## Loading ISOs

Beetle Saturn needs a cue-sheet that points to an image file, usually an `.iso` or `.bin` file. If you have e.g. `foo.iso`, you should create a `foo.cue`, and fill this in:

```
FILE "foo.iso" BINARY
   TRACK 01 MODE1/2352
      INDEX 01 00:00:00
```

After that, you can load the `foo.cue` file as a ROM. Note that this is a dirty hack and will not work on all games. Ideally, make sure to use rips that have cue-sheets.

If foo is a multiple-disk game, you should have `.cue` files for each one, e.g. `foo (Disc 1).cue`, `foo (Disc 2).cue`, `foo (Disc 3).cue`. To take advantage of Beetle's Disk Control feature for disk swapping, an index file should be made. Open a text file and enter your game's `.cue` files on it, like this:

```
foo (Disc 1).cue
foo (Disc 2).cue
foo (Disc 3).cue
```

Save as `foo.m3u` and use this file in place of each disk's individual cue sheet.

## Suggested Firmware

- sega_101.bin (85ec9ca47d8f6807718151cbcca8b964)
- mpr-17933.bin (3240872c70984b6cbfda1586cab68dbe)
- mpr-18811-mx.ic1 (255113ba943c92a54facd25a10fd780c)
- mpr-19367-mx.ic1 (1cd19988d1d72a3e7caa0b73234c96b4)

## Options

* CD Image Cache: loads the complete image in memory at startup
* Initial Scanline: sets the first scanline to be drawn on screen
* Initial Scanline PAL: the same, for PAL systems
* Last Scanline: sets the last scanline to be drawn on screen
* Last Scanline PAL: the same, for PAL systems
* Deinterlace Method: see the list above
* Improved Mesh Transparencies: software renderer only. Replaces the hardware's checkerboard stipple with a 50% blend. Turned off while the OpenGL renderer is on.

The GPU renderer options (these take effect when a game loads):

| Option | Values (default first) | What it does |
|---|---|---|
| VDP1 Renderer | Software, OpenGL (experimental) | Draws sprites and polygons on the GPU. At 1x it only compares with software and displays nothing new. |
| VDP1 Resolution | 1x to 8x | Output scale. Above 1x the picture is shown larger. |
| VDP1 Fill Gaps | disabled, enabled | Fills hairline cracks between polygons (above 1x). |
| VDP1 Triangles | disabled, enabled | Experimental. Draws opaque primitives as triangles (above 1x). |
| OpenGL VDP1 Mesh as Transparency | disabled, enabled | Mesh patterns shown half-transparent (OpenGL, above 1x). |

## Building

Build on the machine you will run the core on.

- `make HAVE_VDP1_HWR=1` gives `mednafen_saturn_hw_libretro.so`. On Windows, `make platform=win HAVE_VDP1_HWR=1` in an MSYS2 MINGW64 shell gives the `.dll`.
- iOS (experimental): on a Mac with Xcode, `make platform=ios-arm64 HAVE_VDP1_HWR=1` gives `mednafen_saturn_hw_libretro_ios.dylib`. It is built without the JITs (`WANT_JIT=0`), which iOS doesn't let an app run.
- Run `make clean` first if you change `HAVE_VDP1_HWR` between builds. Objects are built in the source tree, and make does not notice the flag changed.
- Installer for Batocera (maintainers): `tools/batocera/build_release.sh` builds the release files in a fresh clone, from Linux x86_64.

## Tests

- `python3 tools/check_lockfree.py`: builds the core and runs the thread, CD and CHD/ZIP I/O checks.
- `sh tools/mapped_readahead_test.sh`, `sh tools/save_writer_test.sh`: read-ahead and save writer.
- `sh tools/deinterlacer_test.sh`: the deinterlacer, needs no game.
- `VDP1_HWR_SYSDIR=<folder with the BIOS> sh tools/vdp1_hwr_test.sh 3000`: the renderer against software, on the HW core. Takes minutes. Check 8 also needs an interlaced game, through `VDP1_HWR_INTERLACED_GAME`. With `MDFN_SS_VDP1_HWR_GLES=1` it runs on OpenGL ES 3.0, the way iOS does.
- `sh tools/vdp1_hwr_lifecycle_test.sh`: the renderer when the app goes to the background at the worst moments, as on iOS, and its OpenGL ES 3.0 shaders. Needs no GPU, game or BIOS.
- On an iOS device, by hand, with logging to a file at level *Info*:
  1. *VDP1 Renderer* OpenGL at 1x: play a few minutes, close the content. The log must have `VDP1 hardware renderer: OpenGL (Apple ... GPU ...)` and end in `mismatched pixels=0`.
  2. At 2x or more: leave the app while playing and come back, several times; once also right after choosing a game, and once right after closing it. Also pull down the Control Centre while a game is loading: the app is inactive then, not in the background, and the log must not say that the renderer stopped. The app must still be there, and sprites must be enlarged again soon after coming back.
  3. Close the content, open a game with another core, then one with this core again.
- `sh tools/batocera/install_test.sh`: the Batocera installer and updater, against a fake Batocera root.
- `tools/headless_runner.c` is a small frontend for running games without a window. Its options are listed at the top of the file.

## Known limitations

- The GPU renderer is experimental. Triangles have known faults in some games.
- A polygon's corners reach the VDP1 as whole original pixels. Above 1x, a long edge can step where the game rounds its corners, for example in Sega Touring Car Championship. The renderer does not fix this, because the rounding is in the game's own code.
- Speed: above 1x, the enlarged picture costs CPU time on the VDP2 thread and GPU time. On one fast desktop GPU, 4x cost about 8% of the frame rate in Sonic R. On a weaker laptop, 3x and 4x were CPU-limited in an interlaced 704-wide game.
- Memory: 8x needs about 130 MB for the picture buffers, plus the deinterlacer history (about 130 MB for Adaptive, about 208 MB for FastMAD).
- Tested on Windows with RetroArch and OpenGL on an AMD GPU, and on a Batocera 44 x86_64 box. The Linux build has run on a Batocera box and in WSL2 (on Mesa's software OpenGL, and on the AMD GPU through Mesa's d3d12 driver). A native Linux desktop with RetroArch has not been tested.

## License and credits

Beetle Saturn is based on Mednafen's Saturn emulation and is licensed under the GNU GPL version 2 (see `COPYING`). The libretro port and this fork's changes keep the same license.
