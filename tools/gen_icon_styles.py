#!/usr/bin/env python3
"""Generate the macOS-style and Windows XP-style icon atlases.

Each atlas uses the same layout as assets/icons.bin:
    uint32 icon_count, uint32 size_count,
    for every icon in gen_assets.ICONS order: for 48, 32, 16: uint32 size + ARGB uint32 pixels

The artwork is derived from the shipped icon sources so every icon stays recognizable:
  * macOS: rounded Big Sur app tile with a tinted gradient, gloss, rim and shadow
  * Windows XP: saturated, bold-outlined, glossy icons with a Luna-era highlight
"""
import colorsys
import os
import struct
import sys

import numpy as np
from PIL import Image, ImageDraw, ImageEnhance, ImageFilter

TOOLS = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(TOOLS)
sys.path.insert(0, TOOLS)
import gen_assets  # noqa: E402

SIZES = [48, 32, 16]
CELL = 512


def source_art(name, fn):
    override = gen_assets.AERO_FILES.get(name)
    if override:
        path = os.path.join(ROOT, "assets", "aero-icons", override)
        if os.path.isfile(path):
            img = gen_assets.aero_icon(path)
            return img.resize((CELL, CELL), Image.LANCZOS)
    img = fn()
    return img.resize((CELL, CELL), Image.LANCZOS)


def crop_alpha(img):
    bbox = img.split()[3].getbbox()
    return img.crop(bbox) if bbox else img


def alpha_mostly_opaque(img):
    a = np.asarray(img.resize((32, 32), Image.BILINEAR)).astype(np.int32)[..., 3]
    return (a > 200).mean() > 0.90


def dominant_hue(img):
    arr = np.asarray(img.resize((64, 64), Image.BILINEAR)).astype(np.float32)
    a = arr[..., 3] > 40
    if not a.any():
        return 0.58, 0.55
    rgb = arr[a, :3].mean(axis=0) / 255.0
    h, l, s = colorsys.rgb_to_hls(float(rgb[0]), float(rgb[1]), float(rgb[2]))
    if s < 0.10:
        return (0.58 if l < 0.78 else 0.60), 0.42
    if s < 0.22:
        s = 0.42
    return h, min(0.72, max(0.38, s + 0.12))


def gradient_tile(size, top, bottom):
    t = np.linspace(0.0, 1.0, size, dtype=np.float32)[:, None, None]
    top = np.array(top, dtype=np.float32)[None, None, :]
    bottom = np.array(bottom, dtype=np.float32)[None, None, :]
    arr = (top * (1.0 - t) + bottom * t)
    rgb = np.broadcast_to(arr, (size, size, 3)).astype(np.uint8)
    out = np.empty((size, size, 4), dtype=np.uint8)
    out[..., :3] = rgb
    out[..., 3] = 255
    return Image.fromarray(out, "RGBA")


def squircle_mask(size, box, radius):
    scale = 2
    m = Image.new("L", (size * scale, size * scale), 0)
    d = ImageDraw.Draw(m)
    x0, y0, x1, y1 = [v * scale for v in box]
    d.rounded_rectangle((x0, y0, x1, y1), radius=radius * scale, fill=255)
    return m.resize((size, size), Image.LANCZOS)


def offset_mask(mask, dx, dy):
    out = Image.new("L", mask.size, 0)
    out.paste(mask, (dx, dy))
    return out


def subtract_mask(a, b):
    return Image.fromarray(np.clip(np.asarray(a, dtype=np.int16) - np.asarray(b, dtype=np.int16), 0, 255).astype(np.uint8), "L")


def add_shadow(out, mask, dx=6, dy=16, blur=14, strength=0.48):
    if mask.size != out.size:
        fit = Image.new("L", out.size, 0)
        fit.paste(mask, (0, 0))
        mask = fit
    sh = Image.new("RGBA", out.size, (0, 0, 0, 0))
    sm = offset_mask(mask, dx, dy).filter(ImageFilter.GaussianBlur(blur)).point(lambda v: int(v * strength))
    black = Image.new("RGBA", out.size, (0, 0, 0, 0))
    black.putalpha(sm)
    sh.alpha_composite(black)
    out.alpha_composite(sh)


def bevel_overlay(art, light_strength=0.55, dark_strength=0.30):
    """Soft top-left highlight and bottom-right shade clipped to the icon alpha."""
    a = art.split()[3]
    S = art.size
    rim_hi = subtract_mask(a, offset_mask(a, 5, 5)).filter(ImageFilter.GaussianBlur(1.0))
    rim_lo = subtract_mask(a, offset_mask(a, -5, -5)).filter(ImageFilter.GaussianBlur(1.4))
    hi = Image.new("RGBA", S, (255, 255, 255, 0))
    hi.putalpha(rim_hi.point(lambda v: int(v * light_strength)))
    lo = Image.new("RGBA", S, (0, 12, 30, 0))
    lo.putalpha(rim_lo.point(lambda v: int(v * dark_strength)))
    return Image.alpha_composite(Image.alpha_composite(art, lo), hi)


def gloss_overlay(art, alpha_max=100, top=0.03, bottom=0.54, sheen=True):
    """Aqua-style glossy sheen across the upper part of the artwork."""
    a = art.split()[3]
    w, h = art.size
    yy = np.arange(h, dtype=np.float32)[:, None]
    fall = np.clip(1.0 - (yy - h * top) / max(1.0, h * (bottom - top)), 0.0, 1.0)
    fall = fall ** 1.25
    av = np.asarray(a, dtype=np.float32) / 255.0
    g = (fall * av * alpha_max).astype(np.uint8)
    gm = np.broadcast_to(g, (h, w))
    if sheen:
        # a slanted curved highlight like Mac OS X's glossy buttons
        ell = Image.new("L", (w, h), 0)
        ed = ImageDraw.Draw(ell)
        ed.ellipse((int(-w * 0.08), int(h * 0.01), int(w * 0.92), int(h * 0.43)), fill=255)
        ell = ell.filter(ImageFilter.GaussianBlur(18))
        em = np.asarray(ell, dtype=np.float32) / 255.0
        gm = np.clip(gm.astype(np.float32) + (em * av * 72).astype(np.float32), 0, 255).astype(np.uint8)
    glow = Image.new("RGBA", (w, h), (255, 255, 255, 0))
    glow.putalpha(Image.fromarray(gm, "L"))
    return Image.alpha_composite(art, glow)


def mac_photo(src):
    S = CELL
    art = crop_alpha(src)
    side = min(art.width, art.height)
    art = art.crop(((art.width - side) // 2, (art.height - side) // 2,
                    (art.width + side) // 2, (art.height + side) // 2)).resize((S - 64, S - 64), Image.LANCZOS)
    inner = Image.new("RGBA", (S - 64, S - 64), (0, 0, 0, 0))
    inner.paste(art, (0, 0))
    mask = squircle_mask(S - 64, (0, 0, S - 64, S - 64), 58)
    inner.putalpha(mask)
    inner = gloss_overlay(inner, alpha_max=74, bottom=0.48, sheen=False)
    frame = Image.new("RGBA", (S - 20, S - 20), (0, 0, 0, 0))
    frame_mask = squircle_mask(S - 20, (0, 0, S - 20, S - 20), 68)
    white = Image.new("RGBA", (S - 20, S - 20), (245, 247, 250, 255))
    white.putalpha(frame_mask)
    frame.alpha_composite(white)
    frame.alpha_composite(inner, (22, 22))
    out = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    fullmask = Image.new("L", (S, S), 0)
    fullmask.paste(frame_mask, (10, 10))
    add_shadow(out, fullmask, dx=4, dy=16, blur=14, strength=0.45)
    out.alpha_composite(frame, (10, 10))
    return out


FOLDER_NAMES = {"folder", "folder_open", "my_documents", "my_music", "my_videos", "my_pictures",
                "downloads", "shell_folder", "zip_folder"}


def mac_folder(name):
    """A glossy Mac OS X blue folder with depth, rounded tab and a glossy front."""
    S = CELL
    W = 512

    def grad_fill(mask, top, bottom):
        arr = np.zeros((S, S, 4), dtype=np.uint8)
        yy = np.linspace(0.0, 1.0, S, dtype=np.float32)[:, None, None]
        topc = np.array(top, dtype=np.float32)[None, None, :]
        botc = np.array(bottom, dtype=np.float32)[None, None, :]
        arr[..., :3] = np.broadcast_to(topc * (1 - yy) + botc * yy, (S, S, 3)).astype(np.uint8)
        arr[..., 3] = np.asarray(mask, dtype=np.uint8)
        return Image.fromarray(arr, "RGBA")

    # back of the folder and its tab
    back_mask = Image.new("L", (S, S), 0)
    bd = ImageDraw.Draw(back_mask)
    bd.rounded_rectangle((68, 142, 448, 405), radius=34, fill=255)
    bd.rounded_rectangle((68, 104, 238, 185), radius=24, fill=255)
    bd.polygon([(208, 104), (258, 104), (292, 146), (208, 146)], fill=255)
    back = grad_fill(back_mask, (38, 122, 224), (17, 72, 170))
    back = Image.alpha_composite(back, Image.composite(
        Image.new("RGBA", (S, S), (255, 255, 255, 28)), Image.new("RGBA", (S, S), (0, 0, 0, 0)), back_mask))

    # front face
    front_y = 196 if name == "folder_open" else 168
    front_mask = Image.new("L", (S, S), 0)
    fd = ImageDraw.Draw(front_mask)
    if name == "folder_open":
        fd.rounded_rectangle((46, front_y, 464, 420), radius=32, fill=255)
        fd.polygon([(46, front_y + 28), (464, front_y), (464, front_y + 48), (46, front_y + 76)], fill=255)
    else:
        fd.rounded_rectangle((54, front_y, 456, 416), radius=32, fill=255)
    front = grad_fill(front_mask, (142, 218, 255), (23, 118, 238))
    # deeper blue lower half and bright upper gloss
    yy = np.linspace(0.0, 1.0, S, dtype=np.float32)[:, None]
    arr = np.asarray(front).astype(np.float32)
    shade = np.clip((yy - 0.48) / 0.5, 0.0, 1.0)[..., None] * 62.0
    arr[..., :3] = np.clip(arr[..., :3] - shade, 0, 255)
    arr[..., :3] = np.clip(arr[..., :3] + (np.clip(1.0 - yy / 0.42, 0.0, 1.0)[..., None] * 14.0), 0, 255)
    front = Image.fromarray(arr.astype(np.uint8), "RGBA")
    # glossy top band clipped to the front
    gloss = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    ga = np.zeros((S, S, 4), dtype=np.uint8)
    fy = np.clip(1.0 - (np.arange(S, dtype=np.float32) - front_y) / 105.0, 0.0, 1.0)
    ga[..., :3] = 255
    ga[..., 3] = (fy[:, None] * np.asarray(front_mask, dtype=np.float32) * 0.46).astype(np.uint8)
    gloss = Image.fromarray(ga, "RGBA")
    front = Image.alpha_composite(front, gloss)
    # crisp inner rim
    rim = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    rd = ImageDraw.Draw(rim)
    if name == "folder_open":
        rd.rounded_rectangle((48, front_y + 2, 462, 418), radius=30, outline=(220, 246, 255, 130), width=4)
    else:
        rd.rounded_rectangle((56, front_y + 2, 454, 414), radius=30, outline=(220, 246, 255, 130), width=4)
    front = Image.alpha_composite(front, rim)
    # small emblem on special folders
    em = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    ed = ImageDraw.Draw(em)
    cx, cy = 255, 300
    white = (255, 255, 255, 240)
    if name == "my_documents":
        ed.polygon([(cx - 48, cy - 58), (cx + 20, cy - 58), (cx + 48, cy - 30), (cx + 48, cy + 62),
                    (cx - 48, cy + 62)], fill=(246, 250, 255, 245), outline=(180, 210, 240, 255))
        ed.polygon([(cx + 20, cy - 58), (cx + 48, cy - 30), (cx + 20, cy - 30)], fill=(198, 222, 248, 255))
        for i in range(4):
            ed.line((cx - 28, cy - 8 + i * 16, cx + 28, cy - 8 + i * 16), fill=(110, 160, 220, 220), width=4)
    elif name == "my_music":
        ed.ellipse((cx - 48, cy + 26, cx - 10, cy + 60), fill=white)
        ed.ellipse((cx + 10, cy + 8, cx + 48, cy + 42), fill=white)
        ed.rectangle((cx - 22, cy - 38, cx - 10, cy + 42), fill=white)
        ed.rectangle((cx + 36, cy - 56, cx + 48, cy + 24), fill=white)
        ed.polygon([(cx - 22, cy - 38), (cx + 48, cy - 58), (cx + 48, cy - 30), (cx - 22, cy - 10)], fill=white)
    elif name == "my_videos":
        ed.rounded_rectangle((cx - 62, cy - 40, cx + 62, cy + 46), radius=12, fill=white)
        ed.polygon([(cx - 14, cy - 18), (cx + 26, cy + 3), (cx - 14, cy + 24)], fill=(30, 120, 230, 255))
    elif name == "my_pictures":
        ed.rounded_rectangle((cx - 64, cy - 46, cx + 64, cy + 46), radius=10, fill=(245, 250, 255, 245))
        ed.ellipse((cx + 24, cy - 34, cx + 46, cy - 12), fill=(255, 200, 70, 255))
        ed.polygon([(cx - 52, cy + 34), (cx - 12, cy - 14), (cx + 14, cy + 16), (cx + 32, cy - 2), (cx + 56, cy + 34)],
                   fill=(70, 160, 100, 255))
    elif name == "downloads":
        ed.rounded_rectangle((cx - 68, cy + 16, cx + 68, cy + 52), radius=14, outline=white, width=9)
        ed.rectangle((cx - 12, cy - 56, cx + 12, cy + 14), fill=white)
        ed.polygon([(cx - 42, cy - 4), (cx, cy + 38), (cx + 42, cy - 4)], fill=white)
    elif name == "zip_folder":
        for i in range(6):
            y = cy - 48 + i * 17
            ed.rectangle((cx - 9, y, cx + 9, y + 9), fill=white)
            ed.rectangle((cx - 15, y + 8, cx + 15, y + 13), fill=(235, 245, 255, 240))
    if name in ("my_documents", "my_music", "my_videos", "my_pictures", "downloads", "zip_folder"):
        # soft shadow behind emblem and a faint gloss
        em_sh = Image.new("RGBA", (S, S), (0, 0, 0, 0))
        em_sh.putalpha(em.split()[3].point(lambda v: int(v * 0.28)))
        em_sh = em_sh.filter(ImageFilter.GaussianBlur(5))
        front = Image.alpha_composite(front, offset_mask_rgba(em_sh, 2, 5))
        front = Image.alpha_composite(front, em)
        front = gloss_overlay(front, alpha_max=34, bottom=0.45, sheen=False)
    out = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    full_mask = Image.new("L", (S, S), 0)
    full_mask.paste(back_mask, (0, 0))
    full_mask = ImageChops_lighter(full_mask, front_mask)
    add_shadow(out, full_mask, dx=5, dy=16, blur=14, strength=0.45)
    out.alpha_composite(back)
    out.alpha_composite(front)
    return out


def offset_mask_rgba(img, dx, dy):
    out = Image.new("RGBA", img.size, (0, 0, 0, 0))
    out.alpha_composite(img, (dx, dy))
    return out


def ImageChops_lighter(a, b):
    return Image.fromarray(np.maximum(np.asarray(a), np.asarray(b)), "L")


def mac_object(src, name):
    """A glossy, softly beveled 3D Mac OS X-style object with a grounded shadow."""
    S = CELL
    art = crop_alpha(src)
    art.thumbnail((int(S * 0.90), int(S * 0.90)), Image.LANCZOS)
    if art.width < 1 or art.height < 1:
        return Image.new("RGBA", (S, S), (0, 0, 0, 0))
    rgb = art.convert("RGB")
    rgb = ImageEnhance.Color(rgb).enhance(1.20)
    rgb = ImageEnhance.Contrast(rgb).enhance(1.07)
    rgb = ImageEnhance.Brightness(rgb).enhance(1.04)
    art = Image.merge("RGBA", (*rgb.split(), art.split()[3]))
    # put it in the middle with room for the shadow and a slight bottom reflection
    canvas = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    x = (S - art.width) // 2
    y = (S - art.height) // 2 - 6
    body = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    body.alpha_composite(art, (x, y))
    body = bevel_overlay(body, light_strength=0.52, dark_strength=0.30)
    body = gloss_overlay(body, alpha_max=84, top=0.02, bottom=0.54, sheen=True)
    mask = body.split()[3]
    add_shadow(canvas, mask, dx=5, dy=18, blur=14, strength=0.42)
    canvas.alpha_composite(body)
    return canvas


def mac_style(src, name):
    if name.startswith("user_"):
        return mac_photo(src)
    if name in FOLDER_NAMES:
        return mac_folder(name)
    return mac_object(src, name)


def xp_style(src, name):
    S = CELL
    art = crop_alpha(src)
    maxw = int(S * 0.88)
    art.thumbnail((maxw, maxw), Image.LANCZOS)
    canvas = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    x = (S - art.width) // 2
    y = (S - art.height) // 2
    # Luna-era saturated colours and a little contrast
    rgb = art.convert("RGB")
    rgb = ImageEnhance.Color(rgb).enhance(1.48)
    rgb = ImageEnhance.Contrast(rgb).enhance(1.10)
    rgb = ImageEnhance.Brightness(rgb).enhance(1.05)
    art = Image.merge("RGBA", (*rgb.split(), art.split()[3]))
    # thick dark outline behind the artwork
    a = art.split()[3]
    dilated = a.filter(ImageFilter.MaxFilter(9))
    border = ImageChops_subtract(dilated, a)
    border = border.point(lambda v: int(v * 0.88))
    outline = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    ol = Image.new("RGBA", art.size, (26, 20, 12, 0))
    ol.putalpha(border)
    outline.alpha_composite(ol, (x, y))
    # glossy highlight clipped to the silhouette
    glow = Image.new("RGBA", art.size, (255, 255, 255, 0))
    yy = np.arange(art.height, dtype=np.float32)[:, None]
    top = int(art.height * 0.06)
    mid = int(art.height * 0.48)
    g = np.clip(1.0 - (yy - top) / max(1.0, mid - top), 0.0, 1.0)
    gl = np.broadcast_to((g * 105).astype(np.uint8), (art.height, art.width))
    gmask = Image.fromarray(gl, "L")
    # combine with the art alpha so transparent areas do not glow
    gmask = ImageChops_multiply(gmask, a) if False else Image.fromarray(
        (np.asarray(gmask, dtype=np.uint16) * np.asarray(a, dtype=np.uint16) // 255).astype(np.uint8), "L")
    glow.putalpha(gmask)
    # dark lower rim for depth
    shade = np.zeros((art.height, art.width, 4), dtype=np.uint8)
    yb = np.clip((np.arange(art.height, dtype=np.float32) - art.height * 0.62) / max(1.0, art.height * 0.38), 0.0, 1.0)
    shade[..., 3] = (yb[:, None] * np.asarray(a, dtype=np.float32) * 0.28).astype(np.uint8)
    shade_img = Image.fromarray(shade, "RGBA")
    body = Image.alpha_composite(art, glow)
    body = Image.alpha_composite(body, shade_img)
    # shadow behind outline
    shadow = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    shmask = Image.new("L", (S, S), 0)
    shmask.paste(dilated, (x + 4, y + 12))
    shmask = shmask.filter(ImageFilter.GaussianBlur(7)).point(lambda v: int(v * 0.42))
    black = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    black.putalpha(shmask)
    shadow.alpha_composite(black)
    canvas.alpha_composite(shadow)
    canvas.alpha_composite(outline, (0, 0))
    canvas.alpha_composite(body, (x, y))
    return canvas


def ImageChops_subtract(a, b):
    return Image.fromarray(np.clip(np.asarray(a, dtype=np.int16) - np.asarray(b, dtype=np.int16), 0, 255).astype(np.uint8), "L")


def pack_atlas(path, transform):
    out = bytearray(struct.pack("<II", len(gen_assets.ICONS), len(SIZES)))
    preview = Image.new("RGBA", (len(gen_assets.ICONS) * 52, 104), (236, 233, 216, 255))
    for k, (name, fn) in enumerate(gen_assets.ICONS):
        src = source_art(name, fn)
        art = transform(src, name)
        for s in SIZES:
            small = art.resize((s, s), Image.LANCZOS)
            if s == 16:
                small = small.filter(ImageFilter.UnsharpMask(radius=0.6, percent=60, threshold=0))
            out += struct.pack("<I", s)
            for (r, g, b, al) in small.getdata():
                out += struct.pack("<I", (al << 24) | (r << 16) | (g << 8) | b)
        preview.alpha_composite(art.resize((48, 48), Image.LANCZOS), (k * 52, 2))
        preview.alpha_composite(art.resize((32, 32), Image.LANCZOS), (k * 52 + 8, 54))
    open(path, "wb").write(out)
    return preview


def main():
    mac_path = os.path.join(ROOT, "assets", "icons-mac.bin")
    xp_path = os.path.join(ROOT, "assets", "icons-xp.bin")
    print("generating macOS style icons...")
    pm = pack_atlas(mac_path, mac_style)
    pm.save(os.path.join(ROOT, "assets", "icons-mac-preview.png"))
    print("generating Windows XP style icons...")
    px = pack_atlas(xp_path, xp_style)
    px.save(os.path.join(ROOT, "assets", "icons-xp-preview.png"))
    print("wrote", mac_path, os.path.getsize(mac_path), "bytes")
    print("wrote", xp_path, os.path.getsize(xp_path), "bytes")


if __name__ == "__main__":
    main()
