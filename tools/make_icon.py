"""Draws the Pero app icon (1024 px): dark tile, pen nib stroke, hover ring."""
import math, sys
from PIL import Image, ImageDraw, ImageFilter
S = 1024
img = Image.new("RGB", (S, S))
px = img.load()
for y in range(S):
    for x in range(S):
        t = (x + y) / (2 * S)
        px[x, y] = (int(18 + 20 * t), int(20 + 14 * t), int(34 + 40 * t))
d = ImageDraw.Draw(img, "RGBA")
# brush stroke with pressure taper
pts = [(190 + i * 2.3, 800 - i * 1.55 - 70 * math.sin(i / 230 * 2 * math.pi)) for i in range(231)]
for i, (x, y) in enumerate(pts):
    r = 6 + 30 * math.sin(i / 230 * math.pi) ** 1.3
    d.ellipse([x - r, y - r, x + r, y + r], fill=(120, 190, 255, 255))
# hover ghost ring above the stroke end
cx, cy, R = 780, 360, 70
glow = Image.new("RGBA", (S, S)); gd = ImageDraw.Draw(glow)
gd.ellipse([cx - R, cy - R, cx + R, cy + R], outline=(255, 255, 255, 255), width=16)
glow = glow.filter(ImageFilter.GaussianBlur(10))
img.paste(glow, (0, 0), glow)
d.ellipse([cx - R, cy - R, cx + R, cy + R], outline=(255, 255, 255, 255), width=12)
d.ellipse([cx - 9, cy - 9, cx + 9, cy + 9], fill=(255, 255, 255, 255))
img.save(sys.argv[1])
