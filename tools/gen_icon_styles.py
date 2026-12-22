#!/usr/bin/env python3
"""Build the macOS-style and Windows XP-style icon artwork and atlases.

The source artwork is generated from scratch from the text descriptions in
tools/icon_manifest.py (tools/icon_prompts.py prints the prompts).  The image
generator saves each icon on a flat magenta #FF00FF background under
build64/gen-icons/<style>/<name>.*.  This tool keys out the magenta, crops and
normalises each icon, writes 512 px masters to assets/icon-art/<style>/ and
packs assets/icons-mac.bin and assets/icons-xp.bin in the same layout as
assets/icons.bin:

    uint32 icon_count, uint32 size_count,
    for every icon in gen_assets.ICONS order: for 48, 32, 16:
        uint32 size + ARGB uint32 pixels

Usage:
    python tools/gen_icon_styles.py                 prepare raws, build atlases
    python tools/gen_icon_styles.py --prepare       key/crop raw art -> masters
    python tools/gen_icon_styles.py --atlas         masters -> .bin + previews
    python tools/gen_icon_styles.py --contact mac   QA sheet -> build64/contact-mac.png
    ... [--names name1,name2,...] [--out path]       restrict to some icons
"""
import argparse
import json
import os
import struct
import sys

import numpy as np
from PIL import Image, ImageDraw, ImageFilter, ImageFont

TOOLS = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(TOOLS)
sys.path.insert(0, TOOLS)
import gen_assets  # noqa: E402
from icon_manifest import REMOVED_ICONS  # noqa: E402

SIZES = [48, 32, 16]
MASTER = 512
RAW_DIR = os.path.join(ROOT, "build64", "gen-icons")
MASTER_DIR = os.path.join(ROOT, "assets", "icon-art")
EXTS = (".webp", ".png", ".jpg", ".jpeg", ".gif")
ICON_ORDER = [n for n, _ in gen_assets.ICONS]


def find_raw(style, name):
    d = os.path.join(RAW_DIR, style)
    for ext in EXTS:
        p = os.path.join(d, name + ext)
        if os.path.isfile(p):
            return p
    return None


def master_path(style, name):
    return os.path.join(MASTER_DIR, style, name + ".webp")


def key_chroma(img):
    """Turn a flat magenta-background render into RGBA.

    Only the border-connected background is keyed softly (so magenta/pink
    highlights inside e.g. a galaxy screen survive); tiny enclosed pure
    background patches are removed as well.  Edge pixels are un-mixed from the
    magenta colour so no purple fringe remains after downscaling.
    """
    rgb = np.asarray(img.convert("RGB"), dtype=np.float32)
    h, w, _ = rgb.shape
    r, g, b = rgb[..., 0], rgb[..., 1], rgb[..., 2]
    mg = np.minimum(r, b) - g

    edge = np.concatenate([
        rgb[:8].reshape(-1, 3), rgb[-8:].reshape(-1, 3),
        rgb[:, :8].reshape(-1, 3), rgb[:, -8:].reshape(-1, 3),
    ])
    emg = np.concatenate([
        mg[:8].ravel(), mg[-8:].ravel(), mg[:, :8].ravel(), mg[:, -8:].ravel(),
    ])
    magenta_edge = emg > 60
    if magenta_edge.sum() >= 100:
        bg = np.median(edge[magenta_edge], axis=0)
    else:
        bg = np.array([252.0, 3.0, 204.0], dtype=np.float32)
    bg_mg = float(min(bg[0], bg[2]) - bg[1])
    bg_mg = max(bg_mg, 120.0)

    dist = np.sqrt(((rgb - bg) ** 2).sum(axis=2))
    core = (mg > bg_mg * 0.78) | (dist < 45.0)

    # Border-connected background mask (PIL floodfill is C-fast).
    m = Image.fromarray(np.where(core, 255, 0).astype(np.uint8), "L").copy()
    step = max(4, min(w, h) // 200)
    for x in range(0, w, step):
        for y in (0, 0, h - 1, h - 1):
            if m.getpixel((x, y)) == 255:
                ImageDraw.floodfill(m, (x, y), 128, thresh=0)
    for y in range(0, h, step):
        for x in (0, 0, w - 1, w - 1):
            if m.getpixel((x, y)) == 255:
                ImageDraw.floodfill(m, (x, y), 128, thresh=0)
    border_connected = np.asarray(m) == 128
    bg_mask = border_connected | (dist < 30.0)

    # Soft band around the background: alpha from how magenta the pixel is.
    dil = np.asarray(Image.fromarray((bg_mask * 255).astype(np.uint8)).filter(ImageFilter.MaxFilter(9))) > 0
    band = dil & ~bg_mask
    a_m = np.clip((bg_mg + 30.0 - mg) / (bg_mg + 30.0), 0.0, 1.0)
    alpha = np.ones((h, w), dtype=np.float32)
    alpha[bg_mask] = 0.0
    alpha[band] = a_m[band]
    alpha[band & (a_m < 0.03)] = 0.0
    alpha = drop_tiny_components(alpha)

    out = rgb.copy()
    semi = (alpha > 0.02) & (alpha < 0.995)
    a3 = alpha[semi][:, None]
    out[semi] = np.clip((rgb[semi] - (1.0 - a3) * bg[None, :]) / a3, 0.0, 255.0)
    out[alpha <= 0.02] = 0.0
    rgba = np.dstack([out.astype(np.uint8), (alpha * 255.0).round().astype(np.uint8)])
    border_bg = np.concatenate([
        bg_mask[:8].ravel(), bg_mask[-8:].ravel(),
        bg_mask[:, :8].ravel(), bg_mask[:, -8:].ravel(),
    ])
    info = {
        "bg": [int(round(v)) for v in bg],
        "bg_mg": round(bg_mg, 1),
        "border_key_fraction": round(float(border_connected.mean()), 4),
        "border_bg_fraction": round(float(border_bg.mean()), 4),
    }
    return Image.fromarray(rgba, "RGBA"), info


def drop_tiny_components(alpha, min_frac=0.00025, down=4):
    """Remove keying specks (tiny disconnected alpha blobs left by compression)."""
    from collections import deque
    h, w = alpha.shape
    sw, sh = max(1, w // down), max(1, h // down)
    small = np.asarray(
        Image.fromarray(((alpha > 0.08) * 255).astype(np.uint8), "L").resize((sw, sh), Image.BILINEAR)
    ) > 32
    visited = np.zeros_like(small, dtype=bool)
    keep = np.zeros_like(small, dtype=bool)
    min_area = max(1.0, min_frac * sw * sh)
    for y0 in range(sh):
        for x0 in np.nonzero(small[y0] & ~visited[y0])[0]:
            if visited[y0, x0]:
                continue
            q = deque([(y0, int(x0))])
            visited[y0, x0] = True
            comp = []
            while q:
                cy, cx = q.popleft()
                comp.append((cy, cx))
                for ny in range(max(0, cy - 1), min(sh, cy + 2)):
                    for nx in range(max(0, cx - 1), min(sw, cx + 2)):
                        if small[ny, nx] and not visited[ny, nx]:
                            visited[ny, nx] = True
                            q.append((ny, nx))
            if len(comp) >= min_area:
                for cy, cx in comp:
                    keep[cy, cx] = True
    keep_full = np.asarray(
        Image.fromarray((keep * 255).astype(np.uint8), "L").resize((w, h), Image.NEAREST)
    ) > 0
    return np.where(keep_full, alpha, 0.0)


def add_mac_shadow(canvas, mask, dx=7, dy=16, blur=14, strength=0.40):
    sh = Image.new("L", canvas.size, 0)
    sh.paste(mask, (dx, dy))
    sh = sh.filter(ImageFilter.GaussianBlur(blur)).point(lambda v: int(v * strength))
    black = Image.new("RGBA", canvas.size, (2, 8, 20, 0))
    black.putalpha(sh)
    canvas.alpha_composite(black)


def normalise(style, art):
    """Crop to the keyed object, fit it consistently on a 512 px canvas."""
    bbox = art.split()[3].point(lambda v: 255 if v > 16 else 0).getbbox()
    if not bbox:
        raise ValueError("empty alpha after keying")
    art = art.crop(bbox)
    target = 430 if style == "mac" else 448
    scale = target / max(art.width, art.height)
    nw = max(1, int(round(art.width * scale)))
    nh = max(1, int(round(art.height * scale)))
    art = art.resize((nw, nh), Image.LANCZOS)
    body = Image.new("RGBA", (MASTER, MASTER), (0, 0, 0, 0))
    x = (MASTER - nw) // 2
    y = (MASTER - nh) // 2 + (-10 if style == "mac" else 0)
    body.alpha_composite(art, (x, y))
    if style == "mac":
        canvas = Image.new("RGBA", (MASTER, MASTER), (0, 0, 0, 0))
        add_mac_shadow(canvas, body.split()[3])
        canvas.alpha_composite(body)
        return canvas
    return body


def validate(style, name, raw_img, rgba, info):
    warnings = []
    if info["border_key_fraction"] < 0.12 or info.get("border_bg_fraction", 1.0) < 0.45:
        warnings.append("background may not be flat magenta (bg %s, border %.2f)" % (
            info["bg"], info.get("border_bg_fraction", 0.0)))
    a = np.asarray(rgba.split()[3], dtype=np.float32) / 255.0
    coverage = float((a > 0.1).mean())
    if coverage < 0.05:
        warnings.append("object very small (%.3f opaque)" % coverage)
    if coverage > 0.92:
        warnings.append("object fills almost the whole frame (%.3f opaque)" % coverage)
    # bounding box should not be glued to the raw frame edge
    bbox = rgba.split()[3].point(lambda v: 255 if v > 40 else 0).getbbox()
    if bbox:
        x0, y0, x1, y1 = bbox
        w, h = rgba.size
        if x0 <= 2 or y0 <= 2 or x1 >= w - 2 or y1 >= h - 2:
            warnings.append("silhouette touches the image edge (may be cropped)")
    return warnings


def prepare(styles, names, force=False):
    report = {}
    for style in styles:
        os.makedirs(os.path.join(MASTER_DIR, style), exist_ok=True)
        os.makedirs(os.path.join(RAW_DIR, style), exist_ok=True)
        for name in names:
            out = master_path(style, name)
            if name in REMOVED_ICONS:
                if os.path.isfile(out):
                    os.remove(out)
                continue
            raw = find_raw(style, name)
            entry = {"raw": raw, "master": out, "warnings": []}
            if raw is None:
                if not os.path.isfile(out):
                    entry["warnings"].append("no raw image and no master")
                report["%s/%s" % (style, name)] = entry
                continue
            try:
                img = Image.open(raw)
                img.load()
                rgba, info = key_chroma(img)
                warnings = validate(style, name, img, rgba, info)
                master = normalise(style, rgba)
                master.save(out, "WEBP", quality=92, method=6)
                entry.update({"size": list(img.size), "info": info, "warnings": warnings})
            except Exception as e:  # noqa: BLE001
                entry["warnings"].append("failed: %s" % e)
            report["%s/%s" % (style, name)] = entry
    return report


def load_master(style, name):
    if name in REMOVED_ICONS:
        return Image.new("RGBA", (MASTER, MASTER), (0, 0, 0, 0))
    p = master_path(style, name)
    if not os.path.isfile(p):
        raise FileNotFoundError(p)
    img = Image.open(p).convert("RGBA")
    return img


def contact_sheet(style, names, out_path, cell=128, cols=8):
    names = [n for n in names if n not in REMOVED_ICONS]
    labels = True
    rows = (len(names) + cols - 1) // cols
    label_h = 18 if labels else 0
    ch = cell + label_h
    pad = 8
    W = cols * (cell + pad) + pad
    H = rows * (ch + pad) + pad
    sheet = Image.new("RGBA", (W, H), (245, 245, 245, 255))
    # light checker to reveal transparency
    tile = Image.new("RGBA", (16, 16), (235, 235, 235, 255))
    td = ImageDraw.Draw(tile)
    for yy in range(0, 16, 8):
        for xx in range(0, 16, 8):
            if ((xx // 8) + (yy // 8)) % 2 == 0:
                td.rectangle((xx, yy, xx + 7, yy + 7), fill=(220, 220, 220, 255))
    try:
        font = ImageFont.truetype("arial.ttf", 11)
    except Exception:  # noqa: BLE001
        font = ImageFont.load_default()
    for i, name in enumerate(names):
        r, c = divmod(i, cols)
        x = pad + c * (cell + pad)
        y = pad + r * (ch + pad)
        for ty in range(y, y + cell, 16):
            for tx in range(x, x + cell, 16):
                sheet.paste(tile, (tx, ty))
        try:
            icon = load_master(style, name).resize((cell, cell), Image.LANCZOS)
            sheet.alpha_composite(icon, (x, y))
        except FileNotFoundError:
            d = ImageDraw.Draw(sheet)
            d.rectangle((x, y, x + cell - 1, y + cell - 1), outline=(220, 60, 60, 255), width=2)
        d = ImageDraw.Draw(sheet)
        d.text((x + 2, y + cell + 3), name, fill=(20, 20, 20, 255), font=font)
    os.makedirs(os.path.dirname(out_path), exist_ok=True)
    sheet.convert("RGB").save(out_path)


def pack_atlas(style):
    out = bytearray(struct.pack("<II", len(gen_assets.ICONS), len(SIZES)))
    preview = Image.new("RGBA", (len(gen_assets.ICONS) * 52, 104), (236, 233, 216, 255))
    for k, name in enumerate(ICON_ORDER):
        art = load_master(style, name)
        for s in SIZES:
            small = art.resize((s, s), Image.LANCZOS)
            if s == 16:
                small = small.filter(ImageFilter.UnsharpMask(radius=0.6, percent=60, threshold=0))
            out += struct.pack("<I", s)
            for (r, g, b, al) in small.getdata():
                out += struct.pack("<I", (al << 24) | (r << 16) | (g << 8) | b)
        preview.alpha_composite(art.resize((48, 48), Image.LANCZOS), (k * 52, 2))
        preview.alpha_composite(art.resize((32, 32), Image.LANCZOS), (k * 52 + 8, 54))
    path = os.path.join(ROOT, "assets", "icons-%s.bin" % style)
    open(path, "wb").write(out)
    preview_path = os.path.join(ROOT, "assets", "icons-%s-preview.png" % style)
    preview.save(preview_path)
    print("wrote", path, len(out), "bytes; preview", preview_path)
    return path


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--prepare", action="store_true", help="turn raw generator outputs into masters")
    ap.add_argument("--atlas", action="store_true", help="pack .bin atlases from masters")
    ap.add_argument("--contact", choices=["mac", "xp"], help="write a QA contact sheet")
    ap.add_argument("--names", help="comma-separated icon names to restrict to")
    ap.add_argument("--style", choices=["mac", "xp"], help="restrict --prepare to one style")
    ap.add_argument("--out", help="output path for --contact")
    ap.add_argument("--json", help="write the prepare report as JSON")
    args = ap.parse_args()

    names = [n.strip() for n in args.names.split(",") if n.strip()] if args.names else ICON_ORDER
    bad = [n for n in names if n not in ICON_ORDER]
    if bad:
        raise SystemExit("unknown icon names: " + ", ".join(bad))

    if args.contact:
        out = args.out or os.path.join(ROOT, "build64", "contact-%s.png" % args.contact)
        contact_sheet(args.contact, names, out)
        print("wrote", out)
        return

    do_all = not (args.prepare or args.atlas)
    if args.prepare or do_all:
        styles = [args.style] if args.style else ["mac", "xp"]
        report = prepare(styles, names)
        if args.json:
            with open(args.json, "w", encoding="utf-8") as f:
                json.dump(report, f, indent=1)
        missing = [k for k, v in report.items() if any("no raw" in w for w in v["warnings"])]
        warned = {k: v["warnings"] for k, v in report.items() if v["warnings"] and k not in missing}
        print("prepared %d/%d entries; missing raw: %d; warnings: %d" % (
            len(report) - len(missing), len(report), len(missing), len(warned)))
        for k in missing[:20]:
            print("  missing", k)
        for k, ws in list(warned.items())[:20]:
            print("  warning", k, "; ".join(ws))
        if args.json:
            print("report", args.json)
    if args.atlas or do_all:
        for style in ("mac", "xp"):
            try:
                pack_atlas(style)
            except FileNotFoundError as e:
                print("cannot pack %s atlas yet: missing master %s" % (style, e))
    if do_all:
        for style in ("mac", "xp"):
            out = os.path.join(ROOT, "build64", "contact-%s.png" % style)
            try:
                contact_sheet(style, ICON_ORDER, out)
                print("wrote", out)
            except FileNotFoundError as e:
                print("contact sheet %s skipped: %s" % (style, e))


if __name__ == "__main__":
    main()
