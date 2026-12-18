"""Generate the Chudware brand assets (logo tile, wordmark, window icon, doc icons) with Pillow.

Run with the runtime venv python:
    python assets/make_logo.py
Outputs PNGs into the same assets folder. Everything is drawn supersampled and
downsampled for clean anti-aliased edges.

The brand mark is a 3D projection of a tesseract (4-cube) — a still of the SAME figure that
spins live in the app's copilot header.
"""
from __future__ import annotations

import math
from pathlib import Path

import numpy as np
from PIL import Image, ImageChops, ImageDraw, ImageFilter, ImageFont

HERE = Path(__file__).resolve().parent
FONT_BOLD = HERE / "fonts" / "Rubik-Bold.ttf"
SS = 4  # supersample factor

# palette
TILE_TOP = (30, 34, 44)
TILE_BOT = (14, 16, 22)
GLOW = (10, 34, 32)
TEAL_HI = (66, 236, 206)
TEAL = (48, 216, 190)
TEAL_MID = (34, 190, 170)
TEAL_DK = (16, 128, 115)
ACCENT = (45, 212, 191)
WHITE = (236, 241, 245)
# "-CAD" text color for the light-theme wordmark (near-black slate, matches palette.text).
SLATE = (30, 35, 50)


def _lerp(a, b, t):
    return tuple(int(a[i] + (b[i] - a[i]) * t) for i in range(3))


def _lerp2(a, b, t):
    return (a[0] + (b[0] - a[0]) * t, a[1] + (b[1] - a[1]) * t)


def _vgrad(size, top, bot):
    w, h = size
    img = Image.new("RGB", size)
    px = img.load()
    for y in range(h):
        c = _lerp(top, bot, y / max(1, h - 1))
        for x in range(w):
            px[x, y] = c
    return img


def _face_grad(img, poly, c1, c2):
    """Composite a polygon filled with a vertical c1->c2 gradient onto img."""
    grad = _vgrad(img.size, c1, c2).convert("RGBA")
    mask = Image.new("L", img.size, 0)
    ImageDraw.Draw(mask).polygon(poly, fill=255)
    layer = Image.new("RGBA", img.size, (0, 0, 0, 0))
    layer.paste(grad, (0, 0), mask)
    img.alpha_composite(layer)


# ---- brand mark: a tesseract (4-cube) projected 4D -> 3D -> 2D -------------------------------
# The pose mirrors host/src/ui/tesseract.cpp, TesseractAnim::EightCell frozen at theta = 0: the
# icon in a user's taskbar is a still of the mark that turns inside the product. The camera and
# the 4D eye multiplier below MUST match kCamYaw / kCamPitch / the Pass A factor in tesseract.cpp
# or the icon stops being the same object as the logo. The fit constants are DERIVED here the
# same way the C++ derives them rather than pasted in as magic numbers.

_CAM_YAW, _CAM_PITCH = 0.35, 0.22
_D4_FACTOR = 1.63

# 16 vertices (+-1, +-1, +-1, +-1); 32 edges = the pairs differing in exactly one coordinate.
_VERTS = [(1.0 if i & 1 else -1.0, 1.0 if i & 2 else -1.0,
           1.0 if i & 4 else -1.0, 1.0 if i & 8 else -1.0) for i in range(16)]
_EDGES = [(i, i ^ b) for i in range(16) for b in (1, 2, 4, 8) if i ^ b > i]


# Simple rotation in the zw plane: the fourth axis folds through the viewing direction, so the
# inner cell swells toward the camera, swallows the outer one and the figure turns itself inside
# out. Mirrors the EightCell row of animDef() in tesseract.cpp (rotatePlane(p, 2, 3, theta)).
def _rotate4(p, theta):
    c, s = math.cos(theta), math.sin(theta)
    return (p[0], p[1], p[2] * c - p[3] * s, p[2] * s + p[3] * c)


def _camera(p):
    """Fixed 3/4 view: yaw about +y, then pitch about +x. +z points INTO the screen."""
    cy, sy = math.cos(_CAM_YAW), math.sin(_CAM_YAW)
    cp, sp = math.cos(_CAM_PITCH), math.sin(_CAM_PITCH)
    x1 = p[0] * cy + p[2] * sy
    z1 = -p[0] * sy + p[2] * cy
    return (x1, p[1] * cp - z1 * sp, p[1] * sp + z1 * cp)


def _fit(samples=96):
    """The two eye distances, the depth normalizer and the scale that makes the widest frame of
    a full turn exactly fill the unit disc. Mirrors fitStyle() in ui/tesseract.cpp."""
    turn = [_rotate4(v, s / samples * 2 * math.pi)
            for s in range(samples) for v in _VERTS]
    d4 = max(abs(p[3]) for p in turn) * _D4_FACTOR
    cams = []
    for p in turn:
        k = d4 / (d4 - p[3])
        cams.append(_camera((p[0] * k, p[1] * k, p[2] * k)))
    d3 = max(math.hypot(math.hypot(c[0], c[1]), c[2]) for c in cams) * 3.0
    depth = max(abs(c[2]) for c in cams)
    flat = max(math.hypot(c[0] * d3 / (d3 + c[2]), c[1] * d3 / (d3 + c[2])) for c in cams)
    return d4, d3, depth, 1.0 / flat


_FIT = _fit()


def draw_mark(img, cx, cy, r, on_light=False, ss=SS):
    """Draw the brand mark onto an RGBA canvas at supersampled coordinates: a tesseract centred
    on (cx, cy) and inscribed in radius r, painted back-to-front so the near cell reads in front.

    `ss` is the caller's supersample factor, so the mark's FINAL radius is r / ss. Below ~11
    final px the 32 edges fuse into a blob, so the small tiers drop the 8 edges along the 4th
    axis (leaving the cube-in-cube silhouette) and paint what remains heavier. make_ico renders
    every .ico entry natively, so 16/24/32 each get the treatment that reads at its size.
    """
    d4, d3, depth, scale = _FIT
    final_r = r / ss
    small = final_r <= 11.0
    near, far = (TEAL_MID, (10, 78, 70)) if on_light else (TEAL_HI, TEAL_DK)
    # The small tiers used to halve d4 to force the two cells apart, back when the shared eye
    # distance was a slack 2.4x and they sat ~1 px apart at 16 px. _D4_FACTOR is 1.63 now, which
    # already separates them; halving on top of that drives the near cell's divide to 0.41 and
    # blows it out of frame as a lopsided blob. The reduced edge set alone carries these sizes.
    fill_r = r * (1.10 if small else 1.0)

    pts, dep = [], []
    for v in _VERTS:
        k = d4 / (d4 - v[3])
        c = _camera((v[0] * k, v[1] * k, v[2] * k))
        k2 = d3 / (d3 + c[2]) * scale
        pts.append((c[0] * k2, c[1] * k2))
        dep.append(c[2])
    # Fit this single frame to the box. The C++ renderer instead reserves room for the widest
    # frame of a full turn (so a spinning mark never breathes); a still has no such constraint
    # and should use all of its box.
    span = max(math.hypot(x, y) for x, y in pts) or 1.0
    pts = [(cx + x / span * fill_r, cy - y / span * fill_r)   # canvas y is down, model is y-up
           for x, y in pts]

    # Bars and joints are painted as short pieces in one far-to-near order, so a near bar covers
    # every joint behind it and colour and width run smoothly along each bar. Joint radius:
    # baseW * (0.95 + 0.55 * n01) with baseW = 0.06, as in tesseract.cpp's dot pass.
    base_lw = fill_r * (0.110 if small else 0.115)
    ramp0, ramp1 = (0.80, 0.35) if small else (0.72, 0.50)
    steps = 1 if small else 24
    pieces = []
    for a, b in _EDGES:
        if small and a ^ b == 8:
            continue
        for k in range(steps):
            t0, t1 = k / steps, (k + 1) / steps
            mid = dep[a] + (dep[b] - dep[a]) * (t0 + t1) / 2
            half = [base_lw / 2 * (ramp0 + ramp1 * (0.5 - (dep[a] + (dep[b] - dep[a]) * t) / (2 * depth)))
                    for t in (t0, t1)]
            pieces.append((mid, _lerp2(pts[a], pts[b], t0), _lerp2(pts[a], pts[b], t1), *half))
    for (x, y), z in zip(pts, dep):
        rad = fill_r * 0.06 * (0.95 + 0.55 * (0.5 - z / (2 * depth)))
        pieces.append((z, (x, y), (x, y), rad, rad))
    d = ImageDraw.Draw(img)
    for z, (x0, y0), (x1, y1), h0, h1 in sorted(pieces, key=lambda piece: -piece[0]):
        colour = _lerp(far, near, 0.1 + 0.9 * (0.5 - z / (2 * depth)))
        length = math.hypot(x1 - x0, y1 - y0)
        if length:
            nx, ny = (y0 - y1) / length, (x1 - x0) / length
            d.polygon([(x0 + nx * h0, y0 + ny * h0), (x1 + nx * h1, y1 + ny * h1),
                       (x1 - nx * h1, y1 - ny * h1), (x0 - nx * h0, y0 - ny * h0)], fill=colour)
        for x, y, h in ((x0, y0, h0), (x1, y1, h1)):
            d.ellipse([x - h, y - h, x + h, y + h], fill=colour)


def _tile_bg(s, radius_frac):
    grad = _vgrad((s, s), TILE_TOP, TILE_BOT)
    g = Image.new("RGB", (s, s), (0, 0, 0))
    r = s * 0.42
    ImageDraw.Draw(g).ellipse([s * 0.5 - r, s * 0.5 - r, s * 0.5 + r, s * 0.5 + r], fill=GLOW)
    grad = ImageChops.add(grad, g.filter(ImageFilter.GaussianBlur(s * 0.12)))
    mask = Image.new("L", (s, s), 0)
    ImageDraw.Draw(mask).rounded_rectangle([0, 0, s - 1, s - 1], radius=int(s * radius_frac), fill=255)
    tile = Image.new("RGBA", (s, s), (0, 0, 0, 0))
    tile.paste(grad, (0, 0), mask)
    return tile


def _ss_for(px):
    """Supersample factor for a native render at `px`. make_ico renders 16/24/32 natively, and
    at the flat SS=4 those tiles were drawn on a 64-128 px canvas — coarse enough that the
    wireframe's sub-pixel strokes quantised into mush. Aim every tier at a >=512 px canvas."""
    return max(SS, -(-512 // px))


def make_tile(px=256, radius_frac=0.235):
    ss = _ss_for(px)
    s = px * ss
    tile = _tile_bg(s, radius_frac)
    # Centred on the canvas: the old isometric cube hung low because its silhouette was taller
    # than wide; the tesseract projection is symmetric about its own centroid.
    # Taskbar and title-bar sizes have no pixels to spare on margin.
    draw_mark(tile, s * 0.5, s * 0.5, s * (0.42 if px <= 48 else 0.335), ss=ss)
    return tile.resize((px, px), Image.LANCZOS)


def make_wordmark(height=200, cad_color=WHITE):
    """Mark + "Chudware" wordmark. The cube carries the accent; the type stays
    quiet (white on dark theme, slate on light)."""
    s = height * SS
    cube_r = s * 0.32
    pad = s * 0.16
    font = ImageFont.truetype(str(FONT_BOLD), int(s * 0.46))
    tmp = ImageDraw.Draw(Image.new("RGBA", (10, 10)))
    word = "Chudware"
    w_word = tmp.textlength(word, font=font)
    cube_w = cube_r * 2
    total_w = int(pad + cube_w + pad * 0.9 + w_word + pad)
    img = Image.new("RGBA", (total_w, s), (0, 0, 0, 0))
    draw_mark(img, pad + cube_r, s * 0.5, cube_r)
    d = ImageDraw.Draw(img)
    tx = pad + cube_w + pad * 0.9
    ty = s * 0.5 - s * 0.30
    d.text((tx, ty), word, font=font, fill=cad_color)
    target_h = height
    target_w = int(total_w * target_h / s)
    return img.resize((target_w, target_h), Image.LANCZOS)


def make_doc_tile(px=256):
    """Document/file-type icon: a light page with a folded corner carrying the
    brand mark. Works on light and dark shell backgrounds (Explorer, Dolphin…)."""
    ss = _ss_for(px)
    s = px * ss
    img = Image.new("RGBA", (s, s), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    # page silhouette with folded top-right corner
    m = s * 0.14                     # side margin
    top, bot = s * 0.04, s * 0.96
    fold = s * 0.22                  # fold size
    x0, x1 = m, s - m
    page = [(x0, top), (x1 - fold, top), (x1, top + fold), (x1, bot), (x0, bot)]
    rad = int(s * 0.035)
    # soft drop shadow so the page reads on white backgrounds too
    sh = Image.new("RGBA", (s, s), (0, 0, 0, 0))
    ImageDraw.Draw(sh).polygon([(x + s * 0.012, y + s * 0.018) for x, y in page], fill=(10, 12, 16, 110))
    img.alpha_composite(sh.filter(ImageFilter.GaussianBlur(s * 0.015)))
    _face_grad(img, page, (245, 248, 251), (222, 228, 235))
    d = ImageDraw.Draw(img)
    d.line(page + [page[0]], fill=(150, 160, 172), width=max(2, int(s * 0.008)), joint="curve")
    # fold flap
    flap = [(x1 - fold, top), (x1 - fold, top + fold), (x1, top + fold)]
    d.polygon(flap, fill=(196, 205, 214))
    d.line(flap + [flap[0]], fill=(150, 160, 172), width=max(2, int(s * 0.008)))
    # faint "sketch lines" above the mark so it reads as a CAD document
    lw = max(2, int(s * 0.010))
    for i, frac in enumerate((0.30, 0.40)):
        d.line([(x0 + s * 0.10, s * frac), (x1 - s * 0.10 - (i * s * 0.12), s * frac)],
               fill=(178, 188, 199), width=lw)
    # brand mark, lower center
    # on_light: a pale teal wireframe would vanish on the white page — darken the ramp.
    draw_mark(img, s * 0.5, s * 0.645, s * 0.205, on_light=True, ss=ss)
    _ = rad  # rounded page corners skipped: fold + shadow already soften the shape
    return img.resize((px, px), Image.LANCZOS)


# The sizes every OS surface asks for. Windows .ico carries them internally; Linux's hicolor
# theme and GLFW want them as separate files.
ICON_SIZES = [256, 128, 64, 48, 32, 24, 16]


def make_ico(path, maker=make_tile):
    """Windows .ico (File Explorer / taskbar / Task Manager). Each size is rendered natively
    rather than downsampled from one bitmap so the small entries (16/24/32) keep crisp edges."""
    imgs = [maker(s) for s in ICON_SIZES]
    imgs[0].save(path, format="ICO", sizes=[(s, s) for s in ICON_SIZES],
                 append_images=imgs[1:])


def make_icon_set(out_dir):
    """Natively-rendered app icon at every size, one PNG per size.

    The wireframe mark is far more sensitive to downsampling than the solid cube it replaced:
    squeezing the 256 master down to 16 px smears the 32 edges into a patch, while rendering
    16 px directly picks the reduced small-size treatment in draw_mark and stays legible.
    Windows already got this for free (make_ico renders per size); this gives the same to the
    consumers that were resampling one PNG — the GLFW window icon and the Linux hicolor theme.
    """
    out_dir.mkdir(parents=True, exist_ok=True)
    for px in [512, *ICON_SIZES]:  # 512: software centers and HiDPI launchers
        make_tile(px).save(out_dir / f"{px}.png")
    return out_dir


def make_installer_art(out_dir):
    """Wizard art for the Windows installers (Inno Setup and MSI), as the 24-bit BMPs both
    toolchains accept. Regions the toolchain prints text over stay white."""
    out_dir.mkdir(parents=True, exist_ok=True)

    def panel(w, h):
        img = _vgrad((w, h), TILE_TOP, TILE_BOT).convert("RGBA")
        mark = w * SS
        art = Image.new("RGBA", (mark, mark), (0, 0, 0, 0))
        draw_mark(art, mark / 2, mark / 2, mark * 0.34)
        img.alpha_composite(art.resize((w, w), Image.LANCZOS), (0, int(h * 0.16)))
        font = ImageFont.truetype(str(FONT_BOLD), int(w * 0.17))
        ImageDraw.Draw(img).text((w / 2, h * 0.75), "Chudware", font=font, fill=WHITE, anchor="mm")
        return img

    def on_white(size, *layers):
        img = Image.new("RGBA", size, (255, 255, 255, 255))
        for layer, at in layers:
            img.alpha_composite(layer, at)
        return img

    art = {
        "wizard": panel(164, 314),
        "wizard-2x": panel(328, 628),
        "wizard-small": on_white((55, 55), (make_tile(48), (3, 3))),
        "wizard-small-2x": on_white((110, 110), (make_tile(96), (7, 7))),
        "msi-banner": on_white((493, 58), (make_tile(48), (440, 5))),
        "msi-dialog": on_white((493, 312), (panel(164, 312), (0, 0))),
    }
    for name, img in art.items():
        img.convert("RGB").save(out_dir / f"{name}.bmp")


# Windows looks for an exact pixel size before it scales, so the Store package carries one file
# per size the shell asks for (learn.microsoft.com, "Construct your Windows app's icon").
STORE_SCALES = (100, 125, 150, 200, 400)
STORE_TARGETS = (16, 20, 24, 30, 32, 36, 40, 48, 60, 64, 72, 80, 96, 256)
STORE_TILES = {"SmallTile": (71, 71), "MedTile": (150, 150),
               "WideTile": (310, 150), "LargeTile": (310, 310)}


def _mark_panel(w, h, mark_r, mark_y, text_y=None, text_h=0.0):
    """Edge-to-edge brand panel with the glowing mark and, optionally, the name under it.
    Positions are fractions of the height; mark_r is a fraction of the shorter side."""
    r, cy = min(w, h) * mark_r, h * mark_y
    y, x = np.mgrid[0:h, 0:w].astype(np.float32)
    fall = (y / max(1, h - 1))[..., None]
    glow = 1 / (1 + np.exp((np.hypot(x - w / 2, y - cy) / r - 1.2) * 4))
    rgb = np.array(TILE_TOP) * (1 - fall) + np.array(TILE_BOT) * fall + glow[..., None] * np.array(GLOW)
    img = Image.fromarray(rgb.clip(0, 255).astype(np.uint8)).convert("RGBA")
    box = math.ceil(r * 1.2) * 2
    ss = _ss_for(box)
    art = Image.new("RGBA", (box * ss, box * ss), (0, 0, 0, 0))
    draw_mark(art, box * ss / 2, box * ss / 2, r * ss, ss=ss)
    img.alpha_composite(art.resize((box, box), Image.LANCZOS), (round(w / 2 - box / 2), round(cy - box / 2)))
    if text_y is not None:
        font = ImageFont.truetype(str(FONT_BOLD), round(h * text_h))
        ImageDraw.Draw(img).text((w / 2, h * text_y), "Chudware", font=font, fill=WHITE, anchor="mm")
    return img


def _large_png(img):
    """So dark a gradient shows bands past ~1000 px unless it is dithered. A 256-colour
    palette with error diffusion does that and stays small: random noise left the 1240 px
    Store tile at 780 KB, past the Store's 200 KB per-image guideline (now about 75 KB)."""
    img = img.convert("RGB")
    if max(img.size) <= 1000:
        return img
    return img.quantize(colors=256, method=Image.Quantize.MEDIANCUT, dither=Image.Dither.FLOYDSTEINBERG)


def make_wide_tile(w, h):
    """The mark beside the name, centred together."""
    ss = _ss_for(h)
    font = ImageFont.truetype(str(FONT_BOLD), round(h * ss * 0.25))
    r, gap = h * ss * 0.25, h * ss * 0.12
    x = (w * ss - 2 * r - gap - font.getlength("Chudware")) / 2
    layer = Image.new("RGBA", (w * ss, h * ss), (0, 0, 0, 0))
    draw_mark(layer, x + r, h * ss / 2, r, ss=ss)
    ImageDraw.Draw(layer).text((x + 2 * r + gap, h * ss / 2), "Chudware", font=font, fill=WHITE,
                               anchor="lm")
    img = _vgrad((w, h), TILE_TOP, TILE_BOT).convert("RGBA")
    img.alpha_composite(layer.resize((w, h), Image.LANCZOS))
    return img


def make_store_assets(out_dir):
    """Icons inside the Microsoft Store package. services/installer/build_msix.py adds the
    light and dark theme names and the resource index that Windows resolves them through."""
    out_dir.mkdir(parents=True, exist_ok=True)

    def save(img, name):
        img.save(out_dir / f"{name}.png", optimize=True)

    for px in STORE_TARGETS:
        save(make_tile(px), f"AppList.targetsize-{px}")
        save(make_doc_tile(px), f"Document.targetsize-{px}")
    for scale in STORE_SCALES:
        def size(n):
            return int(n * scale / 100 + 0.5)  # half pixels round up, as in Microsoft's table

        save(make_tile(size(44)), f"AppList.scale-{scale}")
        save(make_tile(size(50)), f"StoreLogo.scale-{scale}")
        for name, (w, h) in STORE_TILES.items():
            if name == "WideTile":
                img = make_wide_tile(size(w), size(h))
            elif name == "SmallTile":
                img = _mark_panel(size(w), size(h), 0.34, 0.5)
            else:  # Windows prints the app name over the bottom of these two
                img = _mark_panel(size(w), size(h), 0.28, 0.45)
            save(_large_png(img), f"{name}.scale-{scale}")


def make_store_listing(out_dir):
    """Logo images for the Store page (Partner Center > Store logos, Store display images).
    The Store may print over the bottom third of the poster and box art, so it stays empty."""
    out_dir.mkdir(parents=True, exist_ok=True)
    _large_png(_mark_panel(1440, 2160, 0.33, 0.29, 0.56, 0.087)).save(out_dir / "poster-1440x2160.png")
    _large_png(_mark_panel(2160, 2160, 0.215, 0.30, 0.57, 0.105)).save(out_dir / "box-2160x2160.png")
    for px in (300, 150, 71):
        make_tile(px).save(out_dir / f"tile-{px}x{px}.png")


def main():
    make_tile(256).save(HERE / "logo_icon.png")
    make_icon_set(HERE / "appicon")
    make_wordmark(200).save(HERE / "logo_wordmark.png")              # dark theme (white text)
    make_wordmark(200, cad_color=SLATE).save(HERE / "logo_wordmark_dark.png")  # light theme
    make_ico(HERE / "app.ico")
    make_doc_tile(256).save(HERE / "doc_icon.png")
    make_ico(HERE / "doc.ico", maker=make_doc_tile)
    make_installer_art(HERE.parent / "packaging" / "windows" / "branding")
    make_store_assets(HERE.parent / "packaging" / "windows" / "StoreAssets")
    print("wrote logo_icon.png, appicon/{%s}.png, logo_wordmark.png, logo_wordmark_dark.png,"
          " app.ico, doc_icon.png, doc.ico to %s"
          % (",".join(str(s) for s in ICON_SIZES), HERE))


if __name__ == "__main__":
    main()
