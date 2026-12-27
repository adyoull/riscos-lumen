# Lumen changelog

## 0.0.51 (27 Dec 2026)

- Stack frames: flats and bias frames, as well as darks. Flats even out
  vignetting and dust shadows (a master flat, each flat brought to the
  same level first, kept as each pixel's gain); bias frames take the
  sensor's offset away from the flats, and from the lights when there
  are no darks. Frames dragged in are sorted by their FITS header's
  IMAGETYP or their name ("dark", "flat", "bias", "offset"), the others
  as the window's radio buttons say; light frames dragged in are left
  out. Clear dropped clears them all.
- Stacking shares its work out across MWC's worker cores: the master
  darks, bias and flat, moving each frame onto the reference, and the
  sigma-clipped averaging. On Linux, one extra core took the stacking
  of six 1920 x 1080 frames from 2.35 to 1.52 s; on a Pi 4 with MWC
  1.24 (three worker cores), 12 lights with 5 flats and 5 bias frames
  took 46.4 s in place of 58.8 s. Without MWC it's as before.
- FITS Stretch: Sky gradient, which takes away the glow of light
  pollution or the Moon: a smooth surface (a second-order polynomial in
  each colour) fitted to the sky between the stars, with cells much
  brighter than the sky (nebulae, galaxies) and those fitted worst left
  out, then taken away from every row read, the sky kept at its median
  level. The stretch is then made from the sky without it.

- A new icon, from the owner's artwork: a lens with a galaxy in its
  iris, the aperture blades in brushed metal. The sprites are made as
  Strada makes its own: 32 bits a pixel with a smooth (8-bit) mask, at
  the desktop's sizes (34 and 17 pixels), and a !Sprites11 for
  high-resolution modes. `tools/mksprites.py` replaces
  `app/make-icons.py`.

- Built with UnixLib 5.0.3.19. Its fixes since 5.0.3.16 include
  pthread_join (with mutexes left zeroed, and for a thread on another
  core that ended without pthread_exit), sigsuspend, poll and select
  keeping time on MWC's worker cores, and the desktop no longer stopping
  after a program repaired a memory fault.

## 0.0.50 (22 Dec 2026)

- Built with UnixLib 5.0.3.16 (riscos-crossdev 1.18). The plug-ins are
  unchanged.
- MWC 1.17 and later: Lumen's worker threads get priorities. The Viewer's
  band helpers run above normal (+4), and the thumbnail and export
  workers below (-4), so with MWC 1.18 a redraw starts at once even when
  every worker core is busy making thumbnails. With an older MWC, or none,
  nothing changes. `Lumen$NoPriority` leaves them all at normal.
- The worker threads are named in !Cores ("Lumen worker 1", "Lumen
  bands 1"...). They never were: the names were asked for through a weak
  reference, which a static link doesn't fill in.
- The Activity window says at the start how many worker cores Lumen has,
  and why there are none if there aren't.

## 0.0.49 (21 Dec 2026)

From Chris Terran's notes on 0.0.48:

- Fixed: clicking Taken or Location in the Info tab crashed Lumen ("UnixLib
  detected recursion", or a frozen machine). The Date and place window's
  block had its title's flags in the sprite area word, so the Wimp looked
  for its option icons' sprites at &119 (since 0.0.46). The UI tests now
  check every window's sprite area.
- Fixed: choosing Stack frames again while stacking corrupted Lumen's
  stack (Wimp_GetWindowState into one word).
- Fixed: when a stacked picture or an export couldn't be written (a full
  disc, a network share's error), the unfinished file was left behind,
  still open, and couldn't be deleted until Lumen quit. Its handle is now
  closed and the file deleted. Stacking also finds a full disc before it
  starts, not at the end.
- FITS: DET-TEMP (as in the DWARF Mini's headers) read as the sensor's
  temperature, for matching darks.
- Stacking with a darks library: darks at several exposures, gains or
  temperatures make a master each, and each light gets the nearest (from
  its FITS header; a DWARF's darks from their names, as
  dark_exp_15/000000_gain_50_bin_1_12C_stack_7). Only the masters a light
  needs are made; the summary and the Activity window say which.
- Pixel values (N, or View > Pixel values; 0-255, per cent or 0-1
  linear): a small tip following the pointer with where it is in the
  photo and its colour there in the photo and now; the preview's values
  fitted to the window, the photo's own at 100%.
- Compare at 100%: both photos at 100% showing the same part, panning
  together (the pinned one exported into memory at full size, in the
  background); each photo named under it.
- Cropping: a small tip by the crop's bottom right corner gives its size
  and corners in the photo's pixels, only while the crop tool is on.
- Info: click File to open the Filer window it's in.
- The tips and the notes on the photo (the crop's instructions, Before,
  100%) are see-through: dark grey mixed into the picture behind them, in
  32-bit colour modes (solid elsewhere).

## 0.0.48 (14 Dec 2026)

From Chris Terran's notes on 0.0.47:

- Fixed: typing in Combine photos' (and Stack frames') name field said
  "Wimp may have gone wrong": its validation string ended in a lone
  backslash, which escaped its end. The UI tests now check every
  indirected icon's validation string.
- Fixed: the Overlay group's Hide did nothing and Remove pressed White
  balance's Pick (link ids 8 and up ran into the next group's).
- Fixed: Choices' Library tab had a stray tab outline top left (the
  Colour tab's, drawn round the scratch label's place), and clicking the
  Colour tab did nothing (since 0.0.46). The tabs' names are now Wimp
  icons, so they suit any window background; the Export tab's formats
  and Quality, and the Colour tab's notes, no longer run into each other.
- Copy adjustments also puts the look on the desktop's clipboard (the
  RISC OS clipboard protocol), as text, to paste into Edit, StrongED or a
  web page.
- Ctrl or Shift and the scroll wheel over a slider: a step a notch, for
  fine adjustment. The inspector asks for Scroll_Request, extended ones
  too (window flags byte 39 bit 1: else RISC OS 5 scrolls it for the
  wheel itself), and scrolls itself as the Wimp would; Shift's wheel
  comes as a sideways change.
- Thumbnails show their file's type as a small icon on the bottom left
  (the Wimp's small_xxx, or file_xxx at half size), so long names cut
  short can still be told apart; Thumbnail size > File type icons turns
  them off (kept in Choices). A type the desktop has no icon for (FITS,
  on some machines) gets none.
- Choices > Library: Skip folders, directories not looked in when
  importing or looking through watched folders (by name, any case;
  "Thumbnail" to begin with, a DWARF Mini's).
- Save boxes (Export, Export as library) drag their icon solid with
  DragASprite when solid drags are set in Configure.
- Guide: the order adjustments are made in (Chapter 10), and the above.

## 0.0.47 (13 Dec 2026)

- A live overlay (Selection > Overlay photo): another photo in the
  library laid over the one in the Viewer as it's edited, as Combine does
  once: the one clicked last goes on top. The Viewer's new Overlay group
  names it and has Blend (Screen, Add, Lighten, Subtract, Multiply,
  Divide) and Opacity, with Hide/Show and Remove. Each photo keeps its own
  adjustments; the overlay is laid over the finished picture (in sRGB, as
  a paint program does), centred on the photo before its geometry, so a
  crop or a turn takes it along. It's kept in the recipe ("overlay id=
  mode= opacity="), and the Viewer, 100%, the loupe, exports, prints and
  thumbnails all have it. (Called Overlay, not Layer, so it isn't taken
  for the Layers button's painted adjustments.) layer.c; export's
  EXPORT_MEMORY.
- Combine photos: Subtract, Multiply and Divide too.
- FITS Stretch: Protect (0-100; 0 the auto-stretch as before): above 0
  an arcsinh stretch, nearly straight just above the sky and bending over
  gently, white reached 30 to 300 times the sky's noise above it, so a
  bright nebula core (NGC 1333's, M42's) keeps its shape instead of being
  squeezed up to a white glow; no clip below the sky. And Linked (Off/On):
  every colour stretched alike from its own sky, rather than each by its
  own noise, so a noisier blue isn't paled (a DWARF's nebulae came out
  green). On a DWARF's NGC 1333, its starless FITS with Linked, Protect
  50, Saturation and Clarity, and its stars-only JPEG laid over it with
  Add, came within a few levels of a PhotoDesk version.
- FITS Stretch: Core (0-100, 0 none): the picture's bright parts (found
  from it as stretched, blurred) stretched by an arcsinh curve of their
  own, colours linked, blended into the rest, so a look you like keeps
  everywhere else and only a blown nebula core comes back, with its
  colour, and its detail brought out (an unsharp mask of about half a
  percent of the picture, there only). fits_core16.
- Sharpen's Radius goes to 12 (was 3): at 6 to 10 it is the unsharp mask
  astrophotographers use for local contrast.

## 0.0.46 (11 Dec 2026)

- Built with UnixLib 5.0.3.13-rc69 (was rc31): LumenRaw 1.7 and
  LumenHEIF 1.4 too. Checked on the Pi with MWC 0.46c and with MWC
  unloaded (the same pictures and the same exported files).
- An export's activity line names the plug-in that read the photo
  (LumenHEIF, not always LumenRaw).
- Less memory at 100% and in the loupe: the full-size photo is kept as
  read, and spots, layers, texture, clarity, dehaze and defringe are
  worked out for the part looked at only (with a margin as wide as they
  reach, and every spot that reaches into it with its source), instead
  of keeping a second, retouched copy of all of it: 72 MB less for a
  24-megapixel JPEG with any of those, 144 MB for a raw. The pixels are
  exactly the whole photo's (tested against it: spots chained through
  each other's sources, painted spots, red eye, layers with clarity,
  sharpness and ranges, the whole picture's adjustments; 8 and 16
  bits). retouch_part_make, geom_region16_win, geom_region_rgb8_win.
- Layers' masks can be kept to some tones or a colour: Tones (above 0
  the lighter parts, below 0 the darker) and Hue with Hue width, under
  each layer's sliders, with soft edges. The layer's line says so ("light
  tones", "blues") and Show mask shows it.
- Slideshow (D, or Selection > Slideshow): the selection, or every photo
  shown, full screen one after another, round again. Space pauses, Left
  and Right go back and on, Up and Down a second more or less each (1 to
  60, kept in Choices as slide_seconds; 5 to begin with), Escape, Return
  or D ends. Each photo's time starts once it's shown.
- Date and place (Selection > Date and place..., or a click on the Info
  tab's Taken or Location line): move the selected photos' date by as
  much as the first one's is changed (or give them all one date), give
  them a latitude and longitude or take it off, or put back the camera's.
  The file isn't changed; the Info tab says "(changed here)", re-reading
  a photo (relinking it) leaves the change alone, and exports write the
  new date and a GPS block in their EXIF instead of the camera's, with
  ImageHistory (and XMP photoshop:History) saying so: "Changed in Lumen
  0.0.46: date taken (the camera said ...); place". Software is Lumen's
  as on every export with EXIF.
  Catalogue schema 9 (original.edited, camera_taken, dhash, dmask).
- Show > Find duplicates: a fingerprint of each thumbnail (a difference
  hash, with a mask of its clear-cut bits so that a plain sky's toss-ups
  don't count; kept in the library), worked out in the background, and the
  photos that look the same as another put in the album Possible
  duplicates. Photos taken at different seconds aren't counted, nor a
  folder's burst frames, nor FITS pictures, nor plain ones.
- Sprites (RISC OS's own pictures, filetype &FF9) are read and written
  (asked for by Chris Terran). Lumen reads sprites of 2, 4, 16 and 256
  colours (with their palette, or the desktop's colours), 32 thousand
  (1:5:5:5, 5:6:5, 4:4:4:4) and 16 million colours, in old screen modes
  and new ones, with a mask (a pixel's worth, one bit, or an 8-bit alpha
  channel: masked parts on Lumen's grey). A file of several sprites shows
  its biggest; sprites smaller than 64 pixels (icons) aren't imported,
  and applications' !Sprites are never looked at. Old modes with
  oblong pixels (mode 12's) are made square. The Info tab says the
  sprite's colours, name, resolution and mask.
- Export (and Choices > Export) has Sprite: a 32-bit sprite at 90 dpi,
  named after the file, which Paint shows. Always sRGB, without the
  camera's details.
- The File types window lists Sprite (not ticked to begin with).
- Colour management, with Little CMS 2.20 (MIT), built in:
  - Choices has a Colour tab: your monitor's ICC profile, so photos, 100%,
    the loupe and the Browser's thumbnails show their colours rightly on
    a wide-gamut screen; and your printer's or paper's profile (RGB or
    CMYK), its intent (Perceptual or Relative colorimetric) and the gamut
    warning. Drag a profile onto its field; Lumen says what it is.
  - Soft-proofing: Y in the Viewer (or View > Soft proof) shows the photo
    as that printer will print it; with the gamut warning, the colours it
    can't reach in magenta. The title says "(soft proof)".
  - Export (and Choices) has ProPhoto RGB beside Adobe RGB and Display
    P3, with its profile; ProPhoto photos are read rightly too.
- FITS stacks from a DWARF mini (and other cameras that add an offset)
  are stretched again (found by Chris Terran with NGC 1333): their sky
  sits nearly a third of the way up the range, so Lumen took them for
  pictures already stretched and showed them as they were: a flat grey
  (or green, for the camera's own colours), the nebula only a few dozen
  steps of 65,535 above it. A picture is now shown as it is only when
  its sky is bright and its noise wide, as a stretched one's is.
- 16 bits a colour: 16-bit PNGs and TIFFs, FITS pictures and raws from
  LumenRaw 1.6 are read, shown and adjusted at 16 bits (they were read at
  8), so a faint nebula stretched hard or shadows pushed up stay smooth
  instead of banding. The tone tables are read between their entries.
  Exports can be 16-bit PNG or TIFF (the 16 bits option); a JPEG made
  from a 16-bit photo is adjusted at 16 bits and saved at 8. Previews of
  16-bit photos are kept as 16-bit PNGs. The new work uses NEON where it
  can (tone tables, 16-bit sharpening, conversion to 8 bits, the TIFF
  writer, PPM reading), giving the plain code's results exactly. Asked
  for by Chris Terran, whose curves on a DWARF's faint nebula lost all
  detail.
- FITS pictures of floating point and 32-bit integers are read and
  stretched at full precision (floats, made smaller as floats, the
  stretch worked on the values, with NEON); their median and spread are
  measured from the values, not 65536 steps. 8 and 16-bit integer FITS
  (a DWARF's) are exact at 16 bits and stay on the quicker 16-bit path.
  A big floating-point FITS (over 4 million pixels) read at full size
  was stretched twice and came out nearly white: fixed (found in
  review).
  Also fixed: a floating-point FITS without DATAMIN/DATAMAX whose values
  weren't 0-1 had its channels' samples muddled when the range was
  found (the stretch was worked out from the wrong colours).
- Exports can be FITS: RGB, 32-bit floating point, the picture as
  shown, for Siril and other astronomy programs.
- LumenRaw 1.6: develops raws at 16 bits a colour for Lumen 0.0.46 and
  later (a ninth argument, DEPTH 16, to decode; older Lumens get 8).
- Each time it starts, Lumen checks its catalogue and, if it's sound,
  keeps a copy of it as Backup (replacing the last one; the old copy is
  set aside first, so a crash then still leaves one). The copy is
  offered back only if it's sound itself, and a damaged catalogue kept
  before is never put over (Damaged, Damaged1...). If the computer freezes
  or loses power as Lumen writes and leaves the catalogue damaged, Lumen
  says so as it starts and offers to put the copy back, so only that
  session's work is lost (Chris Terran lost his whole library to a
  frozen 4te2). The catalogue is also written with SQLite's
  synchronous=FULL now, so a change is on the disc before Lumen goes on.
- Selection > Combine photos... lays one photo over another with a
  blend mode, Screen, Add or Lighten, as a paint program's layers do
  (asked for by Chris Terran, who takes the stars out of his DWARF's
  pictures to work on the nebula and puts them back in PhotoDesk). Each
  photo is used with its adjustments; Swap changes which is over which;
  the result, a PNG beside the first, comes into the library. A second
  photo of a slightly different size is centred on the first.
- New adjustments:
  - Presence (after Enhance): Texture (fine detail, up or down, without
    sharpening edges or noise), Clarity (bigger shapes, mid-tones only)
    and Dehaze (a dark-channel estimate of the haze in each part, with a
    guided filter so edges stay clean; below 0 adds haze).
  - Defringe (after Lens Correction): takes the purple and green fringes
    out along strong dark-against-bright edges, leaving colours away
    from an edge alone.
  - Retouch has Red eye: click on an eye and its red pupil goes dark,
    keeping the catchlight and the skin.
  - Photo > Adjust > Straighten automatically finds the photo's longest
    nearly level or upright line (a Hough transform of its edges) and
    sets Straighten to level it.
- Export has Add extension (ticked to begin with): names get photo/jpg
  (/png, /tif, /spr, /fits) unless they have one, and saving one photo
  over a file that's there asks first (asked for by Chris Terran).
- The icon bar menu opens with its bottom 96 OS units up, as the style
  guide says (it was placed for 7 items; it has 9).
- The other cores: on a Raspberry Pi 4 with MWC loaded, thumbnails,
  exports and Combine photos' two exports run on the three worker cores,
  several at once, while the desktop carries on on the first (on a Pi 4,
  20 12 MP JPEGs: thumbnails in 7 s rather than 10, full-size exports in
  17 s rather than 34). A worker makes no calls to the filing system of
  its own: the photo is read into memory, and the file made in memory,
  by the main thread. Bigger file buffers speed up exports without MWC
  too (57 s before). Without
  MWC nothing changes. Lumen$NoMWC turns it off; Lumen$Workers uses fewer
  cores. Built with UnixLib 5.0.3.13-rc25 (riscos-crossdev 1.15-mwc2,
  its libraries rebuilt with the new headers). The tables Lumen makes when
  first wanted are made under a lock, and the buffers that were static
  (developing's rows, curves, export headers, EXIF, FITS statistics,
  retouch) are now each call's own; libtiff's messages are each file's
  own; the ProPhoto transforms have no shared cache. make check runs the
  tests with three worker threads too, and under ThreadSanitizer.
- Built with UnixLib 5.0.3.13-rc31 (its deeper malloc cache for the
  worker cores). On the Pi the timings are the same as with rc25 within
  noise (mtbench v, x and f): Lumen's band work hardly allocates.
- FITS on every core: a change of Stretch or Black point (the picture
  stretched again from its linear pixels), the conversion to linear, the
  Highlights & Shadows and glow maps and the Viewer's half-size copy are
  shared out too. On a Pi 4 with Chris Terran's DWARF mini pictures
  (NGC 1333, M45, M31): a stretch change in 0.025-0.043 s rather than
  0.048-0.132, developing and sharpening in 0.04-0.08 s rather than
  0.15-0.28; the same pixels (mtbench f). Opening one (reading the file
  and measuring it, 1.5-2.5 s) is still on one core.
- Adjustments on every core: with MWC, the Viewer's work is shared out
  across all four cores at once, the first core working too (band
  helpers on the workers, mt_bands). Moving a slider redraws the
  half-size picture that much sooner; the full picture, 100% and the
  loupe follow sooner too. On a Pi 4, a 12 MP photo straightened,
  developed and sharpened: straightening 1.71 s to 0.47, developing 0.85
  to 0.21, sharpening 0.56 to 0.16; the half-size picture developed in
  0.10 s rather than 0.23 (mtbench v). The same pixels as on one core.
  Noise reduction is shared out too, but gains little yet (0.88 s to
  0.80 at half size: it streams through four big float buffers per
  layer). A single export alone on a worker shares its rows out: a 12 MP
  16-bit TIFF with noise reduction, sharpening and straightening in 15.1
  s rather than 19.7 (decoding and compressing are still on one core).
  Lumen$NoBands set before Lumen starts keeps all this on one core, to
  compare.
- LumenRaw 1.7 and LumenHEIF 1.4 use the other cores too. LumenRaw's
  LibRaw is built with OpenMP (GCC 10's libgomp ported to MWC, from the
  SolveSpace work), so AHD and PPG demosaicing run on all four cores: a
  12 MP raw developed in full in 6.6 s rather than 10.6. LumenHEIF
  decodes a phone photo's tiles three at a time on the workers (its own
  small pool, heif_image_handle_decode_image_tile, each tile made RGB and
  sRGB as it's done and put in place through the photo's irot, imir and
  clap), and makes it smaller for the screen in bands on every core: an
  iPhone's 12 MP photo at screen size in 2.1 s rather than 3.3. The same
  pixels either way. FFmpeg is now built with pthreads, libheif with its
  threads, dav1d's threads are used for AVIF of one piece. Both honour
  Lumen$NoMWC and Lumen$Workers. deps/build-libraw.sh and build-heif.sh
  take RCD, OUT and (LibRaw) GOMP.

## 0.0.45 (1 December 2026): faster FITS, FITS in the scratch cache

- FITS pictures are read much faster (Chris Terran found a session of
  them slow from a NAS: about 50 seconds a thumbnail). Lumen read a
  FITS file a row at a time, one read and one seek for each row of each
  colour: about 6,500 of each for a 3840 x 2160 colour stack, and on a
  network drive each is a trip to the server. It now reads half a
  megabyte at a time (about 150 reads for that picture), and samples the
  sky for the stretch in 16 bands rather than 256 rows apart. On a
  Raspberry Pi 4's SD card a 50 MB picture's thumbnail took 8.5 seconds
  and now takes 2.8; a 12 MB one, 2.7 and 0.8.
- Changing a FITS picture's stretch (Amount, Black point) no longer
  reads the file again: Lumen keeps the picture as read, before it's
  stretched, and stretches that again (0.01 seconds instead of the whole
  file).
- FITS pictures shown smaller (thumbnails, the Viewer) are made smaller
  first and stretched after, which is a little smoother in the sky.
- FITS files are kept in the scratch cache (Choices > Previews and
  scratch), as raw photos are: a copy of the file is written there while
  Lumen reads it the first time (its thumbnail, as it's imported), and
  read instead of the file after, for the Viewer, 100%, exporting and new
  thumbnails. From a NAS only the first read goes over the network
  (Chris Terran set a scratch directory on his SSD and found nothing put
  there for FITS). A changed file's copy isn't used; one more than half
  the cache's size isn't made.

## 0.0.44 (28 November 2026): Sort by, photos in file-date order

- Photos without a date taken (no EXIF date: scans, pictures saved by
  other programs, a print shop's CD of renamed photos) are put in order
  by their file's date, then name, among the photos that have one,
  instead of all coming last by name (asked about by Matthew Phillips:
  his mother's Boots CDs, CNV00001/JPG... in CD01 to CD14, came out
  mixed together). A date of 0000:00:00 (a camera whose clock was never
  set) counts as none. Libraries already made sort this way at once.
- Sort by, on the Browser's menu: Date taken (the usual), Name, File
  date, Date imported or Rating (best first), and Reverse order. Photos
  in a stack stay together; Lumen remembers the choice.

## 0.0.43 (26 November 2026): UnixLib 5.0.3.12

- Built with riscos-crossdev 1.14 and its UnixLib 5.0.3.12
  (riscos-unixlib), which fixes threads, memory and sockets, keeps its
  data word aligned (a program could stop before it started on a Pi),
  and makes its string, number and thread functions 2 to 10 times
  faster. In Lumen that shows in text work: searching the
  library's words, and reading and writing photos' adjustments. Editing
  pictures is Lumen's own code and is unchanged.

## 0.0.42 (24 November 2026): controlling the FITS stretch, flip keys

- Rotate and flip shows its keys on the menus ([ and ] to turn, which
  the Wimp doesn't set at the right by itself), and flipping has keys:
  H flips horizontally and U vertically (upside down), in the Browser
  (the selected photos) and the Viewer.
- A FITS picture's auto-stretch can be controlled (asked for by Chris
  Terran): the Stretch group, at the top of a FITS picture's
  Adjustments, has Amount (100% the full auto-stretch, down to none) and
  Black point (a darker or lighter sky). The Moon, which the
  auto-stretch blew out to a white disc, and a galaxy's over-bright sky
  can be toned down. The stretch is made as the picture is read, at its
  full depth, and kept with the photo (copied and pasted like any
  adjustment; Auto leaves it alone).

## 0.0.41 (23 November 2026): rotating and flipping, FITS fixes

- Photos can be turned in the Browser: [ and ] turn the selected photos
  (or the focused one) a quarter left and right, and so does
  Selection > Rotate and flip > Left or Right. The crop turns with each photo,
  its other adjustments are kept, and the thumbnails are made again.
- The Viewer's Photo menu has Rotate and flip > Left and Right, beside Crop
  ([ and ] and the Geometry group's -90 and +90 did it before).
- Photos can be flipped, left to right or top to bottom: Rotate and flip
  > Flip horizontally or Flip vertically, on the Selection menu and the
  Viewer's Photo menu. The crop, straightening and perspective flip with
  the photo.
- FITS (thanks to Chris Terran's DWARF mini pictures):
  - A file typed FITS (&6A3) is imported even without a /fits extension
    (a DWARF mosaic wasn't), and a stack is saved typed FITS. Lumen
    offers to open FITS files when double-clicked.
  - Which way up: without ROWORDER, a picture whose header gives its
    place in the sky (WCS) is shown as the sky looks, not mirrored, and
    DWARF's pictures are shown top row first. DWARF's stacks came out
    upside down (mirrored).
  - A stack saved as integers whose values are only a few steps apart
    (DWARF's Pleiades, its stars removed) was shown flat grey: more than
    half its pixels were at the median, so it looked flat. It is now
    stretched like any other.

## 0.0.40 (21 November 2026): FITS pictures, and stacking them

- Selection > Stack frames... stacks FITS frames of the night sky: dark
  frames (dragged into the window) made into a master dark and taken
  away; each frame's stars found and matched to the frame with the
  most (by triangles of stars, RANSAC and least squares: shifts, turns,
  meridian flips); frames that can't be lined up left out, saying why;
  then averaged with Winsorized sigma clipping, which leaves out
  satellites, planes and hot pixels. It runs in the background; the
  stack (a 32-bit floating-point FITS file) is saved beside the lights
  and comes into the library.
- Raw files can be stacked, lights and darks, with LumenRaw 1.5: its
  new cfa command hands Lumen the sensor's data untouched, as a FITS
  frame, read into a StackWork directory beside the lights and removed
  after.

- Lumen reads FITS pictures (.fits, .fit, .fts), as astronomy cameras,
  capture programs (N.I.N.A., SharpCap...) and stacking programs (Siril,
  DeepSkyStacker) save them: grey, RGB (three planes), or a camera's
  colour mosaic made into colour when the header gives its Bayer pattern;
  8, 16 and 32-bit integers and 32 and 64-bit floating point, with BZERO
  and BSCALE; in the primary HDU or an IMAGE extension. Compressed FITS
  (fpack) isn't read, and says so.
- Linear pictures (a nearly black sky) are stretched for the screen as
  Siril's and PixInsight's auto-stretch does: from each channel's median
  and MAD, a shadows clip and a midtones balance that puts the sky at a
  quarter. Each colour is stretched on its own, so the sky comes out
  grey. Already-stretched pictures are shown as they
  are.
- Rows: bottom up, as FITS has them, unless ROWORDER says TOP-DOWN.
- The Info tab shows a FITS header's object, frame type, date, exposure,
  frames stacked, telescope, focal length, camera, filter, ISO or gain,
  sensor temperature and software; SITELAT and SITELONG give its place on
  the map. The date taken, camera, exposure, ISO and focal length go into
  the library, as for a photo.
- A colour mosaic is read two by two to a pixel for thumbnails and the
  Viewer (four times quicker), and demosaicked bilinearly for 100%, the
  loupe and exports.

- A new plug-in, LumenWebP 1.0 (libwebp 1.6.0, with NEON where the
  processor has it), reads WebP pictures (.webp): lossy and lossless,
  with transparency; an animated one shows its first frame.

## 0.0.39.2 (18 November 2026): fixes from Matthew Phillips

- Hiding the Inspector (I, or its button), or making the window
  narrower, could leave the Browser's photos scrolled sideways: shifted
  left with a gap on the right and the first ones out of sight. The
  Browser's scroll offsets were left unset in the Browser layout; it now
  never scrolls sideways and keeps its own place.
- Dragging a box with Adjust toggles the photos it touches, as the
  Filer does, so a selection can be trimmed.
- Show on map started RiscOSM with Filer_Run <RiscOSM$Dir>, which the
  Filer took as the name of a directory to open; Lumen now gives it
  RiscOSM's path.
- The guide's toolbar picture shows Undo dark after a change (in the
  Viewer, where Undo works), as its caption says.

## 0.0.39.1 (17 November 2026): selecting like the Filer

- Selecting photos in the Browser works more like the Filer:
  - drag a box from the space between photos to select those it
    touches (Select: a new selection; Adjust: added to it; toggled from
    0.0.39.2);
  - Shift-click selects the photos from the one in focus to the one
    clicked;
  - selected photos are shaded blue, so it's clear which they are (the
    grey before was easy to miss, so Adjust-click seemed to do nothing).
- RiscOSM showed a photo's height in millimetres as metres (600 m read
  600000 m). Lumen no longer sends the height with each photo; RiscOSM
  reads it from the photo's own EXIF.

## 0.0.39 (16 November 2026): photos on maps, with RiscOSM

- Lumen keeps where each photo was taken, from its EXIF GPS: latitude
  and longitude (in ten-millionths of a degree, as OpenStreetMap's), the
  height and the way the camera faced. The Info tab shows it as
  Location. Photos already in the library are read for it in the
  background (and raw and plug-in photos once their plug-in has said
  where their EXIF is); a photo found again after moving is read again.
- Show on map (Selection and Photo menus) sends photos to RiscOSM (Sine
  Nomine's OpenStreetMap map): Lumen asks it to open a map framing them
  all (OpenMap: a box round them with a margin, or centred on one photo
  or a close group, titled with the album's or project's name), then
  puts each photo on that map as a pin with its thumbnail. A RiscOSM
  that doesn't answer OpenMap is asked for a map by the first photo.
  Lumen starts RiscOSM if the Filer has seen it.
  Ctrl-clicking a pin in RiscOSM opens the photo in Lumen. Menu over a
  project or album (folder and smart albums too) in the Library tab has
  Show on map, for all its photos.
- RiscOSM can search the library ("Lumen photos") by the map's area, a
  point and radius, and words, a page at a time.
- RiscOSM gets a JPEG it can read: the original if it is an unadjusted
  JPEG, else one made for it (1024 pixels, with the adjustments and the
  EXIF), kept in <Wimp$ScrapDir>.LumenMap until Lumen quits.
- All through Sine Nomine's GeoData messages (DescribeDatasets,
  DatasetDetails, FetchData, TransmitData, FetchFile, DisplayInfo,
  Status). Choices (Export tab) has Maps: whether map programs may
  search the library.
- Captions and keywords in a JPEG's IPTC block (as Photoshop and many
  other programs write them) are imported, when it has no XMP ones.
- Catalogue schema 8 (geo, lat, lon, alt and bearing for each
  original).

## 0.0.38.7 (7 November 2026): raw and HEIF photos quicker, with LumenRaw 1.4 and LumenHEIF 1.3

- 100% and the loupe ask LumenRaw 1.4 for its faster demosaicing (PPG,
  about three times quicker in all); exports still ask for the best
  (AHD). The scratch cache keeps each apart, and a best picture kept
  serves 100% too.
- With no scratch directory, a plug-in's picture is handed over in
  memory (a dynamic area, only while it's passed over) instead of being
  written to the scrap directory and read back: with the photos on an
  SD card, 36 MB each way for a 12 MP photo. Pictures left behind (if
  Lumen stopped first) are removed when it next starts.
- LumenRaw 1.4 reads the raw file in one go (quicker from an SD card or
  a network share). LumenHEIF 1.3 makes 8-bit 4:2:0 photos RGB itself,
  with NEON, and makes thumbnails without a division for each pixel.
- The plug-in API's decode takes QUALITY and MEMORY after NOISE
  (docs/plugin-api.md); older plug-ins ignore them and work as before.

## 0.0.38.6 (7 November 2026, not released on its own): a scratch disc, and Choices in tabs

- Scratch: a directory, chosen in Choices, where Lumen keeps raw photos
  (and format plug-ins' photos) at full size as the plug-in developed
  them, so 100%, the loupe and exporting don't wait for LumenRaw again.
  Up to so many MB (2048 to start with; a 12 MP photo takes about
  36 MB), the least recently used going first; Discard empties it. Kept
  by the file (its path, size and date), the plug-in and the raw noise
  reduction, so a changed file or setting is developed afresh. Lumen
  keeps its files in a LumenCache directory inside the one chosen, and
  the plug-ins' own working files go there too (so a picture is kept by
  renaming it). Empty (as before): none, and the scrap directory.
- An export at full size asks for all of the photo (it asked for its
  size, which comes to the same, but now its picture can be kept).
- Choices is in three tabs: Library (where it is, thumbnails, checking
  files, watched folders), Export, and Previews and scratch. Tab and
  Shift-Tab go round them. A directory dropped on the window is the
  scratch directory on that tab, else the library; a file is left alone.

## 0.0.38.5 (6 November 2026, not released on its own): NEON for developing and layers

- Developing (develop_rows) has a NEON version: tone, saturation,
  vibrancy, the vignette, Highlights & Shadows and glow four pixels at
  a time (Hue Saturation and Lightness, black and white and split
  toning stay with the plain code). The tables it looks in (the tone
  curves, linear to sRGB) are still looked up a pixel at a time, as
  NEON has no way to gather them.
- Layers have a NEON version, on 16-bit (the Viewer's copies) and 8-bit
  (the full size) pictures: exposure, temperature and tint, tone
  (contrast, highlights, shadows, clarity, sharpness) and saturation
  four pixels at a time, in the same order as the plain code. The square
  root and the division in tone are still worked out a pixel at a time,
  so the results are exact.
- Both give exactly the plain code's pixels (and the develop's
  histogram); the tests compare them adjustment by adjustment, on ARM
  with NEON on and off.
- LumenBench times developing (9 adjustments) and a layer with every
  slider, at half size and on 12 MP, plain and NEON.

## 0.0.38.4 (6 November 2026, not released on its own): quicker opening and developing

- Opening a JPEG: the box filter that scales the decoded photo to the
  working size (and thumbnails to theirs) divides by multiplying, as
  ARMv7 has no divide instruction (exactly the same pixels). On the
  test bed this part went from about 150-230 ms to 80-90 ms.
- Developing: the pixel step is inlined into each loop; hue for Hue,
  Saturation and Lightness is found without a division; Highlights &
  Shadows and Glow work out their gains along each row once, in
  integers, instead of in double precision at each pixel; the vignette
  is an add and a look in a table; the Highlights & Shadows and glow
  map is summed in integers. On the test bed the proxy with saturation
  went from 83-95 ms to 50-58 ms, and the half size with every
  adjustment from about 140 ms to 58 ms.
- LumenBench also times the other adjustments at half size, added one
  after another (vignette, Highlights & Shadows, glow, Hue Saturation
  and Lightness, black and white, split toning), and what each adds.

## 0.0.38.3 (6 November 2026, not released on its own): the lens database read in the background

- Lens Correction's database (the LumenLens plug-in's) is read in the
  background soon after Lumen starts, or when the plug-in is added, a
  slice at a time between other work, so it's there before the first
  photo wants it. Asked for before it's all read, the rest is read at
  once, as before.
- It's read 64 KB at a time instead of in small pieces, which is quicker
  from an SD card and much quicker over a network.

## 0.0.38.2 (6 November 2026): layers faster again

- Gradients and ovals are worked out along each row of the photo, from
  their shape, instead of on a grid of up to 2048 cells and read back
  from it: an oval only where it crosses each row. With brush strokes
  on a layer the grid stays, but its cells are as coarse as the
  narrowest fading edge allows (a quarter of it), and it's read a row
  at a time. A turned oval no longer works out its turn at every pixel.
- While a layer's slider or handle is dragged, the layers below it (and
  the spots) are kept from the start of the drag: each step redoes only
  that layer and those above it.
- 8-bit pictures (the full size, at 100% and in the loupe) are written
  back in one look in a finer table; what a layer leaves alone comes
  back exactly as it was.
- LumenBench times layers: an oval, a turned one, a gradient, a brush
  stroke and an oval with every slider, at half size, on the working
  copy and on a 12 MP full size. On the test bed (emulated), an oval at
  half size went from 86 to 47 ms, a gradient from 154 to 40, a brush
  stroke from 115 to 35, and the 12 MP full size two to five times
  quicker.

## 0.0.38.1 (6 November 2026, not released on its own): faster layers, and turning ovals and gradients

- Layers are faster. Dragging a layer's slider or a gradient's or
  oval's handle shows the change on the half-size copy as you go, and
  the full photo is done once you let go. A change to a layer no longer
  sends a raw photo back to LumenRaw: the full-size picture (at 100%
  and in the loupe) is kept as it came and the layers done again on a
  copy of it. Brush layers are worked out a stroke at a time, only near
  the stroke, and the layers' own pixel work (exposure, tone, colour,
  clarity and sharpness) is done in a single pass with tables.
- A turning handle on gradients and ovals: the round handle on a stalk
  (across the line from a gradient's middle, above an oval's top)
  turns it; drag it round. A gradient turns about its middle, keeping
  its length; an oval turns about its centre (recipe "angle=", degrees
  clockwise; Lumens before 0.0.38.1 show it unturned). The oval's other
  two handles stretch it along its own turned axes.
- Lens Correction: a raw photo's lens details are fetched from LumenRaw
  only when Auto or the lens menu wants them, not each time it opens.
- Raw noise reduction: the photo's noise-reduced picture is kept as a
  preview, so a photo with Light or Strong opens at once instead of
  going back to LumenRaw each time.

## 0.0.38 (not released on its own): TIFF, and photos known by their fingerprint

- TIFF photos are imported, shown, adjusted and exported, built into
  Lumen (libtiff 4.7.1): 8 or 16 bits a channel (worked on at 8, as PNGs
  are), RGB, grey, palette or CMYK, uncompressed, LZW, Deflate, PackBits
  or JPEG, in strips or tiles, with their ICC profile. Their size,
  orientation, camera, date and EXIF are read from their tags wherever
  they are in the file, and their caption and keywords from their XMP.
  The Info tab says how each is stored (Encoding: "LZW, 16 bits, RGB",
  "with alpha" when it has an alpha channel).
  A camera raw file that's a TIFF inside (a DNG, a NEF) is still raw,
  whatever it's called. Previews (All photos) cover TIFFs too.
- Export as TIFF: 8 bits a channel, LZW with the predictor, with the
  profile for Adobe RGB and Display P3, the EXIF in its own tags and
  EXIF directory, and the caption and keywords as XMP. The Export box
  and Choices have a TIFF button.
- File types, on the icon bar menu: which photos a double-click in the
  Filer opens in Lumen, as Iris and Reel do it: Never, While Lumen is
  running, or Always (Lumen sets the types' Run actions, written to
  Choices:Lumen.Types for !Boot); JPEG, PNG, TIFF and the plug-ins'
  types to tick, and Data files named like a photo. A photo not in the
  library is imported, then opened in the Viewer. Lumen started with a
  photo while another Lumen runs hands it over.
- Format plug-ins can give MIME types (a MIME line for each format, in
  API 1: older Lumens ignore it). MimeMap gives their filetypes: files
  of those types are imported whatever they're called, and the types
  are on File types. Lumen also knows JPEG, PNG and TIFF by any
  extension MimeMap gives them.
- A ticked type the desktop has no name or icon for gets MimeMap's
  name for it and Lumen's file icon (tools/mkfileicon.py, in the
  desktop's style), kept in Choices:Lumen.Sprites.
- Fixed: a plug-in's task ending wasn't noticed (TaskWindow_Ego was
  taken for a menu closing), so when the Viewer opened a photo while its
  thumbnail was being made, the plug-in never got the Viewer's job.
  The Activity line names the plug-in at work ("Reading a photo with
  LumenHEIF").
- The Info tab gives the size in megapixels too ("4000 x 3000 pixels
  (12 MP)"), and its lines no longer break inside a number.

- JPEG and PNG files typed something else (DOS or Text, after being
  copied from a card or a network share without MimeMap) are imported,
  with or without a /jpg or /png extension: Lumen looks at the first
  bytes of files typed DOS and Text too, as it did for Data, TIFF and
  untyped files, and of any file named like a photo. Files of other
  types are left unopened. One named /png that isn't a PNG is reported.
  They are kept in the library as JPEG and PNG.
- Lumen reads only the first 4 KB of a file to tell what it is, and the
  rest of the header only for a photo, so folders with other files in
  them (watched ones too) are looked through more quickly.
- The guide says how Lumen knows photos.

- Noise Reduction is new inside: wavelet shrinkage (the a trous
  transform, four layers of detail for luminance and five for colour,
  each softly thresholded), so grain and colour blotches go and edges
  and texture stay. It's faster too, and uses NEON where the processor has it
  (exactly the same pixels). The group has an Auto link: it measures
  the photo's noise and sets Luminance and Colour to suit it. Photos
  that already had noise reduction look a little different (cleaner,
  with sharper edges).
- Raw, in Noise Reduction for camera raw files: Off, Light or Strong
  noise reduction in the LumenRaw plug-in, on the raw data before
  demosaicing (LibRaw's FBDD and wavelet noise reduction), for that
  photo only (recipe "noise raw="). Imports are as before; a photo with
  it set is developed again with it, in the Viewer and its exports, and
  a preview developed with it is kept beside the plain one, so the photo
  opens at once next time rather than going through LumenRaw again. Needs
  LumenRaw 1.2; the plug-in API's decode gains an optional NOISE argument
  (older plug-ins ignore it).

- Layers: adjustments of their own on part of the photo (Exposure,
  Contrast, Highlights, Shadows, Temperature, Tint, Saturation, Clarity,
  Sharpness), each where its mask is: painted (brush), a graduated
  filter (gradient) or an oval (radial, which can be inverted), any of
  them painted on or off with Add and Erase. The Layers tool (B, the
  Brush button before) has everything in the Adjustments tab: the
  layers, New layer, the brush's Size, Feather and Flow, the chosen
  layer's sliders, Invert, Show mask (red over the photo) and Delete.
  The list stays in the tab with the tool put away: click a layer to
  choose it, its tick to switch it off and on. Pins on the photo choose
  layers; handles change gradients and ovals. Brush strokes from 0.0.37
  and earlier (Dodge, Burn, Saturate, Desaturate) open as brush layers
  that do the same.
- Retouch: drag along a wire, a hair or a scratch to paint it out along
  the path (a source the same shape is found for it). Repair blends
  better: the difference between the spot's surroundings and the
  source's is spread through the spot as smoothly as it can be (a
  membrane), so there's no seam and gradients carry on through it.
- The Adjustments tab's groups have header bars: a click anywhere on
  one folds the group; Adjust keeps only that one open, like a
  concertina. Fold all and Open all, under the tool buttons, fold or open
  the Layers list and every group.

- Lens Correction, a new group: undoes a lens's distortion, lateral
  colour (fringing) and vignetting from a lens profile, for the photo's
  focal length and aperture, scaled for its camera's sensor. Auto finds
  the lens from the EXIF (LensModel, LensSpecification, the camera's
  mount and crop factor); Lens chooses it (the likeliest, then All lenses
  by maker); Camera chooses a camera like the photo's (the same mount,
  the nearest sensor size) when the photo's isn't known; Distortion,
  Fringing and Vignetting say how much (0-200%). Manual corrects barrel
  or pincushion by hand, with or without a profile. Done in the geometry
  stage, before straightening: the frame filled again with as much of
  the photo as fits. The profile is kept in the recipe ("lens",
  "lensname", "lenscamera" and "lenscorr" lines), so photos look the
  same without the plug-in; presets don't carry it.
- The LumenLens plug-in (1.0): the lensfun project's database (1,533
  lenses, 1,059 cameras, CC BY-SA 3.0), converted by tools/lensdb.py to
  a smaller form Lumen reads itself (none of lensfun's library is used).
  It's a data plug-in, a new kind: Kind: lens and a Data line in its
  Plugin file, no program.
- LumenRaw 1.3: its INFO gives what LibRaw finds of the lens (its name
  from the maker's notes when the EXIF hasn't it, lensspec= its focal
  lengths and widest aperture, focal35= the focal length in 35 mm
  terms), for Auto. A raw photo opened from its preview asks LumenRaw for
  them only when Auto or the Lens menu needs them (Auto then finishes by
  itself), not each time it's opened.
- Presets are files: each a Text file named after it in
  <Choices$Write>.Lumen.Presets, used by every library. To share one,
  copy it into another Lumen's Presets directory, or drop it on Lumen's
  icon bar icon. It holds the look only (no crop, retouching or brush
  strokes). Presets kept in a library by earlier Lumens move there the
  first time it's opened; exporting a library takes them with it.

## 0.0.37 (4 November 2026): the plug-in API, menus and the loupe

### The plug-in API
The plug-in API LumenRaw used is expanded and formalised: versioned
(API 1) and written down in docs/plugin-api.md.
- Format plug-ins (Kind: format): a plug-in's Plugin file
  says which files are its own (Kind: format, API, Format, Extensions,
  Signature lines), and Lumen imports what the installed plug-ins claim
  and runs them to read them, as it runs LumenRaw. The plug-in says
  where a photo's EXIF is, so the Info tab lists it. Lumen holds no
  knowledge of those formats itself: a new format needs only a new
  plug-in, not a new Lumen. Camera raw stays built in (LumenRaw).
- A plug-in can read several formats, each with its own name,
  extensions and signatures (Format lines), so Lumen names each file
  rightly ("This is an AVIF photo..."); and it can say how each photo is
  encoded (encoding=, such as "AV1, 10 bits, 4:2:0"), shown on the Info
  tab as Encoding.
- Each plug-in is switched on and off on its own; one written for a
  newer API is listed but not run, and Lumen says it needs a newer Lumen.
  Previews (Raw files) cover format plug-ins' photos too.
- The library's catalogue (schema 7) keeps where a plug-in says a
  photo's EXIF is, and its encoding.
- The Plug-ins menu and messages name plug-ins by their package
  ("LumenRaw 1.1"). The Add plug-in window no longer lists plug-ins.

### Menus
- The Photo menu has the things used most on it directly (undo, redo,
  Auto, crop, presets, before and after, the loupe, copy and paste,
  label, caption, export, print), and the rest in View, Adjust and
  Versions. Every item is kept.
- Keys are shown after one space, so RISC OS lines them up on the right;
  letter keys are shown with Shift (they work with or without it). New
  letters for keys that couldn't be shown that way: P flags (as /),
  X rejects (9), L the loupe (`), K the stack's pick (\).

### The loupe
- Loupe is on the Photo menu itself, as well as under View.
- The toolbar's Loupe button lights up however the loupe is switched on
  or off (a key, the menu, Escape), not only from the button.

### The guide and help
- Other formats are described as plug-ins, each with its own guide.
- The menu pictures retaken; the keys and menus appendix updated.

## 0.0.36 (4 November 2026): the first public release

- The same program as 0.0.35, released: version strings, "test build"
  wording gone from !Help and the guide.
- The help, the guide and Lumen's own message say where LumenRaw comes
  from: PackMan, or LumenRaw-1.1.zip from the release page (drag the
  LibRaw directory in its !Lumen.Plugins into Plug-ins > Add plug-in).
- README for GitHub; these notes moved here from it. The screenshot
  scripts no longer name the machine they were run on.

## Development notes, 0.0.1 to 0.0.35

The notes kept while Lumen was built, oldest first (some early versions
are covered together).

### What milestone 0 does

- Drag a folder or files from the Filer to the window or icon bar icon:
  JPEG and PNG files are found recursively (application directories are
  skipped), added to the catalogue, and given 256-pixel thumbnails, all in
  the background in 10-20 ms slices between Wimp polls.
- Originals are never written. Re-importing finds files already there by
  path or by content (size plus a hash of the first and last 64 KB).
- One project per imported folder; albums across projects.
- The browser shows All photos, Flagged, Rejected, Last import, a project
  or an album, with a rating filter, at three thumbnail sizes.
- Keys: 0-5 rating, 9 reject, / flag, cursor keys, Ctrl-A, Escape.
- EXIF orientation, capture time, camera and exposure are read on import.

### Milestone 1 so far (0.0.3)

- The viewer: Return or double-click opens a photo; its thumbnail shows at
  once, a 1600-pixel proxy is decoded in idle time, turned into 16-bit
  linear light and developed a band of rows per slice.
- Adjustments: white balance (temperature, tint), exposure, levels (black,
  white, midtones), contrast, saturation, vibrancy. Per-channel steps are
  folded into one table per channel; a pixel costs six lookups plus the
  saturation step, all in 32-bit integers.
- Sliders follow the pointer (Wimp_DragBox type 7) at half resolution while
  dragging, full resolution on release. Adjust resets a slider.
- Recipes are text in the catalogue (`exposure ev=0.35`), saved at every
  change, with undo/redo, Reset all, before/after (M).
- Edited thumbnails are made again with the recipe; "Edited" marks them.
- `!Lumen.Bench` times decoding and developing on the machine it runs on.

### Milestone 1, second part (0.0.4)

- Geometry (geometry.c): quarter turns, straighten (±15°), vertical and
  horizontal perspective, and crop, in that order, run before the tone
  stages into a second linear image that is only remade when the geometry
  changes. Turning or keystoning zooms in just enough (checked at 33 points
  per edge) that no empty corners show. Bilinear sampling.
- The crop tool: the whole picture with the crop drawn over it, outside
  darkened; corners, edges, move, draw new; fixed shapes (Original, 1:1,
  3:2, 4:3, 16:9, either way round). Return applies, Escape cancels.
- Grids: thirds, quarters, fine; a fine grid while straightening.
- Auto (autoadj.c): white balance from near-neutral pixels (brighter ones
  weighted more; grey world when there are too few), damped and limited;
  exposure towards a mid-grey median; levels half way to the 0.5%/99.5%
  ends; contrast for flat pictures; vibrancy for dull ones. Geometry kept.
- White balance eyedropper: the picked colour (mapped back through the
  geometry to the original) is made exactly neutral by solving the
  develop pipeline's own gain model.
- Presets (a `preset` table: name and look) and copy/paste of adjustments,
  in the viewer and on a library selection. A look is the recipe without
  its geometry, so a preset never moves anyone's crop.

### 0.0.5

- Smooth scaling (resample.c): photos and thumbnails are no longer
  scaled by OS_SpriteOp (nearest neighbour: jagged edges, sparkle when a
  256-pixel thumbnail is shrunk to 112). draw.c keeps smoothed copies at
  exactly the pixels shown (tent filter when shrinking, bilinear when
  enlarging; 24 MB, least recently used first) and plots them 1:1. The
  half-size render shown while dragging is still plotted directly.
- Histogram: red, green and blue overlaid with
  additive overlaps, one column per pixel, smoothed, quarter guides,
  clipping marks. develop_rows now counts 256 bins per channel and
  luminance (`dev_hist`).
- The accent is the Wimp's dark blue (colour 8, #004499), light blue
  (colour 15) on dark cells, instead of orange.

### 0.0.6

- New icon: the aperture redrawn in the desktop's own colours (Wimp blues
  for the blades, cream light through the opening, a bevelled grey
  barrel, lit from the top left, outlined), `app/make-icons.py`.

### 0.0.7

- Export (export.c, exportbox.c): JPEG (quality; no colour subsampling
  from 90 up) or PNG (sRGB chunk), full size or a longer side of 3840,
  2048 or 1024. The original is decoded only as large as needed (DCT
  scaling + area averaging) into 8-bit RGB, then each 16-row band goes
  through the geometry (sampled in linear light from the 8-bit source),
  the develop pipeline and straight into the encoder; the filetype is set
  with OS_File 18; a failed or abandoned export removes its file.
- The Export box is a standard save box (Wimp icons, radio groups,
  writable name and quality) using the data transfer protocol:
  Message_DataSave, DataSaveAck, and DataLoad back to a program receiving
  <Wimp$Scrap>. Several photos go into a new directory. Exports are queued
  and run in idle time; the library's title shows "Exporting 2 of 5 (40%)".
- Tested in ROL 5.31-5: single JPEG dragged to a Filer window; three photos
  as PNG at 1024 into a new directory.

### 0.0.8

- 100% view: Z, Photo > Zoom to 100%, or a click on the photo. The
  full-size original is decoded once (8-bit, in idle time), and only the
  part that fits the window is rendered (geom_region_rgb8, then develop),
  in bands, plotted 1:1. Drag to pan (the view moves with the pointer and
  renders on release); a click without moving, Z or Escape returns to fit.
  Adjustments while zoomed re-render the region; the histogram stays the
  proxy's.

### 0.0.9

- Sharpen (sharpen.c): unsharp mask on luminance (all three channels
  move by the same amount, so no colour fringes), gaussian sigma = radius
  in full-size pixels times the picture's scale, a one-level threshold.
  Applied last: to the viewer's half and full renders and the 100%
  region, and to exports in 48-row bands with overlapping margins (the
  result is identical to sharpening the whole picture at once).
- The panel's groups fold (click the name; disclosure triangles); when
  the window is too short, untouched groups fold from the bottom.

### 0.0.10

- No dead task: if Lumen couldn't start (its library couldn't be opened or
  created, or its windows made), it left a Wimp task with no icon bar
  icon behind. Every way out now calls Wimp_CloseDown (also from atexit).
- The library error says where the library is; with no <Choices$Write>
  (desktop not fully started) !Run puts it beside !Lumen instead of at
  ".Lumen.Library".
- If the icon sprites aren't in the Wimp's pool when Lumen starts, it
  loads <Lumen$Dir>.!Sprites itself; if there is still no picture, the
  icon bar icon is the word "Lumen", so there is always something to click.

### 0.0.11

- Fixed the Pi's "Lumen doesn't know where to keep its library ("")":
  main kept the pointer UnixLib's getenv returned for Lumen$Library, and
  the getenv of Lumen$Dir (made when the icon sprites had to be loaded)
  reused that buffer, emptying it. The value is copied at once now.
  Reproduced in ROL 5.31-5 (the old build showed "Can't open the
  catalogue ø:") and fixed there.
- !Run: the nested If ... Else could leave Lumen$Library unset; now two
  plain lines (Choices, else beside !Lumen).

### 0.0.12

- Loupe (`): a round, masked 300-pixel magnifier over the photo showing
  the full-size original at 100/200/400% (Adjust), pinnable (Select),
  with a bezel; it follows the sliders.
- Curves: RGB, red, green and blue, up to 10 points each, monotone cubic
  (Fritsch-Carlson, no overshoot), applied in develop's per-channel tables
  on the value as seen (after levels and contrast), RGB first. Text form
  `curves rgb=0.000:0.000,0.500:0.700,1.000:1.000 red=...`; part of a look
  (presets, copy/paste). The editor: channel buttons, the graph with the
  channel's histogram behind, add/drag/Adjust-remove points.
- Still to come in milestone 1: full-resolution rendering.

### 0.0.23

- Export options: fit in a box, colour space (sRGB, Adobe RGB, Display P3,
  with an ICC v2 profile; LittleCMS-checked), output sharpening, and
  file-naming patterns (naming.c: `{date}_{name}_{nnn}` and the rest).
- Printing (printbox.c): through the printer drivers, one photo a page,
  fit/fill/given size, turned to suit the page; each photo developed at
  the printer's resolution in the background, then plotted with
  JPEG_PlotScaled in the PDriver rectangle loop. Warns when a PostScript
  printer is set to grey.
- Captions, keywords and smart albums (schema 4): the Caption and keywords
  window works on a selection; search matches both; smart albums are a
  rule (words, rating, flag, adjusted, dates) evaluated in `cat_list`.
  XMP (xmp.c) out on export (JPEG APP1, PNG iTXt) and in on import.
- Colour (HSL, eight bands, hue/saturation/luminance by table on the hue as
  seen, applied in linear light), noise reduction (denoise.c: chroma blur,
  small bilateral on luminance; before sharpening, with band margins) and
  vignette (by place in the whole output, through `develop_region`).
- Versions and stacks (schema 5): duplicate versions share the original;
  stacks with a pick, open/closed, collapsed in the Browser; auto-stack by
  capture time.

### 0.0.24

Fixes from a review of 0.0.23:
- A closed stack whose pick the view leaves out (rejected, filtered by
  stars, another project) vanished whole; now the first member shown
  stands for it.
- The Viewer kept a stale place after the list changed (closing a stack,
  a smart album, a search): it now follows, or shows the stack's pick.
- Printing: a failed or aborted job was logged as printed; an unreadable
  prepared page was skipped silently; EndJob failure now aborts; the
  previous job is only reselected if ours was selected; scraps (and the
  LumenPrint directory) go on quit; preparation no longer slows down when
  Lumen isn't in front.
- Smart albums kept only 8 words between search and rule; now 4 + 8.
- Export margins with recipe and output sharpening together were too
  small (faint seams every 48 rows).
- Thumbnails with geometry and a vignette were darkened all over.
- Schema upgrades are now all-or-nothing.
- Unstack takes the whole stack apart, in any view; XMP captions prefer
  x-default; long keywords cut on a character boundary; Caption window
  fields hold the catalogue's full sizes; a smart album deleted while
  being edited is noticed; the Caption window closes if its photo goes.

### 0.0.25

- Retouch (R): spots painted out, healed (the patch's texture with a
  plane plus inverse-distance blend of the edge difference, so gradients
  carry through) or cloned, from a source found by ring matching; size
  and feather sliders, a brush outline under the pointer. retouch.c,
  applied on the photo upright before geometry.
- Brush (B): Dodge, Burn, Saturate, Desaturate strokes with a feathered
  brush, in linear light after the spots; up to 32 strokes, 1024 points.
- Black & White mixer (amount and red/green/blue weights) after HSL,
  before split toning.
- Colour labels (schema 6): seven coloured dots, in the Selection and
  Photo menus, the Info tab, the Adjustments tab and beside each name.
  Search matches the label's name.
- Compare (O): a photo pinned on the left beside the one being looked at.

### 0.0.26

- A raw photo exported or printed at 1024 pixels or less was made from
  the camera's preview inside the file, which can look quite unlike the
  raw; now everything bigger than a thumbnail is developed.
- The Info tab says when the LibRaw plug-in is switched off, rather than
  that it needs installing.
- LumenRaw 1.1: LibRaw 0.22.3 (was 0.21.4): 1,258 cameras (77 more, to
  2024: Canon R8/R50/R6 II/R5 II, Nikon Z 8/Z f/Z 6 III, Sony A7R V/A7C II/
  A6700, Fujifilm X-T5/X-H2/X100VI, OM-5, GH6/GH7, iPhone 15...), and
  0.22.x's fixes for damaged files. Data callback offsets are 64-bit.
- The LumenRaw User Guide (docs/lumenraw-guide, built by
  tools/lumenraw-guide/build.py from LibRaw's camera list), packaged in
  the plug-in as !Lumen.Plugins.LibRaw.Guide.

### 0.0.27

- Printing several photos to a page: 1, 2, 4, 6 or 9 in equal cells (the
  grid nearest 3:2 cells), or as many of a given size as fit (turned if
  more fit), with a gap; names under them (Font_Paint, Homerton 9 pt) for
  contact sheets. Each photo gets its own PDriver rectangle, clipped to
  its cell, so Fill never spills into a neighbour.

### 0.0.28

- Libraries: Export library (the whole library, the selection, a project or
  an album) writes a new library with every version, adjustment, rating,
  label, caption, keyword, project, album, stack and preset, and the
  thumbnails; optionally the originals too, in `Originals.<project>` with
  the project's folders kept. Import library merges another library:
  originals matched by size and hash, a version with a different recipe
  added as another version, projects, albums, keywords and presets by
  name; folder albums and watching stay behind. The other catalogue is
  ATTACHed and merged in one transaction after the files are copied
  (libxfer.c). A catalogue records its directory (`meta home`); opened
  from elsewhere, paths under it are moved with it.
- Check library (libcheck.c): SQLite's integrity check, orphaned rows,
  broken stacks, missing, failed and leftover thumbnails; Repair writes
  `Catalogue-backup` with VACUUM INTO first, REINDEXes if needed, and puts
  versions without a project and originals without a version into a
  "Recovered" project.

### 0.0.29

- Glow (an Orton effect): Amount, Spread, Highlights, Warmth. The bright
  parts of a 96-cell colour map of the source (the Highlights & Shadows
  map, now with colour) are developed, weighed above the threshold
  (smoothstep), tinted, blurred with a Gaussian of 1-12% of the longer
  side, laid through the geometry onto a 96-cell grid over the output, and
  screened over each pixel in linear light before the vignette. Same in
  the Viewer, 100%, loupe, thumbnails, exports and prints.
- A built-in style, Sunlit Garden: Andrew Youll's look for his dog photos
  (matched on his Labrador NEF) with a touch of glow.

### 0.0.30

- No flicker in the Viewer: every render (the half size while dragging or
  previewing a style, and the full proxy) is scaled to the size shown in
  idle time (draw_prepare) before the window is redrawn, so the redraw is
  a 1:1 copy; and only the margins round the photo are filled with the
  ground, so the old picture stays until the new one replaces it. (On the
  Pi, the ground fill followed by OS_SpriteOp's scaled plot was visible as
  a dark wipe down the photo.)
- Raw files: the full size is read ahead in the background once the photo
  is on screen (quietly; 100% and the loupe ask for it first if wanted
  sooner), and the loupe shows the picture on screen enlarged until it
  comes. The viewer's idle no longer stops while the full size is read.
- NEON, VFPv3 kept: resample32 and sharpen32 have NEON versions (GCC
  `#pragma GCC target ("fpu=neon")`, intrinsics) chosen at start by
  VFPSupport_Features (simd.c, fsys_neon); same pixels as the plain code
  (tested under ARM emulation both ways, `LUMEN_NEON`/`Lumen$NEON` 0 or 1).
  Sharpening's kernel now sums to exactly 1024, so its blur is a shift.
  LumenBench times both.

### 0.0.31

- resample32 rebuilt for NEON: each output row is made down first (the
  source rows it takes, one weight per row, so a sweep along memory: 16
  bytes at a time with NEON) into a 16-bit row, then across (a pixel's
  four channels in four lanes, loaded straight from that row, two pixels
  out together). The plain code does the same two passes, so the two
  still give identical pixels. 0.0.30's NEON version worked one pixel at a
  time and was slower than the plain code under QEMU; this one is about
  1.3-1.8x faster shrinking and up to 1.5x enlarging there (QEMU only:
  LumenBench on the Pi gives the real figures).

### 0.0.32

- Opening a JPEG is quicker. Pi 4 LumenBench (0.0.31) put opening a
  6000 x 4000 JPEG at 1600 at 710 ms. Most of it was thumbgen's box filter
  doing a 64-bit division for every pixel (a library call on ARM): it now
  works out each source column's target column once. Same pixels (a test
  compares it with the filter worked out directly). Under QEMU: 1850 ms to
  750 ms. Thumbnails on import go through the same code.
- JPEGs are read through a 64 KB stdio buffer (libjpeg asks for 4 KB at a
  time).
- Decoding at any eighth: libjpeg-turbo can scale by 1/8 to 8/8, not only
  1/2, 1/4, 1/8; at 3/8 a 6000-pixel photo is decoded at 2250 rather than
  3000 for the 1600 proxy (44% fewer pixels; QEMU 750 to 440 ms). Its NEON
  inverse DCT covers only the halvings, so it is off until measured on
  the Pi: `*Set Lumen$JPEGEighths 1` (`LUMEN_JPEG_EIGHTHS=1`) turns it on.
- LumenBench splits opening into reading the file (4 KB and 64 KB at a
  time), libjpeg-turbo's decoding alone (1/2 and 3/8) and the rest, and
  times opening at 3/8. Its gate now counts a whole frame while dragging
  (develop + enlarge + 5 ms plot); it used to leave out the enlarge.

### 0.0.33

- Previews: each original at 1600 (the Viewer's proxy: upright, sRGB,
  no adjustments) kept as a JPEG (quality 92) in Previews/xx/<original>_<key>,
  the key an FNV-1a hash of the file's size and date, its orientation,
  the side, and for raws the plug-in's program (path, size, date). An out
  of date preview simply isn't found and is made again (the old one goes).
  No catalogue change.
- Made in the background after thumbnails and the originals check, newest
  first (Choices: Raw files, the default; All photos; None; Discard). The
  Viewer opens from a preview when there is one, and keeps what it opened
  from the file as the preview otherwise.
- The photo being opened in the Viewer comes before everything else: the
  idle loop does nothing more until it is open, its LumenRaw job goes to
  the front of the queue (rawjob_hurry), and a background preview of the
  same photo is handed over (lib_preview_adopt) rather than started again.
- Check library counts previews and finds ones out of date or of no
  photo (repair removes them); removing photos removes their previews.
  Exported libraries don't carry previews (the new library makes its own).
- Status bar: "Making previews: <leaf>", then "Made N previews in T".

### 0.0.34

- Export at full size: geometry with no turn, straightening or
  perspective works out each column's source once per band (no divisions
  per pixel; the same sums, so the same pixels), and a pixel that falls
  exactly on a source pixel is a table lookup. thumbgen's box filter at
  1:1 copies the row. Identical files (checked on a 12 MP NEF export).
- Export: an original of unknown size (0 x 0) took the decoded picture's
  scale as thousands, so sharpening used its widest kernel (65 taps); now
  the decoded size stands in (test: same file as with the size given).
- LumenBench FILE: exports that photo at full size and splits the time:
  LumenRaw developing it, reading its picture back (a 12 MP raw is a
  35 MB PPM through the scrap directory), and Lumen's adjusting,
  sharpening and writing.

### 0.0.35

- The Activity history says how long an export took (a second or more),
  split into LumenRaw (export_phase EXPORT_PLUGIN: its job waiting or
  running), reading the photo or the plug-in's picture, and adjusting,
  sharpening and writing.
- LumenBench FILE is for JPEGs only: running LumenRaw from Bench with
  system() crashed on RISC OS (UnixLib's pthread ticker in the child, an
  undefined instruction), so raw files are timed by Lumen itself. The
  help no longer says to drag the photo into the task window (that types
  its contents): Shift-drag, or type the pathname.

Copyright (c) 2026 Andrew Youll. Released under the MIT licence: see the LICENSE file.
