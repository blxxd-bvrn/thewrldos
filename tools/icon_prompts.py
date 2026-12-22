#!/usr/bin/env python3
"""Build the image-generation prompts for the macOS-style and Windows XP-style
icon sets from tools/icon_manifest.py.

Usage:
    python tools/icon_prompts.py                  write build64/icon-prompts.json
    python tools/icon_prompts.py style name       print one prompt
"""
import json
import os
import sys

TOOLS = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(TOOLS)
sys.path.insert(0, TOOLS)
import gen_assets  # noqa: E402
from icon_manifest import ICON_ART, REMOVED_ICONS  # noqa: E402

MAC_TEMPLATE = (
    "macOS-style 3D icon, fresh original artwork for {subject}. {extra}. "
    "Stylized semi-realistic Apple Mac OS X / macOS icon aesthetic: sculpted glossy object "
    "with convincing 3D depth, rounded bevels, smooth studio lighting, subtle reflections and "
    "rich material detail, clearly stylized rather than photorealistic. Slight three-quarter "
    "perspective, centered, isolated on a perfectly flat solid pure magenta #FF00FF chroma-key "
    "background filling the whole frame, with no shadow cast on the background, no captions, "
    "no paragraphs, no watermark, no third-party brand logos or trademarks, {frame_rule}and no extra objects. "
    "Crisp clean silhouette, high detail, square composition."
)

XP_TEMPLATE = (
    "Slightly cartoonish classic Windows XP-era desktop icon, fresh original artwork for {subject}. {extra}. "
    "Inspired by early-2000s Windows XP icon packs (glossy 3D cartoon folders, file-format documents, "
    "media discs and drives) but a fresh original design: friendly cartoon 3D illustration with smooth "
    "rounded forms, a thin soft darker-colored outline around shapes, subtle glossy gradients and gentle "
    "highlights, slight three-quarter perspective, light airy colors with a subtle light-purple / lavender "
    "ambient tint in the shading and highlights, playful and simplified yet crisp and detailed, not "
    "photorealistic and never heavy thick black outlines. Centered, isolated on a perfectly flat solid pure "
    "magenta #FF00FF chroma-key background filling the whole frame, with no cast shadow on the "
    "background, no captions, no paragraphs, no watermark, no third-party brand logos or trademarks, no border frame, and "
    "no extra objects. Crisp clean silhouette, all details clearly visible, high detail, square composition."
)

# The classic icon-pack monitors in the reference show bright desktop imagery / a
# blue sky rather than the galaxy used by the macOS style.
XP_SUBJECT_OVERRIDES = {
    "computer": "a desktop computer with a rounded monitor on a sturdy stand",
    "cp_display": "a widescreen computer monitor with a small bright sun symbol on one corner",
    "desktop": "a desktop computer setup with a monitor, keyboard and mouse",
    "recycle_bin": "a wastebasket or recycling bin, slightly tapered with a rim and a recycling arrows emblem on the front, empty inside",
    "recycle_full": "a wastebasket overflowing with crumpled papers and a broken box sticking out of the top, recycling arrows emblem on the front",
    "folder_open": "an open classic tabbed file folder with the front flap tilted forward and a paper sheet peeking out",
    "my_documents": "a classic tabbed file folder with paper documents and a small document emblem on the front",
    "text_file": "a neat stack of two paper document sheets with folded corners and several horizontal lines",
    "notepad": "a spiral-bound notepad with lined pages and a bright yellow pencil resting diagonally across it",
    "file": "a blank document sheet with a folded top corner and a few faint lines, no writing",
    "wordpad": "a colorful rich-text document sheet with a folded corner, lines and a bright pen resting across it",
    "music_file": "a document sheet with a large musical note emblem on the front and a folded corner",
    "sys_file": "a document sheet with a large cogwheel emblem on the front and a folded corner",
    "dmg": "a shiny compact disc half-sliding out of a small sealed package box with a bright downward arrow emblem",
    "app_bundle": "a neat bundle of rounded glossy app pieces tied together like a small cube-shaped package, with a ribbon and a cogwheel badge",
    "drive": "a hard disk drive with a circular platter and actuator arm visible through a window on top",
    "drive_dmg": "a hard disk drive with a bright downward arrow badge on its front and a small compact disc leaning beside it",
    "search": "a magnifying glass with a polished metal rim and a blue glass lens, tilted diagonally over a small document",
    "cp_hardware": "a square microchip processor with pins around its edges, paired with a small wrench",
    "cp_sound": "a glossy speaker cone with blue sound waves and a musical note floating beside it",
    "package": "a sealed software box with a shiny compact disc leaning against the front",
    "question": "a glossy circular help badge with a question mark in the middle",
    "shield_good": "a polished security shield with a check mark in the center",
    "shield_warn": "a polished security shield with a warning triangle and exclamation mark in the center",
    "shield_bad": "a polished security shield with a bold X mark in the center",
    "wrld_atari": "a retro joystick with a square base, a top button and a tall stick topped with a ball",
    "format": "a sleek external hard drive with a big diagonal eraser and white sparkles on the front",
    "stop": "a bright red octagonal stop sign on a short post, with a lighter inner rim and beveled edges",
}


def prompt_for(style, name):
    subject, mac_extra, xp_extra = ICON_ART[name]
    if style == "mac":
        frame_rule = "" if name.startswith("user_") else "no border frame, no rounded-square app tile, "
        return MAC_TEMPLATE.format(subject=subject, extra=mac_extra, frame_rule=frame_rule)
    if style == "xp":
        return XP_TEMPLATE.format(subject=XP_SUBJECT_OVERRIDES.get(name, subject), extra=xp_extra)
    raise ValueError("style must be mac or xp")


def build():
    icons = [n for n, _ in gen_assets.ICONS]
    missing = [n for n in icons if n not in ICON_ART]
    if missing:
        raise SystemExit("manifest missing icons: " + ", ".join(missing))
    data = {"mac": {}, "xp": {}}
    for style in ("mac", "xp"):
        for name in icons:
            if name in REMOVED_ICONS:
                continue
            data[style][name] = {
                "prompt": prompt_for(style, name),
                "path": "build64/gen-icons/%s/%s.png" % (style, name),
            }
    out_path = os.path.join(ROOT, "build64", "icon-prompts.json")
    os.makedirs(os.path.dirname(out_path), exist_ok=True)
    with open(out_path, "w", encoding="utf-8") as f:
        json.dump(data, f, indent=1)
    print("wrote", out_path, "(%d mac, %d xp prompts)" % (len(data["mac"]), len(data["xp"])))


if __name__ == "__main__":
    if len(sys.argv) == 3:
        print(prompt_for(sys.argv[1], sys.argv[2]))
    else:
        build()
