#!/usr/bin/env python3
"""proto.py - off-target prototype of the WipeOut Pocket raster road.

Models what the NGPC will do, scanline by scanline:
  * FRONT scroll plane holds a 256x256 texture: one pixel row per screen
    line of floor (open track, and tunnel), ceiling rows, one blank row.
  * Per scanline, an HBlank-triggered micro-DMA writes the front plane's
    X/Y scroll (picks the texture row and shifts it for curves / steering)
    and one palette word (the track colour, for the speed stripes).
  * BACK scroll plane is the sky, scrolled once per frame for parallax.
  * Ships, pads, items and the HUD are sprites.

Everything that the game computes per frame is done here with the same
integer maths the C will use, so the tables and the look can be tuned
before touching hardware. It also checks the hard limits: texture rows
<= 256, tiles <= budget, <= 3 colours per tile, palette rules.

    python3 proto.py          # renders frames, GIFs, prints budgets
Outputs go to ./out/
"""
import os, math
import numpy as np
from PIL import Image, ImageDraw

OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "out")
os.makedirs(OUT, exist_ok=True)

W, H = 160, 152
HZ = 52                 # horizon: lines 0..51 above it, 52..151 floor
NF = H - HZ             # 100 floor lines, dy = 1..100
NR = HZ                 # 52 lines above the horizon (ceiling in tunnels)
TEXW = 256

# ---- projection (all integer, as on target) -------------------------
ZK = 16384              # z(dy) = ZK / dy  : depth of floor line dy
RWK = 166               # hw(dy) = dy*RWK >> 8 : road half width, px
WALL_K = 128            # open walls: band = hw * WALL_K >> 8 (wall = 1/3 cam height)
STRIPE_SH = 5           # stripe length 32 z-units
ZFAR = 4096             # lookups beyond this depth are clamped to it
FINISH_W = 24           # finish line depth on the track (z-units)
GANTRY_MAXDY = 44       # gantry sprites hidden once nearer than this

zt = [0] + [ZK // dy for dy in range(1, NF + 1)]
hw = [0] + [(dy * RWK) >> 8 for dy in range(1, NF + 1)]

# ---- colours (global ids) ------------------------------------------
# 0 transparent, 1 ground, 2 track (striped by DMA), 3 wall, 4 wall lip
TRANS, GRND, TRK, WALL, LIP = 0, 1, 2, 3, 4

def floor_row(dy, tunnel):
    """one texture row: colour ids for x = 0..255, road centred at 128"""
    row = np.full(TEXW, GRND, np.uint8)
    h = hw[dy]
    for x in range(TEXW):
        d = abs(x + 0.5 - 128)                  # px from centre
        if d <= h:
            row[x] = TRK
        elif tunnel:
            # wall from floor up to the roof (above camera): fills outward.
            # height t/CAMH = 1 - h/d ; lip-coloured where t is high
            t = 1 - h / d
            row[x] = LIP if 0.30 <= t < 0.38 else WALL
        else:
            band = (h * WALL_K) >> 8
            if d <= h + band:
                row[x] = LIP if d > h + band * 0.7 else WALL
    return row

def roof_row(u):
    """ceiling row for line u above the horizon (roof at 2x camera height):
    ceiling half width equals the floor's at the same depth"""
    row = np.full(TEXW, WALL, np.uint8)
    h = hw[u]
    for x in range(TEXW):
        d = abs(x + 0.5 - 128)
        if d <= h:
            row[x] = TRK                        # striped: reads as ceiling lights
        else:
            t = 1 - h / d                       # same wall profile mirrored
            row[x] = LIP if 0.30 <= t < 0.38 else WALL
    return row

# texture layout
ROW_OPEN, ROW_TUN, ROW_ROOF = 0, NF, 2 * NF
ROW_BLANK = 2 * NF + NR
TEX_ROWS = ROW_BLANK + 1
assert TEX_ROWS <= 256, TEX_ROWS

tex = np.zeros((256, TEXW), np.uint8)
for dy in range(1, NF + 1):
    tex[ROW_OPEN + dy - 1] = floor_row(dy, False)
    tex[ROW_TUN + dy - 1] = floor_row(dy, True)
for u in range(1, NR + 1):
    tex[ROW_ROOF + u - 1] = roof_row(u)
tex[ROW_BLANK:] = TRANS

# ---- tile rules: <=3 colours per tile; any tile with the track colour
#      must use palette 0 = {TRK, WALL, GRND} so ONE DMA word stripes it.
def fix_tiles(t):
    fixes = 0
    for ty in range(32):
        for tx in range(32):
            blk = t[ty*8:ty*8+8, tx*8:tx*8+8]
            if (blk == TRK).any() and (blk == LIP).any():
                blk[blk == LIP] = WALL
                fixes += 1
    return fixes

lip_fixes = fix_tiles(tex)

def tile_key(b):
    return b.tobytes()

def unique_tiles(t, rows=256):
    seen = {}
    pal_sets = set()
    bad = 0
    for ty in range(rows // 8 + (rows % 8 > 0)):
        for tx in range(32):
            b = t[ty*8:ty*8+8, tx*8:tx*8+8]
            cols = set(np.unique(b)) - {TRANS}
            if len(cols) > 3:
                bad += 1
            pal_sets.add(frozenset(cols))
            # canonical form: tile pattern up to H/V flip, colours as-is
            # (palette choice is per map cell, so recolouring is free only
            # if the 2-bit indices match - approximate by exact pattern)
            k = min(tile_key(b), tile_key(b[:, ::-1]), tile_key(b[::-1, :]),
                    tile_key(b[::-1, ::-1]))
            seen[k] = 1
    return len(seen), bad, pal_sets

n_tex_tiles, bad_tiles, pal_sets = unique_tiles(tex, TEX_ROWS)

# ---- palettes for the preview ---------------------------------------
def rgb(r, g, b):          # NGPC 4-bit per channel -> 8-bit
    return (r * 17, g * 17, b * 17)

TRACKS = [
    dict(name="HAKONE PASS", sky_top=rgb(3,6,12), sky_bot=rgb(9,12,15),
         grad=[(2,4,11), (5,9,15), (12,14,15)], horizon="range",
         hpal=[(2,5,3), (5,8,10), (14,15,15)],
         mtn=rgb(3,6,4), grnd=rgb(2,5,3), trk=(rgb(7,7,9), rgb(6,6,8)),
         wall=rgb(10,10,11), lip=rgb(14,4,3),
         # (length, curve, tunnel, pad)  pad: 0 none 1 speed 2 pickup
         segs=[(1600,0,0,0),(1200,2,0,0),(800,0,0,1),(1400,-3,0,0),(1000,0,0,2),
               (1800,4,0,0),(900,0,1,0),(900,-2,1,0),(1200,0,0,1),(1500,-4,0,0),
               (1000,0,0,0),(1300,3,0,2),(1100,-1,0,0),(1600,0,0,1)]),
    dict(name="OSAKA BAY NIGHT", sky_top=rgb(0,0,3), sky_bot=rgb(4,2,8),
         grad=[(0,0,2), (3,1,6), (12,2,8)], horizon="city",
         hpal=[(1,1,3), (13,13,6), (2,14,15)],
         mtn=rgb(1,1,4), grnd=rgb(1,1,3), trk=(rgb(5,4,9), rgb(3,2,6)),
         wall=rgb(4,7,12), lip=rgb(15,13,3),
         segs=[(1200,0,0,0),(700,5,0,0),(500,-5,0,0),(900,0,0,1),(1600,0,1,0),
               (800,3,1,0),(1000,0,0,2),(600,-6,0,0),(600,6,0,0),(1200,0,0,1),
               (1400,-2,0,0),(1000,0,1,2),(900,4,0,0),(1400,0,0,0)]),
    dict(name="SAKURAJIMA ASH", sky_top=rgb(6,2,2), sky_bot=rgb(14,7,4),
         grad=[(3,1,2), (9,3,3), (15,9,4)], horizon="volcano",
         hpal=[(3,1,1), (6,4,4), (15,6,1)],
         mtn=rgb(4,2,2), grnd=rgb(5,3,2), trk=(rgb(9,8,8), rgb(7,6,6)),
         wall=rgb(12,11,10), lip=rgb(3,3,3),
         segs=[(1000,0,0,0),(1300,-5,0,0),(600,0,0,1),(1300,6,0,0),(800,0,0,2),
               (700,-6,1,0),(700,6,1,0),(1000,0,0,1),(1500,-3,0,0),(900,5,0,0),
               (900,0,0,2),(1200,-4,0,0),(1400,0,0,0)]),
]
for t in TRACKS:
    t["len"] = sum(s[0] for s in t["segs"])

def seg_at(track, z):
    z %= track["len"]
    for s in track["segs"]:
        if z < s[0]:
            return s
        z -= s[0]
    return track["segs"][-1]

# ---- sky (back plane), procedural mountains ---------------------------
def sky_grad(tr):
    """one 4-bit RGB backdrop colour per line above the horizon (3 stops)"""
    g = tr["grad"]
    out = []
    for y in range(HZ):
        if y < HZ // 2:
            a, b, f = g[0], g[1], y / (HZ // 2)
        else:
            a, b, f = g[1], g[2], (y - HZ // 2) / (HZ - 1 - HZ // 2)
        out.append(tuple(int(round(p + (q - p) * f)) for p, q in zip(a, b)))
    return out

def sky_idx(tr):
    """scroll plane 2 above the horizon: 0 = see-through (gradient shows),
    1-3 = the track's horizon palette. 256 wide (wraps), HZ tall."""
    idx = np.zeros((HZ, TEXW), np.uint8)
    rnd = np.random.default_rng(len(tr["name"]))
    kind = tr["horizon"]
    if kind == "range":                     # Hakone: Fuji behind, far hills hazy, near range dark
        fx = 150                                 # Fuji: wide cone, flat top, snow cap
        for x in range(TEXW):
            d = abs(((x - fx + 128) % 256) - 128)
            h = 34 - (d * 34) // 60
            if d < 5:
                h = 34
            if h > 0:
                idx[HZ - h:HZ, x] = 2
                cap = 9 - d // 5 + (2 if (x * 7) % 5 == 0 else 0)   # ragged snow line
                if cap > 0:
                    idx[HZ - h:HZ - h + cap, x] = 3
        for col, base, amps in ((2, 18, ((3, 6), (7, 3))), (1, 10, ((2, 8), (5, 4), (11, 2)))):
            ridge = np.zeros(TEXW)
            for k, amp in amps:
                ridge += amp * np.sin(np.arange(TEXW) * k * 2 * np.pi / TEXW + rnd.uniform(0, 6.28))
            for x in range(TEXW):
                top = max(0, int(HZ - base - ridge[x]))
                idx[top:HZ, x][idx[top:HZ, x] == 0] = col if col == 1 else 2
                if col == 1:
                    idx[top:HZ, x] = 1
    elif kind == "city":                    # towers on an 8 px grid, lit windows, neon
        x = 0
        while x < TEXW:
            w = int(rnd.choice([8, 8, 16, 16, 24]))
            w = min(w, TEXW - x)
            h = int(rnd.choice([8, 12, 16, 20, 24, 28, 36]))
            top = HZ - h
            idx[top:HZ, x:x + w] = 1
            lit = rnd.random()
            for yy in range(top + 2, HZ - 1, 4):            # windows: 2x1 every 4x4
                for xx in range(x + 1, x + w - 1, 4):
                    if rnd.random() < 0.35 + 0.4 * lit:
                        idx[yy, xx:xx + 2] = 2
            r = rnd.random()
            if r < 0.30 and h >= 16:                         # neon roof line
                idx[top, x:x + w] = 3
            elif r < 0.50 and h >= 20:                       # neon sign down one side
                sx = x + (0 if rnd.random() < 0.5 else w - 2)
                idx[top + 3:top + 13, sx:sx + 2] = 3
            if h >= 28 and rnd.random() < 0.6:               # antenna with a red..neon tip
                ax = x + w // 2
                idx[top - 5:top, ax] = 1
                idx[top - 6, ax] = 3
            x += w
    elif kind == "volcano":                 # Sakurajima: cone, crater glow, ash plume
        cx = 96
        for x in range(TEXW):
            d = abs(((x - cx + 128) % 256) - 128)
            top = HZ - max(4, 30 - (d * 30) // 70)
            if d < 7:
                top = HZ - 27                                  # flat crater
            idx[top:HZ, x] = 1
        for x in range(cx - 6, cx + 7):
            idx[HZ - 28, x % 256] = 3                          # glow on the rim
        for y in range(4, HZ - 28):                            # plume drifting right
            t = (HZ - 28 - y)
            w = 3 + t // 3
            off = cx + (t * t) // 40
            for x in range(off - w, off + w + 1):
                if rnd.random() < 0.85:
                    idx[y, x % 256] = 2
        ridge = 3 * np.sin(np.arange(TEXW) * 3 * 2 * np.pi / TEXW)   # low hills
        for x in range(TEXW):
            top = int(HZ - 5 - ridge[x])
            idx[top:HZ, x][idx[top:HZ, x] == 0] = 1
    return idx

def make_sky(tr):
    """RGB preview of what the hardware shows above the horizon"""
    img = np.zeros((H, TEXW, 3), np.uint8)
    g = sky_grad(tr)
    for y in range(H):
        img[y] = [v * 17 for v in g[min(y, HZ - 1)]]
    idx = sky_idx(tr)
    for c in (1, 2, 3):
        img[:HZ][idx == c] = [v * 17 for v in tr["hpal"][c - 1]]
    return img

# ---- ships: three ORIGINAL designs, drawn from polygons --------------
SHIPS = [
    dict(name="KITSUNE", body=rgb(14,13,12), trim=rgb(12,2,2), dark=rgb(2,1,1),
         stats=dict(top=3700, acc=26, grip=10)),   # balanced
    dict(name="TANUKI",  body=rgb(13,8,2), trim=rgb(4,2,1), dark=rgb(1,1,0),
         stats=dict(top=3500, acc=34, grip=12)),   # quick off the line, grippy
    dict(name="TENGU",   body=rgb(2,9,9), trim=rgb(14,14,14), dark=rgb(0,1,2),
         stats=dict(top=3950, acc=20, grip=8)),    # fastest, twitchy
]

def ship_polys(kind, bank):
    """rear view polygons in a 96x64 box; bank in -1..1 tilts the craft"""
    P = []
    if kind == 0:   # KITSUNE: slim fuselage, two swept tail fins
        P.append((1, [(48,10),(60,40),(56,52),(40,52),(36,40)]))         # body
        P.append((2, [(36,40),(6,50),(8,56),(40,52)]))                    # L wing
        P.append((2, [(60,40),(90,50),(88,56),(56,52)]))                  # R wing
        P.append((3, [(40,22),(36,6),(42,6),(46,30)]))                    # L fin
        P.append((3, [(56,22),(60,6),(54,6),(50,30)]))                    # R fin
        P.append((4, [(43,46),(53,46),(52,54),(44,54)]))                  # engine
    elif kind == 1: # TANUKI: twin pods joined by a flat wing
        P.append((1, [(10,30),(28,26),(30,56),(8,58)]))                    # L pod
        P.append((1, [(86,30),(68,26),(66,56),(88,58)]))                   # R pod
        P.append((2, [(28,36),(68,36),(68,44),(28,44)]))                   # wing
        P.append((3, [(40,26),(56,26),(58,40),(38,40)]))                   # cockpit
        P.append((4, [(13,50),(25,50),(25,56),(13,56)]))                   # L engine
        P.append((4, [(71,50),(83,50),(83,56),(71,56)]))                   # R engine
    else:           # TENGU: wide delta, one tall centre fin
        P.append((1, [(48,24),(92,54),(4,54)]))                            # delta
        P.append((2, [(30,46),(66,46),(70,54),(26,54)]))                   # stripe
        P.append((3, [(46,4),(52,4),(54,44),(44,44)]))                     # fin
        P.append((4, [(40,52),(56,52),(54,58),(42,58)]))                   # engine
    out = []
    a = bank * 0.16
    ca, sa = math.cos(a), math.sin(a)
    for col, pts in P:
        q = []
        for x, y in pts:
            x = (x - 48) * 0.88; y = (y - 36) * 0.88
            q.append((48 + x*ca - y*sa, 34 + x*sa + y*ca))
        out.append((col, q))
    return out

def ship_sprite(kind, bank, w, h):
    """render at 4x, box-downsample, quantise to sprite indices 0..3"""
    S = 4
    img = Image.new("L", (96, 64), 0)
    d = ImageDraw.Draw(img)
    for col, q in ship_polys(kind, bank):
        d.polygon(q, fill=col)
    # outline pass: dark edge around the silhouette (line-drawn look)
    a = np.array(img)
    sil = a > 0
    big = Image.fromarray(a).resize((w * S, h * S), Image.NEAREST)
    small = np.array(big.resize((w, h), Image.NEAREST))
    out = np.zeros((h, w), np.uint8)
    out[small == 1] = 2           # body
    out[small == 2] = 2
    out[small == 3] = 3           # trim / fins
    out[small == 4] = 3           # engine (palette-cycled glow on target)
    m = small > 0
    edge = m & ~(np.roll(m, 1, 0) & np.roll(m, -1, 0) & np.roll(m, 1, 1) & np.roll(m, -1, 1))
    if w >= 16:
        out[edge] = 1             # dark outline only where there's room
    return out

SIZES = [(24, 16), (16, 12), (8, 6), (4, 3)]    # depth LODs for rival ships
def ship_set(kind):
    s = {}
    for b in (-1, 0, 1):
        s[("p", b)] = ship_sprite(kind, b, 24, 16)
    for i, (w, h) in enumerate(SIZES):
        s[("lod", i)] = ship_sprite(kind, 0, w, h)
    return s

ship_art = [ship_set(k) for k in range(3)]

def sprite_tiles(arr):
    h, w = arr.shape
    th, tw = (h + 7) // 8, (w + 7) // 8
    pad = np.zeros((th * 8, tw * 8), np.uint8)
    pad[:h, :w] = arr
    return [pad[y*8:y*8+8, x*8:x*8+8] for y in range(th) for x in range(tw)]

ship_tiles = 0
for k in range(3):
    seen = set()
    for key, a in ship_art[k].items():
        if key[0] == "p" and key[1] == 1:
            continue                # right bank = H-flipped left bank
        for t in sprite_tiles(a):
            if t.any():
                seen.add(t.tobytes())
    ship_tiles += len(seen)

# ---- the per-frame tables (what the C computes) ----------------------
def frame_tables(tr, camz, px, steer_shift=0):
    """returns per-line (tex_row, scroll_x, stripe) for all 152 lines and
    the per-line road-centre offsets (for placing sprites)"""
    rows = [ROW_BLANK] * H
    sx = [0] * H
    stripe = [0] * H
    centre = [0] * (NF + 1)
    x = 0; dx = 0
    curv_near = seg_at(tr, camz)[1]
    for dy in range(NF, 0, -1):                       # near -> far
        s = seg_at(tr, camz + min(zt[dy], ZFAR))
        dx += s[1]
        x += dx
        off = (x >> 8)                                 # curve offset px
        shift = (px * hw[dy]) >> 8                     # steering / lateral
        c = off - shift
        lim = 128 - hw[dy] - 2
        c = max(-lim, min(lim, c))
        centre[dy] = c
        y = HZ + dy - 1
        rows[y] = (ROW_TUN if s[2] else ROW_OPEN) + dy - 1
        sx[y] = (128 - 80 - c) & 255
        stripe[y] = ((camz + zt[dy]) >> STRIPE_SH) & 1
        if (camz + zt[dy]) % tr["len"] < FINISH_W:
            stripe[y] = 2                              # finish line colour
    for u in range(1, NR + 1):                         # above horizon
        s = seg_at(tr, camz + min(zt[u], ZFAR))
        y = HZ - u
        if s[2]:
            rows[y] = ROW_ROOF + u - 1
            sx[y] = (128 - 80 - centre[u]) & 255
            stripe[y] = ((camz + zt[u]) >> STRIPE_SH) & 1
    return rows, sx, stripe, centre

def render(tr, sky, camz, px, sky_x, ships, player_kind, bank, hud):
    pal = {GRND: tr["grnd"], WALL: tr["wall"], LIP: tr["lip"]}
    rows, sx, stripe, centre = frame_tables(tr, camz, px)
    img = np.zeros((H, W, 3), np.uint8)
    xs = np.arange(W)
    for y in range(H):
        back = sky[y, (xs + sky_x) & 255]
        r = tex[rows[y], (xs + sx[y]) & 255]
        line = back.copy()
        for cid, col in pal.items():
            line[r == cid] = col
        line[r == TRK] = (tr["trk"] + ((235, 235, 235),))[stripe[y]]
        img[y] = line
    gantry_sprites = draw_gantry(img, tr, camz, centre)
    # sprites: rival ships far to near, then player
    for (rz, rx, kind) in sorted(ships, key=lambda s: -s[0]):
        dz = (rz - camz) % tr["len"]
        if dz < zt[NF] or dz > zt[3]:
            continue
        dy = max(1, min(NF, ZK // dz))
        lod = 0 if dy > 60 else 1 if dy > 30 else 2 if dy > 14 else 3
        spr = ship_art[kind][("lod", lod)]
        sh, sw = spr.shape
        cx = 80 + centre[dy] + ((rx * hw[dy]) >> 8)
        by = HZ + dy - 1
        blit(img, spr, cx - sw // 2, by - sh + 1, SHIPS[kind])
    spr = ship_art[player_kind][("p", 0 if bank == 0 else -1)]
    if bank > 0:
        spr = spr[:, ::-1]          # right bank = H-flipped left bank
    blit(img, spr, 80 - 12, 124, SHIPS[player_kind])
    for (text, x, y) in hud:
        draw_text(img, text, x, y)
    return img

GANTRY_STATS = {"max_sprites": 0}

def draw_gantry(img, tr, camz, centre):
    """start/finish gantry: two pylons + chequered banner, built from 8x8
    sprites at the depth of the line. Hidden when nearer than GANTRY_MAXDY
    (it would be leaving the top of the screen and cost too many sprites)."""
    dz = (-camz) % tr["len"]
    if dz < zt[GANTRY_MAXDY] or dz > zt[4]:
        return 0
    dy = ZK // dz
    cx = 80 + centre[dy]
    half = hw[dy] + ((hw[dy] * WALL_K) >> 8)          # out to the wall tops
    by = HZ + dy - 1
    top = by - dy                                     # gantry 1 camera-height tall
    bh = max(2, dy // 6)                              # banner depth
    tiles_w = (2 * half + 7) // 8
    x0 = cx - tiles_w * 4
    n = 0
    # banner: chequer, 8px sprite columns
    for tx in range(tiles_w):
        for ty in range((bh + 7) // 8):
            n += 1
        for yy in range(bh):
            for xx in range(8):
                X, Y = x0 + tx * 8 + xx, top + yy
                if 0 <= X < W and 0 <= Y < H:
                    chk = ((xx * max(1, 8 // max(1, bh))) // 4 + yy // max(1, bh // 2 or 1)) & 1
                    img[Y, X] = (240, 240, 240) if chk else (20, 20, 20)
    # pylons
    pw = max(1, dy // 12)
    for side in (-1, 1):
        px0 = cx + side * half - (pw if side > 0 else 0)
        for yy in range(top, by + 1):
            for xx in range(pw):
                X = px0 + xx
                if 0 <= X < W and 0 <= yy < H:
                    img[yy, X] = (230, 200, 40)
        n += (by - top + 8) // 8
    GANTRY_STATS["max_sprites"] = max(GANTRY_STATS["max_sprites"], n)
    return n

def blit(img, spr, x0, y0, ship):
    col = {1: ship["dark"], 2: ship["body"], 3: ship["trim"]}
    h, w = spr.shape
    for y in range(h):
        for x in range(w):
            v = spr[y, x]
            X, Y = x0 + x, y0 + y
            if v and 0 <= X < W and 0 <= Y < H:
                img[Y, X] = col[v]

# tiny 3x5 font for the preview HUD only (the game uses its own 8x8 font)
F = {"0":"777575757","1":"262222227","2":"771747177"}
def draw_text(img, s, x, y):
    d = Image.fromarray(img)
    ImageDraw.Draw(d).text((x, y), s, fill=(255, 240, 120))
    img[:] = np.array(d)

# ---- a race: player autopilot + 2 CPU ships -------------------------
def race(ti, player_kind, frames, start=0):
    tr = TRACKS[ti]
    sky = make_sky(tr)
    camz, px, speed, sky_x = start, 0, 0, 0
    rivals = [[start + 120, -90, (player_kind + 1) % 3, 0],
              [start + 260,  80, (player_kind + 2) % 3, 0]]
    st = SHIPS[player_kind]["stats"]
    out = []
    for f in range(frames):
        s = seg_at(tr, camz)
        # autopilot: hold the inside line, lift off for sharp bends
        target = -s[1] * 12
        steer = max(-1, min(1, (target - px) // 24))
        speed = min(st["top"] - abs(s[1]) * 120, speed + st["acc"])
        px += steer * st["grip"] * 2
        px -= (s[1] * speed) >> 11                     # centrifugal drift
        px = max(-200, min(200, px))
        camz += speed >> 8
        sky_x = (sky_x + ((s[1] * speed) >> 10)) & 255
        for r in rivals:
            rs = seg_at(tr, r[0])
            r[3] = min(3400 - abs(rs[1]) * 140, r[3] + 22)
            r[0] += r[3] >> 8
            r[1] += (-rs[1] * 30 - r[1]) >> 4
        lap = camz // tr["len"] + 1
        t = f / 60
        hud = [("LAP %d/3" % lap, 4, 2), ("%02d:%04.1f" % (t // 60, t % 60), 104, 2),
               (tr["name"], 4, 140)]
        out.append(render(tr, sky, camz, px, sky_x,
                          [(r[0], r[1], r[2]) for r in rivals],
                          player_kind, steer, hud))
    return out

def save_gif(frames, path, scale=2, step=2):
    ims = [Image.fromarray(f).resize((W * scale, H * scale), Image.NEAREST)
           for f in frames[::step]]
    ims[0].save(path, save_all=True, append_images=ims[1:], duration=33, loop=0)

# ---- main ------------------------------------------------------------
if __name__ == "__main__":
    print("texture rows used: %d / 256  (open %d, tunnel %d, roof %d, blank 1)"
          % (TEX_ROWS, NF, NF, NR))
    print("road/roof texture tiles (dedup incl. flips): %d" % n_tex_tiles)
    print("tiles over 3 colours: %d   track+lip tiles fixed to fit palette 0: %d"
          % (bad_tiles, lip_fixes))
    print("colour sets used by tiles: %s" % sorted(
        [sorted(s) for s in pal_sets if s], key=len))
    print("ship sprite tiles (3 ships, 3 banks w/ flip, 4 LODs): %d" % ship_tiles)
    font, hud_extra, pads = 40, 12, 12
    total = n_tex_tiles + ship_tiles + font + hud_extra + pads
    print("tile budget: road %d + ships %d + font %d + HUD %d + pads/items %d = %d / 512"
          % (n_tex_tiles, ship_tiles, font, hud_extra, pads, total))

    # texture preview
    pv = np.zeros((256, 256, 3), np.uint8)
    demo = {TRANS: (40, 0, 40), GRND: (40, 90, 50), TRK: (110, 110, 140),
            WALL: (170, 170, 180), LIP: (230, 70, 50)}
    for k, v in demo.items():
        pv[tex == k] = v
    Image.fromarray(pv).resize((512, 512), Image.NEAREST).save(os.path.join(OUT, "texture.png"))

    # ship sheet
    sheet = np.zeros((3 * 20, 160, 3), np.uint8) + 40
    for k in range(3):
        x = 0
        for b in (-1, 0, 1):
            a = ship_art[k][("p", 0 if b == 0 else -1)]
            if b > 0: a = a[:, ::-1]
            for yy in range(a.shape[0]):
                for xx in range(a.shape[1]):
                    v = a[yy, xx]
                    if v:
                        sheet[k*20+2+yy, x+xx] = {1: SHIPS[k]["dark"], 2: SHIPS[k]["body"], 3: SHIPS[k]["trim"]}[v]
            x += 25
        x += 4
        for i in range(4):
            a = ship_art[k][("lod", i)]
            for yy in range(a.shape[0]):
                for xx in range(a.shape[1]):
                    v = a[yy, xx]
                    if v:
                        sheet[k*20+2+yy, x+xx] = {1: SHIPS[k]["dark"], 2: SHIPS[k]["body"], 3: SHIPS[k]["trim"]}[v]
            x += a.shape[1] + 3
    Image.fromarray(sheet).resize((sheet.shape[1] * 6, sheet.shape[0] * 6), Image.NEAREST).save(
        os.path.join(OUT, "ships.png"))

    for ti in range(3):
        fr = race(ti, ti, 600, start=-1200)
        save_gif(fr, os.path.join(OUT, "track%d.gif" % (ti + 1)))
        Image.fromarray(fr[300]).resize((480, 456), Image.NEAREST).save(
            os.path.join(OUT, "track%d.png" % (ti + 1)))
        print("  gantry sprites (max so far): %d" % GANTRY_STATS["max_sprites"])
        print("track %d %-16s lap length %5d units, %d segments" %
              (ti + 1, TRACKS[ti]["name"], TRACKS[ti]["len"], len(TRACKS[ti]["segs"])))

# ---- emit the C tables the game will use ------------------------------
def emit_tables(path):
    L = ["/* GENERATED by proto/proto.py - do not hand edit */",
         "#ifndef ROAD_TABLES_H", "#define ROAD_TABLES_H", '#include "ngpc.h"', "",
         "#define HZ        %d   /* horizon line */" % HZ,
         "#define NFLOOR    %d  /* floor lines, dy = 1..NFLOOR */" % NF,
         "#define ZK        %d" % ZK,
         "#define STRIPE_SH %d" % STRIPE_SH,
         "#define ZFAR      %d" % ZFAR, "",
         "/* depth of floor line dy (index 0 unused) */",
         "static const u16 z_of_dy[%d] = {" % (NF + 1)]
    for i in range(0, NF + 1, 10):
        L.append("  " + ", ".join(str(v) for v in zt[i:i+10]) + ",")
    L += ["};", "", "/* road half-width in px at floor line dy */",
          "static const u8 hw_of_dy[%d] = {" % (NF + 1)]
    for i in range(0, NF + 1, 20):
        L.append("  " + ", ".join(str(v) for v in hw[i:i+20]) + ",")
    L += ["};", "", "#endif", ""]
    open(path, "w").write("\n".join(L))

if __name__ == "__main__":
    emit_tables(os.path.join(OUT, "road_tables.h"))
    print("wrote out/road_tables.h")
