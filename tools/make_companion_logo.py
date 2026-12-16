"""Cuts the round badge out of the logo artwork: companion/res/logo.png for the
app, companion/res/companion.ico, and standalone/menu_logo.rgba for the menu in
the game, which has no PNG reader. Usage: make_companion_logo.py ARTWORK.png"""
import sys
from pathlib import Path
from PIL import Image, ImageDraw, ImageFilter

# The badge in the 1254 px artwork, just inside its worn outer edge.
CENTER, RADIUS = (617, 619), 580
FACE, FACE_RADIUS = (600, 560), 372  # Small icons show only the face.
CREAM = (243, 205, 148)

def cut(art, center, radius):
    box = tuple(round(v) for v in (center[0] - radius, center[1] - radius, center[0] + radius, center[1] + radius))
    image = art.crop(box).convert("RGBA")
    mask = Image.new("L", (image.width * 4, image.height * 4))
    ImageDraw.Draw(mask).ellipse((4, 4, mask.width - 5, mask.height - 5), fill=255)
    image.putalpha(mask.resize(image.size, Image.LANCZOS))
    return image

def icon(art, size):
    if size >= 48: return cut(art, CENTER, RADIUS).resize((size, size), Image.LANCZOS)
    image = cut(art, FACE, FACE_RADIUS).resize((size * 8, size * 8), Image.LANCZOS)
    ring = Image.new("RGBA", image.size)
    ImageDraw.Draw(ring).ellipse((2, 2, size * 8 - 3, size * 8 - 3), outline=CREAM + (255,), width=10 if size <= 16 else 12)
    return Image.alpha_composite(image, ring).resize((size, size), Image.LANCZOS).filter(ImageFilter.UnsharpMask(.6, 60, 0))

def main():
    art = Image.open(sys.argv[1]).convert("RGB")
    root = Path(__file__).resolve().parents[1]
    res = root / "companion" / "res"
    logo = cut(art, CENTER, RADIUS).resize((512, 512), Image.LANCZOS)
    logo.save(res / "logo.png", optimize=True)
    (root / "standalone" / "menu_logo.rgba").write_bytes(logo.resize((160, 160), Image.LANCZOS).tobytes())
    icons = [icon(art, size) for size in (256, 64, 48, 32, 24, 20, 16)]
    icons[0].save(res / "companion.ico", sizes=[i.size for i in icons], append_images=icons[1:])

main()
