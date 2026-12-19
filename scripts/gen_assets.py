#!/usr/bin/env python3
"""Generate embedded font, icon, and wave-aura atlases for ym360.

Outputs src/ui_assets.h and src/ui_assets.c containing:
- Compressed grayscale PNG atlases decoded once at startup via stb_image (endian-safe on PowerPC).
- Plain C glyph/icon metric tables (endian-safe on PowerPC).
"""

import base64
import io
import math
import os
import sys
from pathlib import Path

import numpy as np
from fontTools.ttLib import TTFont
from fontTools.varLib.instancer import instantiateVariableFont
from PIL import Image, ImageDraw, ImageFilter, ImageFont

ROOT = Path(__file__).resolve().parent.parent
FONT_PATH = Path(sys.argv[1]) if len(sys.argv) > 1 else Path("/tmp/fonts/Onest.ttf")
OUT_H = ROOT / "src" / "ui_assets.h"
OUT_C = ROOT / "src" / "ui_assets.c"


def extract_gpos_kerns(font_tt, allowed_cps):
    """Extract (left_cp, right_cp) -> XAdvance kerning in font design units from GPOS PairPos."""
    cm = font_tt.getBestCmap()
    g2cp = {}
    for cp in allowed_cps:
        if cp in cm:
            g2cp.setdefault(cm[cp], []).append(cp)
    kerns = {}
    if "GPOS" not in font_tt:
        return kerns
    for lk in font_tt["GPOS"].table.LookupList.Lookup:
        if lk.LookupType != 2:
            continue
        for st in lk.SubTable:
            if st.Format == 1:
                for g1, ps in zip(st.Coverage.glyphs, st.PairSet):
                    if g1 not in g2cp:
                        continue
                    for pvr in ps.PairValueRecord:
                        g2 = pvr.SecondGlyph
                        if g2 not in g2cp:
                            continue
                        val = pvr.Value1.XAdvance if pvr.Value1 and pvr.Value1.XAdvance else 0
                        if val:
                            for c1 in g2cp[g1]:
                                for c2 in g2cp[g2]:
                                    kerns.setdefault((c1, c2), int(round(val)))
            elif st.Format == 2:
                cov = set(st.Coverage.glyphs)
                c1_map = {}
                for g in cov:
                    if g in g2cp:
                        cls = st.ClassDef1.classDefs.get(g, 0)
                        c1_map.setdefault(cls, []).append(g)
                c2_map = {}
                for g in g2cp:
                    cls = st.ClassDef2.classDefs.get(g, 0)
                    c2_map.setdefault(cls, []).append(g)
                for cls1, gs1 in c1_map.items():
                    row = st.Class1Record[cls1].Class2Record
                    for cls2, gs2 in c2_map.items():
                        v = row[cls2].Value1
                        val = v.XAdvance if v and v.XAdvance else 0
                        if val:
                            for g1 in gs1:
                                for g2 in gs2:
                                    for c1 in g2cp[g1]:
                                        for c2 in g2cp[g2]:
                                            kerns.setdefault((c1, c2), int(round(val)))
    return kerns


def build_font_atlas():
    tt = TTFont(str(FONT_PATH))
    upem = int(tt["head"].unitsPerEm)
    cmap = set(tt.getBestCmap().keys())

    ascii_cps = list(range(0x20, 0x7F))
    latin1_cps = [c for c in range(0xA0, 0x100) if c in cmap]
    cyr_cps = [c for c in list(range(0x0400, 0x0460)) + [0x0490, 0x0491] if c in cmap]
    punct_cps = [
        c
        for c in (
            0x2013, 0x2014, 0x2018, 0x2019, 0x201C, 0x201D, 0x201E,
            0x2022, 0x2026, 0x20AC, 0x20BD, 0x2116, 0x2122,
            0x2190, 0x2191, 0x2192, 0x2193,
        )
        if c in cmap
    ]
    full_cps = sorted(set(ascii_cps + latin1_cps + cyr_cps + punct_cps))
    core_cps = sorted(set(ascii_cps + cyr_cps + punct_cps + [0x00A0, 0x00AB, 0x00B0, 0x00B7, 0x00BB, 0x00D7]))
    code_cps = sorted(set([ord(" "), ord("-")] + list(range(ord("0"), ord("9") + 1))
                          + list(range(ord("A"), ord("Z") + 1)) + list(range(ord("a"), ord("z") + 1))))

    styles = [
        ("UI_FONT_XS",   12, 500, full_cps, 2),
        ("UI_FONT_SM",   14, 400, full_cps, 2),
        ("UI_FONT_SM_B", 14, 600, full_cps, 2),
        ("UI_FONT_MD",   16, 600, full_cps, 2),
        ("UI_FONT_LG",   21, 700, core_cps, 2),
        ("UI_FONT_XL",   36, 800, core_cps, 2),
        ("UI_FONT_CODE", 46, 800, code_cps, 2),
    ]

    # Instantiate once per unique weight for exact unhinted hmtx advances and weight-dependent GPOS kerning.
    inst_by_w = {}
    kern_span_by_w = {}
    all_kerns = []
    for _, _, weight, _, _ in styles:
        if weight not in inst_by_w:
            inst = instantiateVariableFont(tt, {"wght": weight}, inplace=False)
            inst_by_w[weight] = inst
            kmap = extract_gpos_kerns(inst, full_cps)
            pairs = sorted(((c1 << 16) | c2, dx) for (c1, c2), dx in kmap.items() if abs(dx) >= 5)
            k_first = len(all_kerns)
            all_kerns.extend(pairs)
            kern_span_by_w[weight] = (k_first, len(pairs))
            print(f"  wght={weight}: {len(pairs)} GPOS kern pairs")

    atlas_w, atlas_h = 2048, 1024
    atlas = Image.new("L", (atlas_w, atlas_h), 0)
    pad = 2
    cursor_x, cursor_y, row_h = pad, pad, 0

    all_glyphs = []
    style_meta = []

    for name, size, weight, cps, ovx in styles:
        inst = inst_by_w[weight]
        inst_cmap = inst.getBestCmap()
        hmtx = inst["hmtx"]

        font1 = ImageFont.truetype(str(FONT_PATH), size)
        font1.set_variation_by_axes([weight])
        ascent, descent = font1.getmetrics()
        line_h = ascent + descent

        font_hi = ImageFont.truetype(str(FONT_PATH), size * ovx)
        font_hi.set_variation_by_axes([weight])

        first_idx = len(all_glyphs)
        k_first, k_count = kern_span_by_w[weight]

        for cp in cps:
            ch = chr(cp)
            gname = inst_cmap.get(cp)
            if gname is not None:
                adv_f = hmtx[gname][0] * float(size) / float(upem)
            else:
                adv_f = font_hi.getlength(ch) / float(ovx)
            adv_q6 = max(0, min(65535, int(round(adv_f * 64.0))))

            bbox = font_hi.getbbox(ch, anchor="ls")
            if bbox is None or ch in (" ", "\u00A0"):
                all_glyphs.append((cp, 0, 0, 0, 0, 0, 0, adv_q6))
                continue
            bx0, by0, bx1, by1 = bbox
            if bx1 <= bx0 or by1 <= by0:
                all_glyphs.append((cp, 0, 0, 0, 0, 0, 0, adv_q6))
                continue

            # Align oversampled bounds to ovx so screen-space ox/oy are exact integers, with a 1px (ovx-texel)
            # clean transparent border around every glyph to prevent bilinear atlas bleed.
            m = 2 * ovx
            bx0e = (bx0 // ovx) * ovx - m
            by0e = (by0 // ovx) * ovx - m
            bx1e = ((bx1 + ovx - 1) // ovx) * ovx + m
            by1e = ((by1 + ovx - 1) // ovx) * ovx + m
            cw = bx1e - bx0e
            ch_hi = by1e - by0e

            tmp = Image.new("L", (cw, ch_hi), 0)
            draw = ImageDraw.Draw(tmp)
            draw.text((-bx0e, -by0e), ch, font=font_hi, fill=255, anchor="ls")
            if ovx > 1:
                # Keep full 2x horizontal resolution for subpixel bilinear positioning; box-downsample Y to 1x
                # so horizontal stems remain crisp without Lanczos ringing.
                tmp = tmp.resize((cw, ch_hi // ovx), Image.Resampling.BOX)
            ch_h = tmp.height

            if cursor_x + cw + pad > atlas_w:
                cursor_x = pad
                cursor_y += row_h + pad
                row_h = 0
            if cursor_y + ch_h + pad > atlas_h:
                raise RuntimeError(f"Font atlas overflow on {name} U+{cp:04X} (y={cursor_y})")

            atlas.paste(tmp, (cursor_x, cursor_y))
            ox = bx0e // ovx
            oy = ascent + (by0e // ovx)
            assert -128 <= ox <= 127 and -128 <= oy <= 127, (name, cp, ox, oy)
            assert cw <= 255 and ch_h <= 255, (name, cp, cw, ch_h)
            all_glyphs.append((cp, cursor_x, cursor_y, cw, ch_h, ox, oy, adv_q6))
            cursor_x += cw + pad
            row_h = max(row_h, ch_h)

        count = len(all_glyphs) - first_idx
        style_meta.append((name, first_idx, count, ascent, descent, line_h, size, ovx, k_first, k_count))

    used_h = cursor_y + row_h + pad
    final_h = 512 if used_h <= 512 else 1024
    if final_h != atlas_h:
        atlas = atlas.crop((0, 0, atlas_w, final_h))
    print(f"Font atlas: {atlas_w}x{final_h} (used_h={used_h}), glyphs={len(all_glyphs)}, kerns={len(all_kerns)}")
    return atlas, style_meta, all_glyphs, all_kerns, upem


# Official Yandex Music 12-ray starburst emblem alpha mask (192x192 PNG, extracted from official logo).
_YM_STARBURST_PNG_B64 = (
    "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"
)
_YM_STARBURST_SRC = None


def draw_starburst(size=512, pad_frac=0.94):
    """Return the official Yandex Music starburst alpha mask centered in a size x size L image."""
    global _YM_STARBURST_SRC
    if _YM_STARBURST_SRC is None:
        _YM_STARBURST_SRC = Image.open(io.BytesIO(base64.b64decode(_YM_STARBURST_PNG_B64))).convert("L")
    inner = max(1, int(round(size * pad_frac)))
    off = (size - inner) // 2
    out = Image.new("L", (size, size), 0)
    out.paste(_YM_STARBURST_SRC.resize((inner, inner), Image.Resampling.LANCZOS), (off, off))
    return out

def cap_line(d, p0, p1, width, fill=255):
    d.line([p0, p1], fill=fill, width=width)
    r = width / 2.0
    for x, y in (p0, p1):
        d.ellipse([x - r, y - r, x + r, y + r], fill=fill)


def cap_poly(d, pts, width, fill=255):
    for a, b in zip(pts[:-1], pts[1:]):
        cap_line(d, a, b, width, fill=fill)


def draw_arc_thick(d, cx, cy, rad, a0_deg, a1_deg, width, fill=255, steps=96):
    pts = []
    for i in range(steps + 1):
        a = math.radians(a0_deg + (a1_deg - a0_deg) * i / steps)
        pts.append((cx + math.cos(a) * rad, cy + math.sin(a) * rad))
    cap_poly(d, pts, width, fill=fill)


def draw_heart(size=256, filled=True, stroke=20):
    img = Image.new("L", (size, size), 0)
    d = ImageDraw.Draw(img)
    def cubic(p0, p1, p2, p3, n=48):
        out = []
        for i in range(n + 1):
            t = i / n
            mt = 1.0 - t
            x = mt**3 * p0[0] + 3 * mt**2 * t * p1[0] + 3 * mt * t**2 * p2[0] + t**3 * p3[0]
            y = mt**3 * p0[1] + 3 * mt**2 * t * p1[1] + 3 * mt * t**2 * p2[1] + t**3 * p3[1]
            out.append((x * size, y * size))
        return out
    # Smooth symmetric Lucide-style heart (no pinched bottom cusp)
    pts = []
    pts += cubic((0.50, 0.30), (0.44, 0.17), (0.20, 0.16), (0.17, 0.36))
    pts += cubic((0.17, 0.36), (0.14, 0.56), (0.34, 0.70), (0.50, 0.83))
    pts += cubic((0.50, 0.83), (0.66, 0.70), (0.86, 0.56), (0.83, 0.36))
    pts += cubic((0.83, 0.36), (0.80, 0.16), (0.56, 0.17), (0.50, 0.30))
    if filled:
        d.polygon(pts, fill=255)
        cap_poly(d, pts, max(6, stroke // 3), fill=255)
    else:
        cap_poly(d, pts, stroke, fill=255)
    return img


def make_icon(name, S=256):
    """Render a crisp white-on-black icon at 4x resolution S=256 (downsampled to 64)."""
    img = Image.new("L", (S, S), 0)
    d = ImageDraw.Draw(img)
    c = S * 0.5
    sw = 18  # 4.5px at 64x64 -> crisp ~1.7px at 24x24

    if name == "home":
        roof = [(52, 118), (128, 52), (204, 118)]
        body = [(74, 102), (74, 198), (182, 198), (182, 102)]
        cap_poly(d, roof, sw)
        cap_poly(d, body, sw)
        cap_poly(d, [(110, 198), (110, 148), (146, 148), (146, 198)], sw)
    elif name == "home_fill":
        d.polygon([(50, 118), (128, 48), (206, 118), (188, 118), (188, 202), (68, 202), (68, 118)], fill=255)
        cap_poly(d, [(50, 118), (128, 48), (206, 118)], 14, fill=255)
        d.rounded_rectangle([108, 144, 148, 204], radius=10, fill=0)
    elif name == "search":
        draw_arc_thick(d, 112, 112, 54, 0, 360, sw)
        cap_line(d, (152, 152), (198, 198), sw + 2)
    elif name == "search_fill":
        draw_arc_thick(d, 112, 112, 54, 0, 360, sw + 6)
        cap_line(d, (152, 152), (198, 198), sw + 8)
    elif name == "wave":
        return draw_starburst(S, pad_frac=0.90)
    elif name == "chart":
        # Three crisp rounded rising bars
        d.rounded_rectangle([54, 134, 88, 202], radius=12, fill=255)
        d.rounded_rectangle([111, 56, 145, 202], radius=12, fill=255)
        d.rounded_rectangle([168, 98, 202, 202], radius=12, fill=255)
    elif name == "play":
        pts = [(78, 56), (198, 128), (78, 200)]
        d.polygon(pts, fill=255)
        cap_poly(d, pts + [pts[0]], 20, fill=255)
    elif name == "pause":
        d.rounded_rectangle([72, 56, 108, 200], radius=14, fill=255)
        d.rounded_rectangle([148, 56, 184, 200], radius=14, fill=255)
    elif name == "prev":
        d.rounded_rectangle([56, 62, 80, 194], radius=10, fill=255)
        pts = [(192, 62), (96, 128), (192, 194)]
        d.polygon(pts, fill=255)
        cap_poly(d, pts + [pts[0]], 16, fill=255)
    elif name == "next":
        d.rounded_rectangle([176, 62, 200, 194], radius=10, fill=255)
        pts = [(64, 62), (160, 128), (64, 194)]
        d.polygon(pts, fill=255)
        cap_poly(d, pts + [pts[0]], 16, fill=255)
    elif name in ("repeat", "repeat1"):
        r = 30
        # Top path going right
        cap_line(d, (76, 86), (186, 86), sw)
        draw_arc_thick(d, 76, 86 + r, r, 180, 270, sw)
        cap_line(d, (76 - r, 116), (76 - r, 128), sw)
        # Top-right arrow
        cap_poly(d, [(162, 60), (194, 86), (162, 112)], sw)
        # Bottom path going left
        cap_line(d, (180, 170), (70, 170), sw)
        draw_arc_thick(d, 180, 170 - r, r, 0, 90, sw)
        cap_line(d, (180 + r, 140), (180 + r, 128), sw)
        # Bottom-left arrow
        cap_poly(d, [(94, 144), (62, 170), (94, 196)], sw)
        if name == "repeat1":
            cap_poly(d, [(116, 116), (130, 108), (130, 148)], 15)
    elif name == "heart":
        return draw_heart(S, filled=False, stroke=sw + 2)
    elif name == "heart_fill":
        return draw_heart(S, filled=True, stroke=sw)
    elif name == "chevron_r":
        cap_poly(d, [(98, 66), (162, 128), (98, 190)], sw + 2)
    elif name == "chevron_l":
        cap_poly(d, [(158, 66), (94, 128), (158, 190)], sw + 2)
    elif name == "refresh":
        draw_arc_thick(d, c, c, 64, 42, 336, sw + 2)
        cap_poly(d, [(164, 72), (192, 106), (150, 112)], sw + 2)
    elif name == "note":
        # Beamed eighth note
        d.ellipse([60, 152, 116, 198], fill=255)
        d.ellipse([142, 134, 198, 180], fill=255)
        cap_line(d, (106, 172), (106, 72), 16)
        cap_line(d, (188, 154), (188, 56), 16)
        d.polygon([(98, 66), (196, 48), (196, 78), (98, 96)], fill=255)
    elif name == "clock":
        draw_arc_thick(d, c, c, 70, 0, 360, sw + 2)
        cap_poly(d, [(128, 86), (128, 130), (160, 148)], sw + 2)
    elif name == "spark":
        pts = [(128, 36), (150, 106), (220, 128), (150, 150), (128, 220), (106, 150), (36, 128), (106, 106)]
        d.polygon(pts, fill=255)
    elif name == "music_nav":
        # Clean rounded double note matching Yandex Music "Главная"
        d.ellipse([54, 154, 108, 198], fill=255)
        d.ellipse([144, 136, 198, 180], fill=255)
        cap_line(d, (98, 174), (98, 78), 18)
        cap_line(d, (188, 156), (188, 60), 18)
        d.polygon([(90, 70), (196, 52), (196, 86), (90, 104)], fill=255)
    else:
        raise ValueError(name)
    return img


def build_icon_atlas():
    # 512x256: left 128x128 is STARBURST, remaining slots are 64x64 icons (with 2px inset padding)
    atlas = Image.new("L", (512, 256), 0)
    rects = []

    sb = draw_starburst(120, pad_frac=0.94)
    atlas.paste(sb, (4, 4))
    rects.append(("UI_ICON_STARBURST", 4, 4, 120, 120))

    names = [
        "home", "home_fill", "search", "search_fill",
        "wave", "chart", "play", "pause",
        "prev", "next", "repeat", "repeat1",
        "heart", "heart_fill", "chevron_r", "chevron_l",
        "refresh", "note", "clock", "spark",
        "music_nav",
    ]
    slots = []
    for row in range(4):
        for col in range(8):
            if row < 2 and col < 2:
                continue  # occupied by 128x128 starburst
            slots.append((col * 64, row * 64))

    for nm, (sx, sy) in zip(names, slots):
        im = make_icon(nm, 256).resize((60, 60), Image.Resampling.LANCZOS)
        atlas.paste(im, (sx + 2, sy + 2))
        rects.append((f"UI_ICON_{nm.upper()}", sx + 2, sy + 2, 60, 60))

    # Dedicated 1:1 40x40 Lanczos-prefiltered official starburst for the sidebar corner (zero minification aliasing).
    sb40 = draw_starburst(40, pad_frac=0.94)
    sx40, sy40 = slots[len(names)]
    atlas.paste(sb40, (sx40 + 4, sy40 + 4))
    rects.append(("UI_ICON_STARBURST_40", sx40 + 4, sy40 + 4, 40, 40))

    # Also build UI_ICON_STARBURST at 120x120 directly from _YM_STARBURST_SRC (single crisp LANCZOS pass).

    print(f"Icon atlas: 512x256, icons={len(rects)}")
    return atlas, rects


def make_wave_quad(size, seed, n_rays, base_r, amp_r, sharp, blur_sigma, ecc_x=1.0, ecc_y=1.0):
    """Synthesize a soft, spiky, luminous Yandex-Music-style glowing starburst mask in [0, 255]."""
    rng = np.random.default_rng(seed)
    yy, xx = np.mgrid[0:size, 0:size].astype(np.float32)
    nx = (xx - size * 0.5) / (size * 0.5) * ecc_x
    ny = (yy - size * 0.5) / (size * 0.5) * ecc_y
    r = np.sqrt(nx * nx + ny * ny)
    ang = np.arctan2(ny, nx)

    # Irregular pointed flame-like rays matching the painted Yandex Music "Моя волна" burst
    angles = np.linspace(0, 2 * math.pi, n_rays, endpoint=False) + rng.uniform(-0.28, 0.28, n_rays)
    lengths = rng.uniform(0.55, 1.08, n_rays) * amp_r
    widths = rng.uniform(0.11, 0.24, n_rays)

    boundary = np.full_like(r, base_r)
    for a0, l0, w0 in zip(angles, lengths, widths):
        da = np.arctan2(np.sin(ang - a0), np.cos(ang - a0))
        lobe = np.exp(-0.5 * (np.abs(da) / w0) ** sharp)
        boundary += l0 * lobe

    # Gradient-tapered star silhouette (bright core, softly fading out along the spiky tips)
    core = np.clip((boundary - r) / (boundary + 0.08), 0.0, 1.0)
    field = np.power(core, 0.72)
    img = Image.fromarray((field * 255.0).astype(np.uint8), mode="L")
    img = img.filter(ImageFilter.GaussianBlur(radius=blur_sigma))
    arr = np.asarray(img, dtype=np.float32) / 255.0

    # Strict smooth window fading to exact 0 before the tile border (prevents atlas bleed/seam)
    r_raw = np.sqrt(((xx - size * 0.5) / (size * 0.5)) ** 2 + ((yy - size * 0.5) / (size * 0.5)) ** 2)
    win = np.clip((0.94 - r_raw) / 0.22, 0.0, 1.0)
    win = win * win * (3.0 - 2.0 * win)
    arr = np.clip(arr * win * 1.18, 0.0, 1.0)
    return Image.fromarray((arr * 255.0).astype(np.uint8), mode="L")


def build_wave_atlas():
    # 512x512 with four 256x256 quads:
    # 0: outer magenta-pink sweeping spiky flares
    # 1: mid coral-orange sharp dynamic flares
    # 2: inner bright yellow radiant asymmetric star core
    # 3: smooth pure Gaussian ambient glow disc
    atlas = Image.new("L", (512, 512), 0)
    q0 = make_wave_quad(256, seed=19, n_rays=8, base_r=0.30, amp_r=0.58, sharp=1.18, blur_sigma=10.5, ecc_x=0.92, ecc_y=1.08)
    q1 = make_wave_quad(256, seed=42, n_rays=7, base_r=0.28, amp_r=0.52, sharp=1.22, blur_sigma=8.5,  ecc_x=1.06, ecc_y=0.95)
    q2 = make_wave_quad(256, seed=73, n_rays=6, base_r=0.24, amp_r=0.40, sharp=1.30, blur_sigma=7.0,  ecc_x=1.00, ecc_y=1.00)

    yy, xx = np.mgrid[0:256, 0:256].astype(np.float32)
    rr = np.sqrt(((xx - 128.0) / 128.0) ** 2 + ((yy - 128.0) / 128.0) ** 2)
    g = np.exp(-3.8 * rr * rr)
    win = np.clip((0.94 - rr) / 0.22, 0.0, 1.0)
    win = win * win * (3.0 - 2.0 * win)
    q3 = Image.fromarray((np.clip(g * win, 0.0, 1.0) * 255.0).astype(np.uint8), mode="L")

    atlas.paste(q0, (0, 0))
    atlas.paste(q1, (256, 0))
    atlas.paste(q2, (0, 256))
    atlas.paste(q3, (256, 256))
    print("Wave atlas: 512x512")
    return atlas


def png_bytes(img):
    buf = io.BytesIO()
    img.save(buf, format="PNG", optimize=True, compress_level=9)
    return buf.getvalue()


def format_bytes(data, per_line=18):
    lines = []
    for i in range(0, len(data), per_line):
        chunk = data[i : i + per_line]
        lines.append("\t" + ",".join(f"0x{b:02X}" for b in chunk) + ",")
    return "\n".join(lines)


def main():
    font_img, style_meta, glyphs, kerns, upem = build_font_atlas()
    icon_img, icon_rects = build_icon_atlas()
    wave_img = build_wave_atlas()

    # Save debug previews outside repo
    font_img.save("/tmp/atlas_font.png")
    icon_img.save("/tmp/atlas_icon.png")
    wave_img.save("/tmp/atlas_wave.png")

    font_png = png_bytes(font_img)
    icon_png = png_bytes(icon_img)
    wave_png = png_bytes(wave_img)
    print(f"PNG sizes: font={len(font_png)} B, icon={len(icon_png)} B, wave={len(wave_png)} B, total={len(font_png)+len(icon_png)+len(wave_png)} B")

    h_lines = [
        "// Generated by scripts/gen_assets.py from Onest (SIL OFL 1.1) and vector icons. Do not edit by hand.",
        "#ifndef YM_UI_ASSETS_H",
        "#define YM_UI_ASSETS_H",
        "",
        "#include <stddef.h>",
        "#include <stdint.h>",
        "",
        "typedef enum {",
    ]
    for name, *_ in style_meta:
        h_lines.append(f"\t{name},")
    h_lines += [
        "\tUI_FONT_COUNT,",
        "} UiFontId;",
        "",
        "typedef enum {",
    ]
    for name, *_ in icon_rects:
        h_lines.append(f"\t{name},")
    h_lines += [
        "\tUI_ICON_COUNT,",
        "} UiIconId;",
        "",
        "typedef struct {",
        "\tuint16_t cp;",
        "\tuint16_t x, y;",
        "\tuint16_t adv_q6;",
        "\tuint8_t w, h;",
        "\tint8_t ox, oy;",
        "} UiGlyph;",
        "",
        "typedef struct {",
        "\tuint32_t pair;",
        "\tint16_t dx_u;",
        "} UiKernPair;",
        "",
        "typedef struct {",
        "\tuint16_t first;",
        "\tuint16_t count;",
        "\tuint16_t ascent;",
        "\tuint16_t descent;",
        "\tuint16_t line_height;",
        "\tuint16_t px_size;",
        "\tuint16_t kern_first;",
        "\tuint16_t kern_count;",
        "\tuint8_t oversample_x;",
        "} UiFontStyle;",
        "",
        "typedef struct {",
        "\tuint16_t x, y, w, h;",
        "} UiAtlasRect;",
        "",
        f"enum {{ UI_FONT_ATLAS_W = {font_img.width}, UI_FONT_ATLAS_H = {font_img.height} }};",
        f"enum {{ UI_ICON_ATLAS_W = {icon_img.width}, UI_ICON_ATLAS_H = {icon_img.height} }};",
        "enum { UI_WAVE_ATLAS_W = 512, UI_WAVE_ATLAS_H = 512 };",
        "",
        "extern const unsigned char ui_font_atlas_png[];",
        "extern const size_t ui_font_atlas_png_size;",
        "extern const unsigned char ui_icon_atlas_png[];",
        "extern const size_t ui_icon_atlas_png_size;",
        "extern const unsigned char ui_wave_atlas_png[];",
        "extern const size_t ui_wave_atlas_png_size;",
        "",
        "extern const UiFontStyle ui_font_styles[UI_FONT_COUNT];",
        f"enum {{ UI_FONT_UPEM = {upem} }};",
        f"extern const UiGlyph ui_font_glyphs[{len(glyphs)}];",
        f"extern const UiKernPair ui_font_kerns[{len(kerns)}];",
        "extern const UiAtlasRect ui_icon_rects[UI_ICON_COUNT];",
        "",
        "#endif",
        "",
    ]
    OUT_H.write_text("\n".join(h_lines), encoding="utf-8")

    c_lines = [
        "// Generated by scripts/gen_assets.py from Onest (SIL OFL 1.1) and vector icons. Do not edit by hand.",
        '#include "ui_assets.h"',
        "",
        "const UiFontStyle ui_font_styles[UI_FONT_COUNT] = {",
    ]
    for name, first, count, asc, desc, lh, sz, ovx, kf, kc in style_meta:
        c_lines.append(f"\t/* {name} */ {{ {first}u, {count}u, {asc}u, {desc}u, {lh}u, {sz}u, {kf}u, {kc}u, {ovx}u }},")
    c_lines += ["};", "", f"const UiGlyph ui_font_glyphs[{len(glyphs)}] = {{"]
    for cp, x, y, w, h, ox, oy, adv_q6 in glyphs:
        c_lines.append(f"\t{{ {cp}u, {x}u, {y}u, {adv_q6}u, {w}u, {h}u, {ox}, {oy} }},")
    c_lines += ["};", "", f"const UiKernPair ui_font_kerns[{len(kerns)}] = {{"]
    for i in range(0, len(kerns), 8):
        chunk = kerns[i : i + 8]
        c_lines.append("\t" + " ".join(f"{{0x{pair:08X}u,{dx}}}," for pair, dx in chunk))
    c_lines += ["};", "", "const UiAtlasRect ui_icon_rects[UI_ICON_COUNT] = {"]
    for name, x, y, w, h in icon_rects:
        c_lines.append(f"\t/* {name} */ {{ {x}u, {y}u, {w}u, {h}u }},")
    c_lines += [
        "};",
        "",
        f"const size_t ui_font_atlas_png_size = {len(font_png)}u;",
        "const unsigned char ui_font_atlas_png[] = {",
        format_bytes(font_png),
        "};",
        "",
        f"const size_t ui_icon_atlas_png_size = {len(icon_png)}u;",
        "const unsigned char ui_icon_atlas_png[] = {",
        format_bytes(icon_png),
        "};",
        "",
        f"const size_t ui_wave_atlas_png_size = {len(wave_png)}u;",
        "const unsigned char ui_wave_atlas_png[] = {",
        format_bytes(wave_png),
        "};",
        "",
    ]
    OUT_C.write_text("\n".join(c_lines), encoding="utf-8")
    print(f"Wrote {OUT_H} and {OUT_C}")


if __name__ == "__main__":
    main()
