"""Bake THE WRLD arcade's title illustrations, playfields, sprite sheets and
Sentinel's material/sky images. Run with a folder holding the original
*-keyart images (PNG/WebP), or without arguments to rebuild derived images
from the illustrations already in rootfs/WRLD/Arcade."""
import math
import random
import sys
from pathlib import Path

from PIL import Image, ImageColor, ImageDraw, ImageFilter, ImageFont, ImageOps

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'rootfs' / 'WRLD' / 'Arcade'
AA = 3
RES = Image.Resampling.LANCZOS


def font(size, style='Bold'):
    return ImageFont.truetype(str(ROOT / 'rootfs' / 'WRLD' / 'Fonts' / ('LiberationSans-' + style + '.ttf')), size)


def rgb(value):
    return ImageColor.getrgb('#' + value)


def import_art(folder):
    for name, size in [('orbit-keyart', (900, 600)), ('snake-keyart', (900, 600)),
                       ('sentinel-keyart', (864, 486)), ('sentinel-sky', (1536, 512)),
                       ('sentinel-materials', (576, 384))]:
        original = Image.open(next(folder.glob(name + '.*'))).convert('RGB')
        target = OUT / (name + '.jpg')
        original.resize(size, RES).save(target, quality=93, subsampling=0, optimize=True)


def title_word(text, width, height, colors, edge, outline, slant=0, weight=3):
    face = font(200)
    mask = Image.new('L', (int(face.getlength(text)) + 64, 300))
    ImageDraw.Draw(mask).text((25, 5), text, 255, font=face, stroke_width=weight)
    mask = mask.crop(mask.getbbox()).resize(((width - slant) * AA, height * AA), RES)
    if slant:
        mask = mask.transform((width * AA, height * AA), Image.Transform.AFFINE,
                              (1, slant / height, -slant * AA, 0, 1, 0), Image.Resampling.BICUBIC)
    mask = ImageOps.expand(mask, 18)
    art = Image.new('RGBA', mask.size)
    thick = mask.filter(ImageFilter.MaxFilter(21))
    for j in range(12, -1, -1):
        art.paste(rgb(outline), (0, j, mask.width, mask.height + j), thick)
    art.paste(rgb(edge), mask=mask.filter(ImageFilter.MaxFilter(11)))
    gradient = Image.new('RGB', mask.size)
    draw = ImageDraw.Draw(gradient)
    for y in range(mask.height):
        t = min(0.99999, max(0, (y - 18) / (height * AA))) * (len(colors) - 1)
        a, b = rgb(colors[int(t)]), rgb(colors[int(t) + 1])
        draw.line((0, y, mask.width, y), tuple(round(v + (w - v) * (t % 1)) for v, w in zip(a, b)))
    art.paste(gradient, mask=mask)
    return art.resize((width + 12, height + 12), RES)


def titles():
    orbit = Image.new('RGBA', (320, 144))
    orbit.alpha_composite(title_word('ORBIT', 302, 81, ['ffffff', 'adfaff', '388fec', 'fcffff', '8feeff'],
                                     'e2ffff', '35157b', 24, 5), (1, 0))
    orbit.alpha_composite(title_word('P I N B A L L', 229, 31, ['fff8fa', 'ff93e7', 'ff318e'],
                                     'ffebff', '60105c', 12), (43, 94))
    orbit.save(OUT / 'orbit-title.png')

    snake = Image.new('RGBA', (320, 144))
    for i, ch in enumerate('SNAKE'):
        tile = title_word(ch, 55, 81 if i in (0, 4) else 75, ['ffffb4', 'feea52', 'ffad24'],
                          'ffffdd', '115636', 0, 8).rotate([11, 4, -4, -5, -12][i], Image.Resampling.BICUBIC, expand=True)
        snake.alpha_composite(tile, (32 + i * 62 - tile.width // 2, [25, 15, 10, 15, 24][i]))
    snake.save(OUT / 'snake-title.png')

    sen = Image.new('RGBA', (360, 120))
    sen.alpha_composite(title_word('SENTINEL', 344, 68, ['fffff5', 'e4e5df', 'b2c0bf'], 'deddd5', '0d2027', 0, 4), (0, 28))
    draw = ImageDraw.Draw(sen)
    draw.text((7, 1), 'T H E   W R L D', font=font(18), fill='#ff9850')
    draw.rectangle((169, 10, 349, 12), '#ff873d')
    for _ in range(1800):
        x, y = random.randrange(354), random.randrange(34, 102)
        if sen.getpixel((x, y))[0] > 120:
            draw.point((x, y), random.choice(('#859897', '#a4adaa', '#6a8488')))
    sen.save(OUT / 'sentinel-title.png')


def scaled(points):
    return tuple(round(v * AA) for v in points)


def field():
    space = Image.open(OUT / 'orbit-keyart.jpg')
    bg = Image.new('RGB', (700, 640), '#06081b')
    table = ImageOps.fit(space, (420, 640), RES, centering=(0.91, 0.5))
    bg.paste(Image.blend(table, Image.new('RGB', table.size, '#070729'), 0.56))
    bg.paste(ImageOps.fit(space, (280, 310), RES, centering=(1, 0.25)), (420, 0))
    draw = ImageDraw.Draw(bg, 'RGBA')
    for y in range(310):
        draw.line((420, y, 699, y), (6, 8, 27, min(255, max(0, (y - 154) * 2))))
    for x in range(426, 700, 14):
        for y in range(310, 640, 14):
            draw.point((x, y), '#243050')
    bg = bg.resize((700 * AA, 640 * AA), RES)
    d = ImageDraw.Draw(bg, 'RGBA')

    def line(points, color, width=1):
        d.line(scaled(points), fill=color, width=round(width * AA), joint='curve')

    def circle(x, y, r, color, border=None, thick=1):
        d.ellipse(scaled((x - r, y - r, x + r, y + r)), fill=color, outline=border, width=round(thick * AA))

    for _ in range(170):
        x, y = random.randint(21, 367), random.randint(15, 580)
        circle(x, y, random.choice([0.4, 0.5, 0.8, 1.1]), random.choice(['#a3ccff', '#ff95e3', '#569ddf']))
    for radius in (107, 111, 127):
        circle(205, 248, radius, None, (130, 199, 255, 110), 0.7)
    for i in range(72):
        a = i * math.pi / 36
        circle(205 + 117 * math.cos(a), 248 + 117 * math.sin(a), 1.5 if i % 3 == 0 else 0.65, '#91cbff')
    for x, y in [(150, 230), (260, 220), (205, 300)]:
        for r, col in [(35, '#090d25'), (33, '#506593'), (30, '#131837'), (28, '#0bfaff')]:
            circle(x, y, r, col)
    for x in (165, 225, 285):
        d.rounded_rectangle(scaled((x - 12, 63, x + 12, 117)), 12, '#101633', '#737da9', 3)
        for y in (71, 78):
            line((x - 6, y - 2, x, y + 1, x + 6, y - 2), '#88bef3', 1.5)
    for x in (56, 335):
        for i in range(4):
            circle(x, 153 + i * 24, 6, '#ff5075' if i % 2 else '#743999', '#ffb2e7')
    for x in (20, 400):
        for dx, col in [(13, '#272c50'), (9, '#7482b2'), (6, '#131938')]:
            u = x + (-dx if x == 20 else dx)
            line((u, 156, u, 640), col, 2)
    for y in range(210, 600, 14):
        line((375, y + 7, 385, y, 395, y + 7), '#744692', 2)
    for side in range(2):
        def sx(x):
            return 390 - x if side else x
        d.polygon(scaled((sx(70), 430, sx(120), 520, sx(70), 500)), '#561e6b')
        for y in range(468, 498, 6):
            line((sx(76), y, sx(85 + (y - 468) * 0.6), y + 5), '#ff58a5', 2)
        for y in range(410, 555, 29):
            circle(sx(49), y, 4, '#1c2151', '#72e6ff')
        for i in range(6):
            circle(sx(78 + i * 10), 548 + i * 6.5, 3, '#85feff')
    for x in (46, 344):
        for y in (256, 284, 312):
            line((x - 8, y + 7, x, y - 7, x + 8, y + 7, x, y + 3, x - 8, y + 7), '#78deff', 1.8)
    for i in range(3):
        y = 340 + i * 26
        d.rounded_rectangle(scaled((32, y - 12, 69, y + 12)), 9, '#1c2953', '#7983bb', 3)
        d.text(scaled((56, y)), str(i + 1), font=font(13 * AA), anchor='mm', fill='#ffc2ed')
    for y in (476, 488, 500):
        line((172, y, 195, y - 6, 218, y), '#f587fa', 2)
    for x in (130, 260):
        circle(x, 590, 13, '#151a4d', '#afb8ee', 2)
    line((419, 0, 419, 640), '#596bb4', 2)
    for y in (266, 273, 280):
        line((425, y, 700, y - 42), '#384482', 2)
    bg = bg.resize((700, 640), RES)
    logo = Image.open(OUT / 'orbit-title.png')
    for box in [(124, 376, 272, 443), (437, 24, 683, 135)]:
        layer = logo.resize((box[2] - box[0], box[3] - box[1]), RES)
        bg.paste(layer, box[:2], layer)
    bg.save(OUT / 'orbit-board.jpg', quality=94, subsampling=0, optimize=True)


def garden():
    bg = ImageOps.fit(Image.open(OUT / 'snake-keyart.jpg'), (728, 540), RES)
    d = ImageDraw.Draw(bg, 'RGBA')
    d.rectangle((0, 0, 727, 539), (0, 32, 23, 90))
    for gap, color in [(9, '#0b3027'), (6, '#97622f'), (4, '#ffc467'), (2, '#482b24')]:
        d.rounded_rectangle((56 - gap, 70 - gap, 671 + gap, 509 + gap), gap, color)
    for y in range(20):
        for x in range(28):
            u, v = 56 + x * 22, 70 + y * 22
            shade = int(12 * math.cos((x - 14) * 0.2) + 9 * math.cos((y - 8) * 0.26)) + random.randint(-3, 3) + ((x + y) % 2) * 10
            d.rectangle((u, v, u + 21, v + 21), (40 + shade, 100 + shade, 68 + shade))
            for _ in range(7):
                a, b = u + random.randrange(17), v + random.randrange(16)
                d.line((a, b + 3, a + 2, b + 2), (191, 255, 145, random.randrange(8, 26)), 1)
            if random.random() < 0.12:
                d.polygon((u + 8, v + 13, u + 4, v + 9, u + 10, v + 11, u + 15, v + 6, u + 12, v + 14), (9, 50, 29, 55))
    for x in (33, 694):
        for y in range(92, 500, 31):
            dx = random.choice((-9, 9))
            d.ellipse((x - 6 + dx, y - 12, x + 6 + dx, y + 12), '#548e34', '#204729', 2)
            d.line((x + dx, y - 5, x + dx, y + 8), '#afcc55')
            if random.random() < 0.25:
                for a in range(5):
                    xx, yy = x + 7 * math.cos(a * 1.257), y + 7 * math.sin(a * 1.257)
                    d.ellipse((xx - 5, yy - 5, xx + 5, yy + 5), '#fa6c44')
                d.ellipse((x - 4, y - 4, x + 4, y + 4), '#ffdc59')
    bg.save(OUT / 'snake-board.jpg', quality=92, subsampling=0, optimize=True)


def sprites():
    # Two of the twelve cells are selected for the particle system too:
    # orbit cell 7 is its engine flare; those cells contain no baked shadow.
    for game, cell, count in [('orbit', 64, 8), ('snake', 32, 12)]:
        sheet = Image.new('RGBA', (cell * count, cell))
        for i in range(count):
            tile = Image.new('RGBA', (cell * AA, cell * AA))
            d = ImageDraw.Draw(tile)

            def box(x, y, w, h):
                return scaled((cell / 2 + x, cell / 2 + y, cell / 2 + x + w, cell / 2 + y + h))

            def oval(x, y, rx, ry, c):
                d.ellipse(box(x - rx, y - ry, rx * 2, ry * 2), c)

            def dot(x, y, r, c):
                oval(x, y, r, r, c)

            def gem(r, lo, hi):
                for j in range(r * AA, 0, -1):
                    t = 1 - j / (r * AA)
                    dot(-r * 0.3 * t, -r * 0.46 * t, j / AA,
                        tuple(round(a + (b - a) * t) for a, b in zip(rgb(lo), rgb(hi))))

            def shine(x, y, r):
                oval(x, y, r, r * 0.6, (255, 255, 239, 227))

            if game == 'orbit':
                if i < 6:
                    col = ['28eaf6', 'ffa530', 'ff389d'][i % 3]
                    dot(0, 2, 27, '#080d2c'); dot(0, 0, 26, '#ffffff'); dot(0, 0, 25, '#414167')
                    for a in range(16):
                        dot(22 * math.cos(a * math.pi / 8), 22 * math.sin(a * math.pi / 8), 2,
                            rgb(col) if i < 3 else 'white')
                    dot(0, 0, 19, '#090b35')
                    gem(17, col if i >= 3 else '211449', 'ffffec' if i >= 3 else col)
                    for x, y, r in ((7, -4, 3), (-5, 6, 4), (2, 10, 2)):
                        dot(x, y + 1, r, rgb(col)); dot(x, y, r, (37, 20, 74, 150))
                    shine(-6, -8, 4)
                elif i == 6:
                    dot(0, 1, 9, '#050722'); dot(0, 0, 8.4, '#f9fcff'); gem(8, '314482', 'ffffff')
                    oval(0, 1, 7, 2, '#1b1c50'); oval(0, 3, 6, 2, '#778deb'); shine(-3, -4, 3); shine(4, 4, 1.6)
                else:
                    for r in range(31, 0, -1):
                        dot(0, 0, r, (255, 131, 42, int(209 * (1 - r / 32) ** 2)))
                    dot(0, 0, 6, '#fffecd'); shine(0, 0, 3)
            else:
                oval(0, 3, 11, 10, (9, 29, 26, 134))
                if i < 8:
                    d.line(scaled((24, 16, 29, 16, 31, 14)), '#ff6575', 5)
                    d.line(scaled((29, 16, 31, 18)), '#ff6575', 4)
                    oval(-1, 0, 12, 11.8, '#113523'); gem(11, '75c627', 'e9ff65')
                    oval(5, 0, 6, 5, '#bfed50')
                    for side in (-1, 1):
                        y = 6 * side
                        oval(2, y, 5, 4 if i < 4 else 1.2, '#203d26')
                        if i < 4:
                            oval(2, y, 4, 3.5, '#fffddb'); dot(3, y, 2.8, '#102223'); dot(4, y - 1, 1, 'white')
                        dot(8, 2 * side, 0.85, '#394c19')
                    tile = tile.rotate(-90 * (i % 4))
                elif i == 8:
                    dot(0, 0, 11.5, '#163d27'); gem(10, '43af33', 'd2fb50')
                    d.polygon(scaled((16, 10, 22, 16, 16, 22, 10, 16)), 'white')
                    d.polygon(scaled((14, 10, 18, 16, 14, 22, 10, 16)), '#188547')
                    dot(0, 0, 2, '#76dc3e'); shine(-5, -5, 2)
                elif i == 9:
                    dot(0, 0, 9, '#164428'); gem(8, '28994d', 'bcf04b'); shine(-3, -4, 2)
                else:
                    dot(0, 1, 10, '#842235' if i == 10 else '#915121')
                    gem(9, 'de1630' if i == 10 else 'ff990b', 'ff9960' if i == 10 else 'fff584')
                    d.line(scaled((16, 10, 14, 3)), '#5c3521', 5); oval(3, -10, 4, 2.3, '#9bea3e'); shine(-4, -3, 2.7)
            sheet.paste(tile.resize((cell, cell), RES), (i * cell, 0))
        sheet.save(OUT / (game + '-sprites.png'), optimize=True)


if __name__ == '__main__':
    OUT.mkdir(parents=True, exist_ok=True)
    if len(sys.argv) > 1:
        import_art(Path(sys.argv[1]))
    random.seed(1979)
    titles()
    field()
    garden()
    sprites()
