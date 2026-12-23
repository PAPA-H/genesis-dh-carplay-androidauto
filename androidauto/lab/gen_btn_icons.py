# -*- coding: utf-8 -*-
# PC-side tool (Python 3 + Pillow): draws the three status bar icons and prints them as
# 4-bit alpha masks (one hex digit per pixel) for BTN_ICONS in dh-ui.py / im-ui.py.
import math, sys
from PIL import Image, ImageDraw, ImageChops, ImageFilter
IW, IH, S = 56, 50, 16

def canvas():
    im = Image.new('L', (IW * S, IH * S), 0)
    return im, ImageDraw.Draw(im)

def stroke(d, pts, w, fill=255):
    p = [(x * S, y * S) for x, y in pts]
    d.line(p, fill=fill, width=int(w * S), joint='curve')
    r = w * S / 2.0
    for x, y in p:
        d.ellipse((x - r, y - r, x + r, y + r), fill=fill)

def rpoly(d, pts, r, fill=255):
    # filled polygon with rounded corners (outer size grows by r)
    d.polygon([(x * S, y * S) for x, y in pts], fill=fill)
    stroke(d, list(pts) + [pts[0]], 2 * r, fill)

def arc(d, cx, cy, r, a0, a1, w):
    n = 90
    stroke(d, [(cx + r * math.cos(math.radians(a0 + (a1 - a0) * i / n)),
                cy + r * math.sin(math.radians(a0 + (a1 - a0) * i / n))) for i in range(n + 1)], w)

def carplay():
    # open ring with a play arrow coming out of it
    im, d = canvas()
    arc(d, 25.5, 25, 18.5, 48, 312, 6.0)
    tri = [(24.5, 17.2), (24.5, 32.8), (43.5, 25)]
    rpoly(d, tri, 5.2, 0)
    rpoly(d, tri, 2.6, 255)
    return im

def android_auto():
    # rounded "A" navigation arrow: two legs and a small wedge between them
    im, d = canvas()
    stroke(d, [(11, 41), (28, 8.5), (45, 41)], 8.4)
    rpoly(d, [(28, 29.5), (21.5, 41.5), (34.5, 41.5)], 5.0, 0)
    rpoly(d, [(28, 31.0), (22.8, 41.6), (33.2, 41.6)], 2.6, 255)
    return im

def mirror():
    # phone handing its picture over to a wide screen
    im, d = canvas()
    b = lambda x0, y0, x1, y1, r, f: d.rounded_rectangle((x0 * S, y0 * S, x1 * S, y1 * S), r * S, fill=f)
    b(15, 6, 53, 34, 3.5, 255); b(18.5, 9.5, 49.5, 30.5, 1.2, 0)
    b(28, 33, 40, 38, 0.5, 255); b(24, 37, 44, 40.5, 1.5, 255)
    b(1, 14, 23, 47, 5, 0)
    b(3, 16, 21, 45, 3.5, 255); b(6, 20, 18, 39.5, 0.8, 0)
    d.ellipse((10.6 * S, 40.6 * S, 13.4 * S, 43.4 * S), fill=0)
    stroke(d, [(27, 20), (39, 20)], 3.2); stroke(d, [(34.5, 15), (39.8, 20), (34.5, 25)], 3.2)
    return im

ICONS = (('cp', carplay), ('aa', android_auto), ('im', mirror))

def rows(fn):
    im = fn().resize((IW, IH), Image.BOX)
    px = im.load()
    return [''.join('%x' % ((px[x, y] * 15 + 127) // 255) for x in range(IW)) for y in range(IH)]

if __name__ == '__main__':
    want = sys.argv[1:] or [k for k, _ in ICONS]
    for k, fn in ICONS:
        if k in want:
            print("    '%s': (" % k)
            for r in rows(fn):
                print("        '%s'" % r)
            print("    ),")
