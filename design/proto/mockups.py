#!/usr/bin/env python3
"""mockups.py - 160x152 mock-ups of the menu screens, using proto.py's art.
Layout and flow only: the real game uses its own 8x8 font and tiles."""
import os
import numpy as np
from PIL import Image, ImageDraw
import proto as P

W, H = P.W, P.H
OUT = P.OUT
FG, DIM, HI = (255, 240, 120), (150, 150, 170), (255, 255, 255)

def base(track=0, camz=600):
    tr = P.TRACKS[track]
    img = P.render(tr, P.make_sky(tr), camz, 0, 0, [], 0, 0, [])
    return (img * 0.45).astype(np.uint8)          # dimmed attract-mode backdrop

def text(img, s, x, y, col=FG, centre=False):
    im = Image.fromarray(img)
    d = ImageDraw.Draw(im)
    if centre:
        w = d.textlength(s)
        x = int((W - w) / 2)
    d.text((x, y), s, fill=col)
    img[:] = np.array(im)

def bar(img, x, y, frac, col):
    img[y:y+4, x:x+50] = (40, 40, 60)
    img[y:y+4, x:x+int(50 * frac)] = col

def ship(img, kind, bank, x, y):
    a = P.ship_art[kind][("p", 0 if bank == 0 else -1)]
    if bank > 0:
        a = a[:, ::-1]
    P.blit(img, a, x, y, P.SHIPS[kind])

def title():
    img = base(0, 900)
    img[30:58, :] = (10, 10, 30)
    text(img, "WIPEOUT POCKET", 0, 36, HI, True)
    for i, (s, sel) in enumerate((("START", 1), ("RECORDS", 0), ("PASSWORD", 0))):
        text(img, ("> " if sel else "  ") + s, 52, 76 + i * 14, FG if sel else DIM)
    text(img, "SO NOT KANSAI", 0, 138, DIM, True)
    return img

def ship_select(k=2):
    img = np.full((H, W, 3), (8, 8, 24), np.uint8)
    text(img, "SELECT SHIP", 0, 4, HI, True)
    for i in range(3):
        x = 12 + i * 50
        ship(img, i, 0 if i != k else -1, x, 28)
        if i == k:
            img[24:26, x - 4:x + 28] = FG
            img[46:48, x - 4:x + 28] = FG
    s = P.SHIPS[k]
    text(img, "< " + s["name"] + " >", 0, 56, FG, True)
    st = s["stats"]
    rows = (("SPEED", (st["top"] - 3300) / 800), ("THRUST", st["acc"] / 36),
            ("GRIP", st["grip"] / 13))
    for i, (n, f) in enumerate(rows):
        text(img, n, 30, 78 + i * 14, DIM)
        bar(img, 80, 82 + i * 14, f, s["trim"])
    text(img, "A: GO    B: BACK", 0, 134, DIM, True)
    return img

def track_select(t=1, unlocked=2):
    tr = P.TRACKS[t]
    img = base(t, 2000)
    text(img, "SELECT TRACK", 0, 4, HI, True)
    text(img, "< " + tr["name"] + " >", 0, 60, FG, True)
    for i in range(3):
        x = 56 + i * 18
        img[80:90, x:x + 12] = (240, 240, 120) if i < unlocked else (60, 60, 70)
        if i == t:
            img[92:94, x:x + 12] = HI
    text(img, "TRACK %d/3" % (t + 1), 0, 98, DIM, True)
    text(img, "BEST 01:02.35  KITSUNE", 0, 116, DIM, True)
    text(img, "A: RACE   B: BACK", 0, 134, DIM, True)
    return img

def records():
    img = np.full((H, W, 3), (8, 8, 24), np.uint8)
    text(img, "< HAKONE PASS >", 0, 4, HI, True)
    rows = (("1", "ABC", "01:02.35", 2), ("2", "SMX", "01:04.10", 0),
            ("3", "CPU", "01:05.92", 1), ("4", "---", "--:--.--", 0),
            ("5", "---", "--:--.--", 0))
    for i, (n, ini, t, k) in enumerate(rows):
        col = FG if i == 0 else DIM
        text(img, "%s  %s  %s" % (n, ini, t), 18, 24 + i * 14, col)
        if ini != "---":
            a = P.ship_art[k][("lod", 2)]
            P.blit(img, a, 128, 27 + i * 14, P.SHIPS[k])
    text(img, "BEST LAP  ABC  00:20.11", 0, 100, DIM, True)
    text(img, "A: QR OF FASTEST RUN", 0, 122, FG, True)
    text(img, "B: BACK", 0, 136, DIM, True)
    return img

def results():
    img = base(0, 300)
    text(img, "RACE OVER", 0, 6, HI, True)
    for i, (pos, name, t) in enumerate((("1ST", "TENGU (YOU)", "01:02.35"),
                                         ("2ND", "KITSUNE", "01:03.01"),
                                         ("3RD", "TANUKI", "01:04.77"))):
        text(img, "%s %-11s %s" % (pos, name, t), 8, 26 + i * 13, FG if i == 0 else DIM)
    text(img, "NEW RECORD!  ENTER: A B C", 0, 74, HI, True)
    text(img, "UNLOCKED: OSAKA BAY NIGHT", 0, 92, FG, True)
    text(img, "PASSWORD  K7TQ", 0, 106, DIM, True)
    text(img, "> RETRY   TRACKS   RECORDS", 0, 132, FG, True)
    return img

if __name__ == "__main__":
    shots = [title(), ship_select(), track_select(), results(), records()]
    row = np.concatenate([np.pad(s, ((2, 2), (2, 2), (0, 0))) for s in shots], axis=1)
    Image.fromarray(row).resize((row.shape[1] * 2, row.shape[0] * 2), Image.NEAREST).save(
        os.path.join(OUT, "screens.png"))
    print("wrote out/screens.png")
