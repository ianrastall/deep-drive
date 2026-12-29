"""Draws src/app.ico: a folder whose front is two panes that get darker with depth.

    python tools/make_icon.py [preview.png]       (needs Pillow)

Every size is drawn for itself, with its edges on whole pixels, so the small ones stay sharp.
"""
import io
import struct
import sys
from pathlib import Path

from PIL import Image, ImageDraw

SIZES = (16, 20, 24, 32, 40, 48, 64, 96, 128, 256)
SS = 8                                          # drawn this much larger, then scaled down
BACK = ((18, 116, 140), (12, 84, 110))          # top and bottom colour
LEFT = ((92, 226, 222), (10, 104, 156))
RIGHT = ((58, 186, 214), (14, 58, 122))


def fade(size, colours, top, bottom):
    """A picture that goes from one colour to the other between two heights."""
    column = Image.new('RGB', (1, size))
    for y in range(size):
        t = min(1.0, max(0.0, (y - top) / max(1, bottom - top)))
        column.putpixel((0, y), tuple(round(a + (b - a) * t) for a, b in zip(*colours)))
    return column.resize((size, size))


def draw(n):
    big = n * SS
    image = Image.new('RGBA', (big, big), (0, 0, 0, 0))

    def px(share):                              # a share of the width, on a whole pixel
        return round(share * n) * SS

    def shape(boxes, radius, colours):
        mask = Image.new('L', (big, big), 0)
        pen = ImageDraw.Draw(mask)
        for (x0, y0, x1, y1) in boxes:
            pen.rounded_rectangle((x0, y0, x1 - 1, y1 - 1), radius, fill=255)
        image.paste(fade(big, colours, min(b[1] for b in boxes), max(b[3] for b in boxes)), (0, 0), mask)

    edge = max(SS, px(0.04)) if n > 20 else 0
    left, right = edge, big - edge
    top, bottom = px(0.12), big - px(0.10)
    radius = max(SS, round(0.07 * big))
    front = top + px(0.24)
    gap = max(1, round(0.055 * n)) * SS
    if (n * SS - gap) // SS % 2:                # the gap has to sit in the middle
        gap += SS
    middle = big // 2

    # The back of the folder, with its tab
    shape([(left, top, left + px(0.44), bottom - SS), (left, top + px(0.10), right, bottom - SS)], radius, BACK)
    shape([(left, front, middle - gap // 2, bottom)], radius, LEFT)
    shape([(middle + gap // 2, front, right, bottom)], radius, RIGHT)
    return image.resize((n, n), Image.BOX)


def png(image):
    out = io.BytesIO()
    image.save(out, 'PNG', optimize=True)
    return out.getvalue()


def bmp(image):
    """The older form inside an icon, which every program can read. For the small sizes."""
    n = image.width
    pixels = image.transpose(Image.FLIP_TOP_BOTTOM).tobytes('raw', 'BGRA')
    mask = bytes(((n + 31) // 32) * 4 * n)
    return struct.pack('<IiiHHIIiiII', 40, n, n * 2, 1, 32, 0, len(pixels), 0, 0, 0, 0) + pixels + mask


def main():
    images = [draw(n) for n in SIZES]
    parts = [png(i) if i.width >= 128 else bmp(i) for i in images]
    header, at = struct.pack('<HHH', 0, 1, len(parts)), 6 + 16 * len(parts)
    for i, part in zip(images, parts):
        header += struct.pack('<BBBBHHII', i.width % 256, i.width % 256, 0, 0, 1, 32, len(part), at)
        at += len(part)
    target = Path(__file__).resolve().parent.parent / 'src' / 'app.ico'
    target.write_bytes(header + b''.join(parts))
    print(target, at, 'bytes')
    if len(sys.argv) > 1:
        sheet = Image.new('RGB', (1100, 700), (32, 32, 32))
        ImageDraw.Draw(sheet).rectangle((0, 350, 1100, 700), fill=(243, 243, 243))
        for row in (0, 350):
            x = 20
            for i in images[::-1]:
                if i.width in (256, 48, 32, 24, 16):
                    k = 1 if i.width == 256 else 128 // i.width
                    shown = i.resize((i.width * k, i.width * k), Image.NEAREST)
                    sheet.paste(shown, (x, row + 40), shown)
                    sheet.paste(i, (x, row + 300 if i.width < 256 else row + 40), i)
                    x += shown.width + 40
        sheet.save(sys.argv[1])


main()
