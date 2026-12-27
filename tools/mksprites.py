#!/usr/bin/env python3
"""Lumen's sprite files from app/icons/artwork.png (the owner's artwork,
27 Dec 2026), made the way Strada makes its own (riscos-webkit's
package/minibrowser/icon/mksprites.py).

  mksprites.py OUT_DIR LABEL_PNG...   writes !Sprites,ff9 and !Sprites11,ff9
  mksprites.py --pngs DIR             writes DIR/lumen.png (34 x 34) and
                                      DIR/sm-lumen.png (17 x 17), for the
                                      file icon and the guide's pictures

!lumen (the application's icon) and sm!lumen (its small icon) are 32 bits a
pixel (&00BBGGRR words) with an 8-bit alpha mask (bit 31 of the mode word;
RISC OS 5.2x), so that the outline blends into whatever is behind it:
!Sprites 34 and 17 pixels wide at 90 dpi, !Sprites11 68 and 34 at 180 dpi:
the desktop's own sizes (68 and 34 OS units), which the Filer's icons and
Lumen's icon bar icon are made for. Strada's 40 pixels was clipped at the
bottom by the Filer's name under it.
The artwork is cropped to what's in it, and scaled once, premultiplied.
The colour label sprites (lumlab0-7, used by the menus) go into both files
as they are, at 90 dpi, so they are the same size in every mode.

Copyright (c) 2026 Andrew Youll. Released under the MIT licence."""
import os, struct, sys
from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
SOURCE = Image.open(os.path.join(HERE, '..', 'app', 'icons', 'artwork.png')).convert('RGBA')
# Faint specks left round the artwork go; then crop to what's left
_alpha = SOURCE.getchannel('A').point(lambda v: v if v > 16 else 0)
SOURCE.putalpha(_alpha)
_cropped = SOURCE.crop(_alpha.getbbox())
# Square, centred, so that no size comes out a row taller than it is wide
_side = max(_cropped.size)
ARTWORK = Image.new('RGBA', (_side, _side), (0, 0, 0, 0))
ARTWORK.paste(_cropped, ((_side - _cropped.width) // 2, (_side - _cropped.height) // 2))

MODE90, MODE180 = 0x301680B5, 0x302D0169


def scaled(width):
    height = round(ARTWORK.height * width / ARTWORK.width)
    # premultiplied, so that the outline keeps its own colour at the edges
    return ARTWORK.convert('RGBa').resize((width, height), Image.LANCZOS).convert('RGBA')


def sprite(name, im, mode):
    width, height = im.size
    mask_bytes = (width + 3) & ~3  # 8 bits a pixel, each row a whole number of words
    image = bytearray()
    mask = bytearray()
    for y in range(height):
        row = bytearray(mask_bytes)
        for x in range(width):
            r, g, b, a = im.getpixel((x, y))
            if not a:
                r = g = b = 0
            row[x] = a
            image += struct.pack('<I', r | g << 8 | b << 16)
        mask += row
    header_size = 44
    total = header_size + len(image) + len(mask)
    header = struct.pack('<I12s7I', total, name.encode().ljust(12, b'\0'),
                         width - 1, height - 1, 0, 31,
                         header_size, header_size + len(image), mode | 1 << 31)
    return header + bytes(image) + bytes(mask)


def area(sprites):
    body = b''.join(sprites)
    # The file is a sprite area without its first word (the area's size)
    return struct.pack('<3I', len(sprites), 16, 16 + len(body)) + body


if len(sys.argv) == 3 and sys.argv[1] == '--pngs':
    scaled(34).save(os.path.join(sys.argv[2], 'lumen.png'))
    scaled(17).save(os.path.join(sys.argv[2], 'sm-lumen.png'))
    sys.exit(0)

out = sys.argv[1] if len(sys.argv) > 1 else '.'
labels = [sprite(os.path.splitext(os.path.basename(p))[0], Image.open(p).convert('RGBA'), MODE90)
          for p in sys.argv[2:]]
with open(os.path.join(out, '!Sprites,ff9'), 'wb') as f:
    f.write(area([sprite('!lumen', scaled(34), MODE90), sprite('sm!lumen', scaled(17), MODE90)] + labels))
with open(os.path.join(out, '!Sprites11,ff9'), 'wb') as f:
    f.write(area([sprite('!lumen', scaled(68), MODE180), sprite('sm!lumen', scaled(34), MODE180)] + labels))
