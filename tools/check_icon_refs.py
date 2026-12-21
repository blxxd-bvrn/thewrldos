#!/usr/bin/env python3
"""Verify the generated icon atlas and every ICON_* reference under src/.

Checks:
  * src/include/assets.h icon enum is sequential and matches assets/icons.bin header
  * icons.bin contains all three sizes (48/32/16) for every icon, exact file length
  * every ICON_* identifier referenced in src/ exists in the generated enum
  * the Disk Management / safety icons are present at the end in the expected order
  * the 11 new icons are 1024x1024 RGBA PNGs in assets/aero-icons, mapped in
    AERO_FILES, loaded through the aero_icon PNG override path, and their atlas
    payloads match that PNG pipeline
"""
import os, re, struct, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
NEW_ICONS = [
    "ICON_DISK", "ICON_PARTITION", "ICON_VOLUME", "ICON_NEW_VOLUME", "ICON_FORMAT",
    "ICON_CHECK", "ICON_EXTEND", "ICON_SHRINK", "ICON_DELETE",
    "ICON_ADBLOCK_ZERO", "ICON_SHIELD_ZERO",
]
NEW_OVERRIDES = [
    ("disk", "disk.png"), ("partition", "partition.png"), ("volume", "volume.png"),
    ("new_volume", "new-volume.png"), ("format", "format.png"), ("check", "check.png"),
    ("extend", "extend.png"), ("shrink", "shrink.png"), ("delete", "delete.png"),
    ("adblock_zero", "adblock-zero.png"), ("shield_zero", "shield-zero.png"),
]


def parse_header(path):
    text = open(path, "r", encoding="ascii").read()
    blocks = re.findall(r"enum\s*\{(.*?)\};", text, re.S)
    if len(blocks) != 2:
        raise SystemExit(f"FAIL: expected 2 enums in {path}, found {len(blocks)}")
    fonts, icons, counts = {}, {}, {}
    for block, store, prefix, count_name in ((blocks[0], fonts, "FONT_", "FONT_COUNT"),
                                             (blocks[1], icons, "ICON_", "ICON_COUNT")):
        for m in re.finditer(r"([A-Z][A-Z0-9_]*)\s*=\s*(\d+)", block):
            name, val = m.group(1), int(m.group(2))
            if name == count_name:
                counts[count_name] = val
            elif name.startswith(prefix):
                store[name] = val
    return fonts, icons, counts


def parse_bin(path, icon_count):
    data = open(path, "rb").read()
    if len(data) < 8:
        raise SystemExit("FAIL: icons.bin too small")
    count, nsz = struct.unpack_from("<II", data, 0)
    off = 8
    sizes_per_icon = []
    spans = []
    problems = []
    for k in range(count):
        start = off
        sizes = []
        for _ in range(nsz):
            if off + 4 > len(data):
                problems.append(f"icon {k}: truncated size header")
                break
            (s,) = struct.unpack_from("<I", data, off)
            off += 4
            need = s * s * 4
            if off + need > len(data):
                problems.append(f"icon {k}: truncated pixel data for size {s}")
                break
            sizes.append(s)
            off += need
        sizes_per_icon.append(sizes)
        spans.append((start, off))
    if off != len(data):
        problems.append(f"{len(data) - off} trailing byte(s) after atlas")
    if count != icon_count:
        problems.append(f"header count {count} != ICON_COUNT {icon_count}")
    if nsz != 3:
        problems.append(f"header size-count {nsz} != 3")
    expected = [48, 32, 16]
    for k, sizes in enumerate(sizes_per_icon):
        if sizes != expected:
            problems.append(f"icon {k}: sizes {sizes} != {expected}")
    return count, nsz, sizes_per_icon, spans, data, problems


def audit_overrides(icon_enum, spans, atlas_data):
    """Check the 11 Disk Management icons really load through the PNG override path.

    Note: in tools/gen_assets.py, icon_art() returns a flag named `generated` that is
    True when the AERO_FILES PNG override was loaded (and False for procedural art);
    gen_icons() only auto-adds a drop shadow when that flag is False.
    """
    sys.path.insert(0, os.path.join(ROOT, "tools"))
    import gen_assets
    from PIL import Image, ImageFilter

    problems = []
    infos = []
    icons = dict(gen_assets.ICONS)
    for name, filename in NEW_OVERRIDES:
        enum_name = "ICON_" + name.upper()
        mapped = gen_assets.AERO_FILES.get(name)
        if mapped != filename:
            problems.append(f"{name}: AERO_FILES maps {mapped!r}, expected {filename!r}")
            continue
        path = os.path.join(ROOT, "assets", "aero-icons", filename)
        if not os.path.isfile(path):
            problems.append(f"{name}: missing {path}")
            continue
        png = Image.open(path)
        if png.size != (1024, 1024) or png.mode != "RGBA":
            problems.append(f"{name}: PNG is {png.size} {png.mode}, expected (1024, 1024) RGBA")
        art, override_loaded = gen_assets.icon_art(name, icons[name])
        if override_loaded is not True:
            problems.append(f"{name}: PNG override was not loaded (icon_art flag False)")
            continue
        # rebuild the expected atlas payload from the overridden artwork
        expected = bytearray()
        for s in gen_assets.SIZES:
            small = art.resize((s, s), Image.LANCZOS)
            if s == 16:
                small = small.filter(ImageFilter.UnsharpMask(radius=0.6, percent=60, threshold=0))
            expected += struct.pack("<I", s)
            raw = small.tobytes()
            for i in range(0, len(raw), 4):
                r, g, b, a = raw[i], raw[i + 1], raw[i + 2], raw[i + 3]
                expected += struct.pack("<I", (a << 24) | (r << 16) | (g << 8) | b)
        idx = icon_enum.get(enum_name)
        match = idx is not None and atlas_data[spans[idx][0]:spans[idx][1]] == bytes(expected)
        if not match:
            problems.append(f"{name}: atlas payload does not match the PNG override pipeline")
        infos.append((name, filename, override_loaded, match))
    return infos, problems


def audit_refs(enum_names):
    ref_pat = re.compile(r"\bICON_[A-Z0-9_]+\b")
    missing = []
    refs = set()
    src = os.path.join(ROOT, "src")
    for base, dirs, files in os.walk(src):
        dirs[:] = [d for d in dirs if d not in (".git", "build")]
        for fn in sorted(files):
            if not fn.lower().endswith((".c", ".h", ".inc", ".cpp", ".hpp", ".s", ".asm")):
                continue
            path = os.path.join(base, fn)
            try:
                lines = open(path, "r", encoding="utf-8", errors="replace").read().splitlines()
            except OSError:
                continue
            for lineno, line in enumerate(lines, 1):
                for ident in ref_pat.findall(line):
                    refs.add(ident)
                    if ident not in enum_names and ident != "ICON_COUNT":
                        missing.append((os.path.relpath(path, ROOT), lineno, ident))
    return sorted(refs), missing


def main():
    header = os.path.join(ROOT, "src", "include", "assets.h")
    fonts, icons, counts = parse_header(header)
    ok = True

    # enum consistency
    icon_names = sorted(icons, key=icons.get)
    if [icons[n] for n in icon_names] != list(range(len(icon_names))):
        print("FAIL: icon enum values are not sequential from 0"); ok = False
    if counts.get("ICON_COUNT") != len(icon_names):
        print(f"FAIL: ICON_COUNT {counts.get('ICON_COUNT')} != {len(icon_names)} icons"); ok = False
    if counts.get("FONT_COUNT") != len(fonts):
        print(f"FAIL: FONT_COUNT {counts.get('FONT_COUNT')} != {len(fonts)} fonts"); ok = False
    tail = icon_names[-len(NEW_ICONS):]
    if tail != NEW_ICONS:
        print(f"FAIL: trailing icons {tail} != expected {NEW_ICONS}"); ok = False

    count, nsz, sizes_per_icon, spans, atlas_data, problems = parse_bin(
        os.path.join(ROOT, "assets", "icons.bin"), len(icon_names))
    for p in problems:
        print("FAIL:", p); ok = False

    infos, override_problems = audit_overrides(icons, spans, atlas_data)
    for p in override_problems:
        print("FAIL:", p); ok = False

    refs, missing = audit_refs(set(icon_names))
    if missing:
        print(f"FAIL: {len(missing)} missing icon reference(s):")
        for rel, line, ident in missing:
            print(f"  {rel}:{line}: {ident}")
        ok = False

    print(f"header: {len(fonts)} fonts (FONT_COUNT={counts.get('FONT_COUNT')}), "
          f"{len(icon_names)} icons (ICON_COUNT={counts.get('ICON_COUNT')})")
    print(f"atlas: header count={count}, sizes per icon={nsz}, total={len(sizes_per_icon)} icons, "
          f"sizes={sizes_per_icon[0] if sizes_per_icon else []}")
    for name in NEW_ICONS:
        print(f"  {name} = {icons.get(name)}")
    for name, filename, loaded, match in infos:
        print(f"  override {name:12s} -> {filename:16s} PNG loaded={loaded} atlas-match={match}")
    print(f"src audit: {len(refs)} distinct ICON_* identifiers referenced, {len(missing)} missing")
    print("PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
