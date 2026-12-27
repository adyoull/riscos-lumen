# Lumen

A photo library and non-destructive editor for RISC OS 5: one window with
a browser, a viewer, a split view and full screen, and an inspector beside
them.

![The Viewer](docs/guide/images/viewer.png)

Lumen keeps your photos in one library (projects, albums, smart albums and
stacks), helps you sort them (stars, flags, labels, captions, keywords,
search) and improves them without ever changing their files: white
balance, exposure, highlights and shadows, levels, curves, contrast,
saturation, colour by hue, split toning, noise reduction, sharpening,
vignette, glow, straightening, perspective and cropping, retouching and
brushes, or one of fifteen styles. Then it exports or prints them.

- **Download:** the latest release is on the
  [releases page](https://github.com/adyoull/riscos-lumen/releases).
- **User guide:** inside the zip as `!Lumen.Guide`, and on Lumen's icon bar
  menu.
- **Camera raw files:** with the LumenRaw plug-in (LibRaw), a separate zip
  on the same page.
- **HEIF and AVIF photos** (.heic, as phones take them, and .avif): with
  the LumenHEIF plug-in (libheif, FFmpeg's HEVC decoder and dav1d), also
  on that page.
- **WebP pictures** (.webp): with the LumenWebP plug-in (libwebp), also on
  that page.

I've used AI to help with this. The code, build scripts and documentation
were written with Anthropic's Claude as a coding assistant.

## What you need

- RISC OS 5.30 or later. Built for the Raspberry Pi 4, 400 and CM4; other
  ARMv7 machines with VFPv3 should work. NEON is used when the processor
  has it, with plain code (giving the same pictures) when it hasn't.
- SharedUnixLibrary 1.16 or later and ARMEABISupport, from PackMan.

## Installing

1. Install SharedUnixLibrary and ARMEABISupport with PackMan, if you
   haven't already.
2. Unzip `Lumen-0.0.51.zip` and copy `!Lumen` to where you keep your
   applications, for example `$.Apps.Graphics`.
3. For camera raw files, unzip `LumenRaw-1.7.zip`: it holds
   `!Lumen.Plugins.LibRaw`. Drag that `LibRaw` directory into Lumen's
   Plug-ins > Add plug-in window, or copy it into your
   `!Lumen.Plugins`.
4. For HEIF and AVIF photos, likewise unzip `LumenHEIF-1.4.zip` and add its
   `!Lumen.Plugins.HEIF` directory.
5. For Lens Correction's lens profiles, likewise unzip `LumenLens-1.0.zip`
   and add its `!Lumen.Plugins.Lens` directory.
6. For WebP pictures, likewise unzip `LumenWebP-1.0.zip` and add its
   `!Lumen.Plugins.WebP` directory.
7. Double-click `!Lumen`, and drag a folder of photos into its window.

## What it does

- Imports JPEG, PNG and TIFF photos and FITS astronomy pictures (raw files with LumenRaw, HEIF and AVIF
  photos with LumenHEIF, WebP pictures with LumenWebP), in the
  background, never copying or changing them; finds them again if they
  move; watches folders for new photos.
- Browses thumbnails in three sizes; a viewer with a 100% view and a
  round loupe; split view and full screen.
- Stars, flags, rejects, colour labels, captions and keywords; search,
  a rating filter and smart albums; versions and stacks.
- Adjustments in 16-bit linear light, with undo, before and after, Auto,
  presets, styles shown on the photo as you move down the list, and
  copying adjustments between photos.
- Layers: adjustments of their own on part of the photo, painted with a
  brush or set by a gradient or an oval (which can be turned), and
  retouching that paints out spots, wires and scratches.
- Lens correction (distortion, fringing and vignetting) from the
  LumenLens plug-in's 1,533 lens profiles, found from the photo; wavelet
  noise reduction with Auto.
- Double-clicking a photo in the Filer can open it in Lumen.
- Keeps where photos were taken (EXIF GPS) and shows them on a map in
  RiscOSM (Show on map, for photos, an album or a project); RiscOSM can search the library by place and
  words, and Ctrl-clicking a pin opens the photo in Lumen.
- Exports JPEG, PNG or TIFF at any size, in sRGB, Adobe RGB or Display P3,
  sharpened for the size, with EXIF, caption and keywords; prints to any
  RISC OS printer.
- Exports, imports and checks (and repairs) whole libraries.
- Keeps a working-size preview of each raw photo so it opens at once.
- Interactive help (!Help), Choices, an Activity window, and
  `!Lumen.Bench` to time it on your machine.

| | |
|---|---|
| ![Browser](docs/guide/images/all-photos.png) | ![Split View](docs/guide/images/split-view.png) |
| ![Styles](docs/guide/images/styles-preview.png) | ![Loupe](docs/guide/images/loupe.png) |

The photos in the screenshots and the guide are Andrew Youll's own
(copyright Andrew Youll).

## Layout

```
src/core/   portable C: catalogue (SQLite), EXIF, thumbnails, importer,
            recipe.c (adjustments as text), develop.c (the pipeline),
            geometry.c (turn, straighten, perspective, crop), autoadj.c
  fsys_riscos.c / fsys_posix.c   the filing system, RISC OS or Linux
  sqlite_vfs.c                   SQLite on plain POSIX calls, native paths
src/ui/     the Wimp front end: app, browser window, viewer, menus, looks
            (copy/paste and presets), sprites
tests/      test_core and test_develop (Linux and ARM/QEMU), test_ui and test_fsys
            (Fake RISC OS), bench.c (LumenBench), shots/ (make shots)
app/        !Run, !Boot, !Help, icons (app/icons/artwork.png; tools/mksprites.py makes the sprites)
third_party/sqlite/   SQLite 3.49.2 amalgamation
third_party/lcms2/    Little CMS 2.20 (MIT): monitor profiles, soft-proofing, ProPhoto RGB
```

Library on disc: `<Lumen$Library>` (default `<Choices$Write>.Lumen.Library`)
holds `Catalogue` (SQLite), `Thumbs` (256 subdirectories of JPEGs) and
`Previews` (working-size copies, the same way);
an exported or imported library may also have `Originals`, and a repaired
one `Catalogue-backup`.

## Building

Needs [riscos-crossdev](https://github.com/adyoull/riscos-crossdev) 1.20 with UnixLib 5.0.3.19's libunixlib.a and pthread.h in place of its own (1.21 will have them; `make prebuilt devkit`) and libjpeg-turbo
3.0.4 and libpng 1.6.44 built for four targets (`deps/build-deps.sh`), and
libtiff 4.7.1 (`deps/build-tiff.sh`):
RISC OS, x86-64, ARM Linux and 32-bit x86 (for the Fake RISC OS tests).

```
make RCD_DIR=/path/to/riscos-crossdev DEPS=/path/to/deps check all
```

`make check` runs test_core on x86-64 (with ASan/UBSan) and on ARM under
qemu-arm-aligntrap, test_ui and test_fsys against the Fake RISC OS, and
riscos-crossdev's checks on the RISC OS binary. `make` builds
`out/Lumen.zip`; `make plugin` the LumenRaw plug-in and LibRaw's source
zip (LibRaw built by `deps/build-libraw.sh`); `make heif-plugin` the
LumenHEIF plug-in and its sources zip (FFmpeg, dav1d and libheif built by
`deps/build-heif.sh`, `make test-heif` testing it on x86-64 and on ARM
with and without NEON); `make webp-plugin` the LumenWebP plug-in
(libwebp built by `deps/build-webp.sh`; `make test-webp` tests it the same
way); `make guide` the user guides as zips.

## Status

0.0.36 was the first public release. 0.0.37 expands and formalises the
plug-in API, so plug-ins can add photo formats (the first is LumenHEIF,
for HEIF and AVIF photos), and has simpler menus. 0.0.38.2 adds layers
(local adjustments with brushes, gradients and ovals), lens correction
(with the LumenLens plug-in's profiles), wavelet noise reduction, TIFF,
and double-clicking photos to open them in Lumen. 0.0.38.7 makes
opening, developing and layers quicker (with NEON where the processor
has it), adds a scratch disc that keeps raw photos developed at full
size, puts Choices in tabs, and hands raw and HEIF photos over in
memory instead of through the disc. 0.0.39 keeps where photos were
taken and shows them on a map in RiscOSM (Sine Nomine's OpenStreetMap
map), which can also search the library by place; 0.0.39.1 selects
photos as the Filer does (Adjust, Shift-click, and dragging a box),
and 0.0.39.2 fixes the Browser scrolling sideways when the Inspector is
hidden. 0.0.40 reads FITS astronomy pictures and stacks frames of the
night sky (FITS or, with LumenRaw 1.5, raw), lining them up by their
stars; the LumenWebP plug-in reads WebP pictures. 0.0.41 turns and flips photos
in the Browser and the Viewer, and reads DWARF telescopes' FITS
stacks the right way round. 0.0.42 lets you control how strongly a FITS
picture is stretched, and adds keys for flipping. 0.0.43 is built with UnixLib 5.0.3.12. 0.0.44 adds Sort by, and puts photos without a date taken in order by their file's date. 0.0.45 reads FITS pictures much faster and keeps them in the scratch cache. 0.0.46 works at 16 bits a colour (16-bit PNG, TIFF, FITS and raw), adds colour management and soft-proofing, sprites, FITS export, Combine photos, Texture, Clarity, Dehaze, Defringe and red eye, layer masks kept to tones or a colour, a slideshow, changing the date and place, finding duplicates and a catalogue backup, and uses the Pi's other cores with the MWC module (still being tested; without it Lumen works as before). 0.0.47 adds live overlays (one photo laid over another, blended, while you edit), Subtract, Multiply and Divide in Combine, and a better stretch for astronomy pictures: Core brings back a blown nebula core, Protect is an arcsinh stretch, Linked keeps the colours. 0.0.48 fixes Combine's name field, Overlay's Hide and Remove and the Choices tabs, and adds copying adjustments to the clipboard, Ctrl and the scroll wheel for fine slider changes, file type icons on thumbnails, folders to skip when importing, and solid save drags. 0.0.49 fixes a crash on clicking Taken or Location in the Info tab, adds pixel values under the pointer, Compare at 100%, a crop size tip, see-through tips, clicking File to open its directory, and stacking with a darks library. 0.0.50 is built with UnixLib 5.0.3.16 and, with MWC 1.17 or later, keeps the Viewer ahead of thumbnails and exports on the worker cores. 0.0.51 adds flats and bias frames to stacking, shares the stacking out across the worker cores, and takes away a FITS picture's sky gradient.
Lumen has
been tested on RISC OS 5.31 on a Raspberry Pi 4, and on RISC OS running on
Linux (RISC OS 5.31-5 under QEMU); its automated tests run on Linux
(x86-64, and ARM under QEMU with and without NEON).

## Plug-ins

Lumen reads JPEG, PNG and TIFF itself. Other formats come from plug-ins in
`!Lumen.Plugins`: LumenRaw for camera raw files, and format plug-ins
such as LumenHEIF and LumenWebP, whose `Plugin` file says which files they read. The
format plug-in API is in [docs/plugin-api.md](docs/plugin-api.md).

## Licence

Lumen is copyright (c) 2026 Andrew Youll and is released under the MIT
licence: see `LICENSE`. The LumenRaw plug-in's own code is MIT too; the
LibRaw library it is built with is under the LGPL 2.1 (or CDDL), and its
source ships with each release (`LibRaw-0.22.3-source.zip`). The
LumenHEIF plug-in's own code is MIT; libheif is under the LGPL 3 and
FFmpeg's libavcodec and libavutil under the LGPL 2.1 or later, dav1d
under its BSD licence, and their sources and the patches ship as `LumenHEIF-1.4-sources.zip`. The
LumenWebP plug-in's own code is MIT; libwebp is under its BSD licence. The
libraries built into Lumen keep their own licences, collected in
`app/Licences` (installed as `!Lumen.Licences`): SQLite (public domain), Little CMS (MIT),
libjpeg-turbo, libpng, libtiff, zlib and UnixLib (BSD-style, with LGPL parts:
Lumen's source is published so it can be relinked).
