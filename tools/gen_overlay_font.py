#!/usr/bin/env python3
"""Generate OverlayFontData.inc: 4-bit SDF atlases (Regular, SemiBold) of Inter.

Usage: gen_overlay_font.py --regular Inter-Regular.ttf --semibold Inter-SemiBold.ttf
                           [--out PATH] [--check] [--png PATH]
See tools/overlay-font/README.md. Requires Pillow (with FreeType) and numpy.
Deterministic: same TTFs + same FreeType/Pillow rasteriser give identical output.
"""
import argparse, hashlib, os, sys
import numpy as np
from PIL import Image, ImageDraw, ImageFont

EM = 24
SPREAD = 4
SS = 4                      # supersampling factor for the exact EDT
ATLAS_W = 512
GAP = 0
DEFAULT_OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..",
    "core/libs/prx/libSceAgcDriver/Execution/include/OverlayFontData.inc")
EXTRA = [0xB7, 0xD7, 0xB0, 0x2192]
SAMPLE = "Avg 29.9 ms 1% low 28 fps  GPU 25.7 ms"


def edt(mask):
    """Exact Euclidean distance (px) from each True pixel to nearest False pixel."""
    h, w = mask.shape
    INF = float(h * h + w * w + 10)
    # pass 1: vertical squared distance via two sweeps (exact for 1D columns)
    d = np.where(mask, INF, 0.0)
    # 1D distance (not squared) with forward/backward sweeps
    for y in range(1, h):
        d[y] = np.minimum(d[y], d[y - 1] + 1.0)
    for y in range(h - 2, -1, -1):
        d[y] = np.minimum(d[y], d[y + 1] + 1.0)
    g = d * d
    # pass 2: out[y,x] = min_j g[y,j] + (x-j)^2  (exact lower envelope, brute force)
    xs = np.arange(w)
    sq = ((xs[:, None] - xs[None, :]) ** 2).astype(np.float64)   # [x, j]
    out = np.empty((h, w))
    for y in range(h):
        out[y] = (g[y][None, :] + sq).min(axis=1)
    return np.sqrt(out)


def glyph_sdf(font, ch):
    s = SS
    adv = font.getlength(ch)
    l, t, r, b = font.getbbox(ch, anchor="ls")           # hi-res, y down from baseline
    if r <= l or b <= t:
        return None, int(round(adv / s * 64))
    x0 = int(np.floor(l / s)) - SPREAD                    # cell origin, em px from pen
    y0 = int(np.floor(t / s)) - SPREAD                    # em px, y down from baseline
    x1 = int(np.ceil(r / s)) + SPREAD
    y1 = int(np.ceil(b / s)) + SPREAD
    w, h = x1 - x0, y1 - y0
    img = Image.new("L", (w * s, h * s), 0)
    ImageDraw.Draw(img).text((-x0 * s, -y0 * s), ch, font=font, fill=255, anchor="ls")
    inside = np.asarray(img) >= 128
    d_in = edt(inside)                 # inside px: distance to outside
    d_out = edt(~inside)               # outside px: distance to inside
    sd = np.where(inside, d_in - 0.5, -(d_out - 0.5)) / s   # em px, + inside
    # sample at texel centres (hi-res index 4*t+1.5 -> average of the 2x2 neighbourhood)
    c = s // 2
    sm = (sd[c - 1::s, c - 1::s] + sd[c::s, c - 1::s] + sd[c - 1::s, c::s] + sd[c::s, c::s]) / 4
    q = np.clip(np.floor(8 + sm * (8.0 / SPREAD) + 0.5), 0, 15).astype(np.uint8)
    ys, xs = np.nonzero(q)             # trim all-zero (fully outside) border rows/cols
    ya, yb, xa, xb = ys.min(), ys.max() + 1, xs.min(), xs.max() + 1
    q = np.ascontiguousarray(q[ya:yb, xa:xb])
    return (q, x0 + int(xa), -(y0 + int(ya)), int(round(adv / s * 64))), None


def build(ttf):
    font = ImageFont.truetype(ttf, EM * SS, layout_engine=ImageFont.Layout.BASIC)
    cps = list(range(0x20, 0x7F))

    def pic(c):
        im = Image.new("L", (EM * SS * 2, EM * SS * 2), 0)
        ImageDraw.Draw(im).text((8, EM * SS), chr(c), font=font, fill=255, anchor="ls")
        return im.tobytes()

    missing = pic(0xE000)  # private-use cp: renders as .notdef
    for cp in EXTRA:
        if pic(cp) != missing:
            cps.append(cp)
    rows = []
    for cp in cps:
        res, adv = glyph_sdf(font, chr(cp))
        if res is None:
            rows.append(dict(cp=cp, w=0, h=0, bx=0, by=0, adv=adv, q=None))
        else:
            q, bx, by, adv = res
            rows.append(dict(cp=cp, w=q.shape[1], h=q.shape[0], bx=bx, by=by, adv=adv, q=q))
    # shelf packing, order: height desc, codepoint asc
    order = sorted((r for r in rows if r["q"] is not None), key=lambda r: (-r["h"], r["cp"]))
    x = y = shelf = 0
    for r in order:
        if x + r["w"] > ATLAS_W:
            x, y, shelf = 0, y + shelf + GAP, 0
        r["x"], r["y"] = x, y
        x += r["w"] + GAP
        shelf = max(shelf, r["h"])
    used = y + shelf
    H = 1
    while H < used:
        H *= 2
    atlas = np.zeros((H, ATLAS_W), np.uint8)
    for r in rows:
        if r["q"] is None:
            r["x"] = r["y"] = 0
        else:
            atlas[r["y"]:r["y"] + r["h"], r["x"]:r["x"] + r["w"]] = r["q"]
    flat = atlas.reshape(-1)
    packed = (flat[0::2] | (flat[1::2] << 4)).astype(np.uint8)   # low nibble first
    asc, desc = font.getmetrics()
    m = dict(ascent=int(round(asc / SS * 64)), descent=int(round(desc / SS * 64)))
    m["line"] = m["ascent"] + m["descent"]
    rows.sort(key=lambda r: r["cp"])
    return dict(w=ATLAS_W, h=H, packed=packed, rows=rows, m=m)


def emit_weight(name, a):
    o = [f"constexpr int kOverlayFont{name}AtlasWidth = {a['w']};",
         f"constexpr int kOverlayFont{name}AtlasHeight = {a['h']};",
         f"constexpr int kOverlayFont{name}Ascent = {a['m']['ascent']};",
         f"constexpr int kOverlayFont{name}Descent = {a['m']['descent']};",
         f"constexpr int kOverlayFont{name}LineHeight = {a['m']['line']};",
         f"constexpr int kOverlayFont{name}GlyphCount = {len(a['rows'])};",
         f"constexpr int kOverlayFont{name}Glyphs[][8] = {{"]
    for r in a["rows"]:
        o.append(f"    {{{r['cp']}, {r['x']}, {r['y']}, {r['w']}, {r['h']}, {r['bx']}, {r['by']}, {r['adv']}}},")
    o.append("};")
    n = len(a["packed"])
    o.append(f"constexpr int kOverlayFont{name}AtlasBytes = {n};")
    o.append(f"constexpr unsigned long long kOverlayFont{name}Atlas[{n // 8}] = {{")
    words = a["packed"].view("<u8")          # little-endian: byte i = (w[i/8] >> 8*(i%8)) & 255
    line = "   "
    for v in words:
        t = "0x%x" % int(v)
        if len(line) + len(t) + 2 > 118:
            o.append(line)
            line = "   "
        line += " " + t + ","
    o.append(line)
    o.append("};")
    return "\n".join(o)


def make(regular, semibold):
    reg, sb = build(regular), build(semibold)
    hdr = f"""// GENERATED by tools/gen_overlay_font.py. Do not edit.
// Font: Inter 4.1 (Regular, SemiBold), SIL Open Font License 1.1, see tools/overlay-font/OFL.txt.
// Source TTF sha256: Regular {hashlib.sha256(open(regular,'rb').read()).hexdigest()}
//                    SemiBold {hashlib.sha256(open(semibold,'rb').read()).hexdigest()}
//
// Atlas: signed distance field, {EM} px em, spread {SPREAD} px, 4 bits per texel (0..15),
// 8 = on the outline, >8 inside, <8 outside; level step = {SPREAD}/8 px = {SPREAD/8} px. Two texels per byte,
// low nibble first, row-major, bytes packed 8 per little-endian unsigned long long:
// byte i = (Atlas[i >> 3] >> (8 * (i & 7))) & 255; texel t = (byte[t >> 1] >> (4 * (t & 1))) & 15. Rows are kOverlayFont*AtlasWidth texels wide (no row padding).
// Glyph rows: {{codepoint, x, y, w, h, bearingX, bearingY, advance}}, sorted by codepoint.
//   x, y, w, h  texel rectangle of the glyph cell in the atlas (cell includes the spread
//               margin; w == h == 0 for blank glyphs such as space).
//   bearingX    px (em px at {EM} px em): pen x to cell left edge. Positive right.
//   bearingY    px: baseline to cell top edge. Positive up (cell bottom = bearingY - h).
//   advance     1/64 px at {EM} px em.
// kOverlayFont*Ascent / Descent / LineHeight are in 1/64 px at {EM} px em (Descent positive).
constexpr int kOverlayFontEmPx = {EM};
constexpr int kOverlayFontSpreadPx = {SPREAD};
constexpr int kOverlayFontSdfOnEdge = 8;
"""
    return hdr + "\n" + emit_weight("Regular", reg) + "\n\n" + emit_weight("SemiBold", sb) + "\n", reg, sb


def sanity_png(png, atlases, text=SAMPLE):
    """Render text using only generated-data structures (nearest, threshold at 8, 1x)."""
    a = atlases
    pad = 8
    pw = sum(r["adv"] for ch in text for r in a["rows"] if r["cp"] == ord(ch)) // 64 + 2 * pad
    ph = (a["m"]["line"] // 64) + 2 * pad
    base = pad + a["m"]["ascent"] // 64
    canvas = np.zeros((ph, pw), np.uint8)
    atl = np.zeros((a["h"] * a["w"],), np.uint8)
    atl[0::2] = a["packed"] & 15
    atl[1::2] = a["packed"] >> 4
    atl = atl.reshape(a["h"], a["w"])
    pen = pad * 64
    gl = {r["cp"]: r for r in a["rows"]}
    for ch in text:
        g = gl[ord(ch)]
        if g["w"]:
            cell = atl[g["y"]:g["y"] + g["h"], g["x"]:g["x"] + g["w"]] >= 8
            ox, oy = pen // 64 + g["bx"], base - g["by"]
            canvas[oy:oy + g["h"], ox:ox + g["w"]] |= cell.astype(np.uint8) * 255
        pen += g["adv"]
    Image.fromarray(255 - canvas).save(png)


def big_digits(a, text="0123456789", scale=3):
    """3x render: bilinear SDF sampling, threshold at 8.5 levels, from generated data only."""
    atl = np.zeros(a["h"] * a["w"], np.uint8)
    atl[0::2] = a["packed"] & 15
    atl[1::2] = a["packed"] >> 4
    atl = atl.reshape(a["h"], a["w"]).astype(np.float64)
    gl = {r["cp"]: r for r in a["rows"]}
    pad = 4
    wpx = sum(gl[ord(c)]["adv"] for c in text) * scale // 64 + 2 * pad * scale
    hpx = (a["m"]["line"] // 64 + 2 * pad) * scale
    base = (pad + a["m"]["ascent"] // 64) * scale
    out = np.zeros((hpx, wpx), np.uint8)
    pen = pad * scale * 64
    for c in text:
        g = gl[ord(c)]
        gw, gh = g["w"], g["h"]
        ox, oy = pen // 64 + g["bx"] * scale, base - g["by"] * scale
        ys, xs = np.mgrid[0:gh * scale, 0:gw * scale]
        u = np.clip((xs + 0.5) / scale - 0.5, 0, gw - 1) + g["x"]
        v = np.clip((ys + 0.5) / scale - 0.5, 0, gh - 1) + g["y"]
        x0, y0 = np.floor(u).astype(int), np.floor(v).astype(int)
        x1, y1 = np.minimum(x0 + 1, a["w"] - 1), np.minimum(y0 + 1, a["h"] - 1)
        fx, fy = u - x0, v - y0
        val = (atl[y0, x0] * (1 - fx) * (1 - fy) + atl[y0, x1] * fx * (1 - fy)
               + atl[y1, x0] * (1 - fx) * fy + atl[y1, x1] * fx * fy)
        out[oy:oy + gh * scale, ox:ox + gw * scale] |= ((val >= 8.5) * 255).astype(np.uint8)
        pen += g["adv"] * scale
    return Image.fromarray(255 - out)


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--regular", required=True)
    p.add_argument("--semibold", required=True)
    p.add_argument("--out", default=DEFAULT_OUT)
    p.add_argument("--check", action="store_true")
    p.add_argument("--png", help="write a sanity-check PNG (Regular; SemiBold below)")
    a = p.parse_args()
    out = os.path.normpath(a.out)
    text, reg, sb = make(a.regular, a.semibold)
    if a.png:
        sanity_png(a.png + ".reg.png", reg)
        sanity_png(a.png + ".sb.png", sb)
        r, s = Image.open(a.png + ".reg.png"), Image.open(a.png + ".sb.png")
        b1, b2 = big_digits(reg), big_digits(sb)
        im = Image.new("L", (max(r.width, s.width, b1.width), r.height + s.height + b1.height + b2.height), 255)
        y = 0
        for part in (r, s, b1, b2):
            im.paste(part, (0, y)); y += part.height
        im.save(a.png)
        os.remove(a.png + ".reg.png"); os.remove(a.png + ".sb.png")
    if a.check:
        tmp = out + ".check.tmp"
        with open(tmp, "w", newline="\n") as f:
            f.write(text)
        try:
            same = open(tmp, "rb").read() == open(out, "rb").read()
        except FileNotFoundError:
            same = False
        os.remove(tmp)
        print("OK: up to date" if same else "DIFFERENT: regenerate", file=sys.stderr)
        sys.exit(0 if same else 1)
    with open(out, "w", newline="\n") as f:
        f.write(text)
    print(f"wrote {out} ({len(text)} bytes); atlas {reg['w']}x{reg['h']} / {sb['w']}x{sb['h']}")


if __name__ == "__main__":
    main()
