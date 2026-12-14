"""Reference model of the built-in polygons (lib/jc/poly.jc): the same integer steps as the
jc code (16.16, fxmul/fxdiv rounding toward zero, centre rule) and the blitter's span rules as measured on
hardware (fill, Gouraud with saturation, texture in pixel mode). Independent of jagcc's simulator and of jagrun, so a test
that agrees in all three is checked three times.

draw(img, W, H, depth, verts, kind, colour=0, tex=None, tw=0): img is a list of W*H pixels (row by row),
verts a list of (x, y, a, b) in 16.16, kind 'flat', 'gouraud' or 'tex'.
"""
M32 = 0xFFFFFFFF


def s32(x):
    x &= M32
    return x - (1 << 32) if x & 0x80000000 else x


def fxmul(a, b):
    p = s32(a) * s32(b)
    q = abs(p) >> 16
    return s32(-q if p < 0 else q)


def fxdiv(a, b):
    a, b = s32(a), s32(b)
    q = ((abs(a) << 16) // abs(b)) & M32
    if (a ^ b) < 0:
        q = -q
    return s32(q)


def cen(v):  # row or pixel whose centre is the first one at or after v: (v + $7FFF) >> 16
    return s32(v + 0x7FFF) >> 16


def edge(v, p, q, row, kind):
    xp, yp, ap, bp = v[p]
    xq, yq, aq, bq = v[q]
    h = s32(yq - yp)
    e = {"end": cen(yq)}
    pre = s32((row << 16) + 0x8000 - yp)
    if h >= 0x10000:
        e["dx"] = fxdiv(xq - xp, h)
        e["x"] = s32(xp + fxmul(e["dx"], pre))
        e["da"] = e["db"] = 0
        e["a"] = e["b"] = 0
        if kind != 0:
            e["da"] = fxdiv(aq - ap, h)
            e["a"] = s32(ap + fxmul(e["da"], pre))
        if kind == 2:
            e["db"] = fxdiv(bq - bp, h)
            e["b"] = s32(bp + fxmul(e["db"], pre))
    else:
        e["dx"] = e["da"] = e["db"] = 0
        t = fxdiv(pre, h) if h > 0 else 0
        e["x"] = s32(xp + fxmul(xq - xp, t))
        e["a"] = e["b"] = 0
        if kind != 0:
            e["a"] = s32(ap + fxmul(aq - ap, t))
        if kind == 2:
            e["b"] = s32(bp + fxmul(bq - bp, t))
    return e


def spans(verts, W, H, kind):
    """Yields (row, x, n, a0, da, b0, db) exactly as poly.jc computes them."""
    n = len(verts)
    top = bot = 0
    for k in range(1, n):
        if verts[k][1] < verts[top][1]:
            top = k
        if verts[k][1] > verts[bot][1]:
            bot = k
    row = max(cen(verts[top][1]), 0)
    last = min(cen(verts[bot][1]), H)
    ia = ib = top
    ea = {"end": row}
    eb = {"end": row}
    while row < last:
        while ea["end"] <= row:
            j = ia + 1 if ia + 1 != n else 0
            ea = edge(verts, ia, j, row, kind)
            ia = j
        while eb["end"] <= row:
            j = ib - 1 if ib != 0 else n - 1
            eb = edge(verts, ib, j, row, kind)
            ib = j
        l, r = (eb, ea) if ea["x"] > eb["x"] else (ea, eb)
        xl, xr = max(cen(l["x"]), 0), min(cen(r["x"]), W)
        if xl < xr:
            if kind == 0:
                yield row, xl, xr - xl, 0, 0, 0, 0
            else:
                w = s32(r["x"] - l["x"])
                pre = s32((xl << 16) + 0x8000 - l["x"])
                da = db = 0
                if w >= 0x10000:
                    da = fxdiv(r["a"] - l["a"], w)
                    if kind == 2:
                        db = fxdiv(r["b"] - l["b"], w)
                a0 = s32(l["a"] + fxmul(da, pre))
                b0 = s32(l["b"] + fxmul(db, pre)) if kind == 2 else 0
                a0, b0 = clampv(a0, kind), clampv(b0, kind)
                cnt, off = xr - xl, xl & 3
                if kind == 1 and off and cnt + off > 4 and not 0 <= s32(a0 - off * da) <= 0xFFFFFF:
                    # poly.jc: lane 0 of blit_gouraud (a - (x & 3) * da) would saturate: head up to the phrase, then rest
                    head = 4 - off
                    yield row, xl, head, a0, da, 0, 0
                    yield row, xl + head, cnt - head, max(s32(a0 + head * da), 0), da, 0, 0
                else:
                    yield row, xl, cnt, a0, da, b0, db
        for e in (ea, eb):
            e["x"] = s32(e["x"] + e["dx"])
            e["a"] = s32(e["a"] + e["da"])
            e["b"] = s32(e["b"] + e["db"])
        row += 1


def clampv(v, kind):  # poly.jc: start values below 0 count as 0 (blitter lanes are unsigned), Gouraud at most 255.x
    if v < 0:
        return 0
    if kind == 1 and v > 0xFFFFFF:
        return 0xFFFFFF
    return v


KINDS = {"flat": 0, "gouraud": 1, "tex": 2}


def draw(img, W, H, depth, verts, kind, colour=0, tex=None, tw=0):
    k = KINDS[kind]
    mask = (1 << depth) - 1 if depth < 32 else M32
    for row, x, n, a0, da, b0, db in spans(verts, W, H, k):
        for i in range(n):
            if k == 0:
                px = colour & mask
            elif k == 1:
                iv = s32(a0 + i * da) >> 16
                px = (colour & 0xFF00) | max(0, min(255, iv))
            else:
                u, v = s32(a0 + i * da), s32(b0 + i * db)
                px = tex[(v >> 16) * tw + (u >> 16)]
            img[row * W + x + i] = px


def stats(verts, W, H, kind):
    rows = pix = 0
    for row, x, n, *_ in spans(verts, W, H, KINDS[kind]):
        rows += 1
        pix += n
    return rows, pix
