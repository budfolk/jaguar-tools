"""Reference model of the built-in 3D camera (lib/jc/camera.jc): the same integer steps as the
jc code (MAC chain sums of 16 x 16 products, 2.14 matrices, 20.12 camera space, fxmul/fxdiv rounding toward zero,
the outside codes, Sutherland-Hodgman clipping plane by plane, the depth key and the stable radix order) and the
polygon model of tools/polymodel.py for the quads. Independent of jagcc and jagrun.

render(img, W, H, cam, objects, focal, near=16, faces=512, verts=1024, light=(0, 11585, -11585), ambient=64)
cam = (x, y, z, yaw, pitch); objects = [(words, x, y, z, yaw)], words = the model data of tools/jagobj.py; yaw 256
marks a floor (cam_floor). textures = the words of a texture table (cam_textures), tw = its width in the declaration
(0: camera without textures, models are drawn in their colours).
Returns the number of polygons drawn.
"""
import math

from polymodel import draw, fxdiv, fxmul, s32

M32 = 0xFFFFFFFF


def lround(x):
    return int(math.copysign(math.floor(abs(x) + 0.5), x))


SIN = [lround(16384.0 * math.sin(6.283185307179586 * k / 256.0)) for k in range(256)]


def s16(x):
    x &= 0xFFFF
    return x - 0x10000 if x & 0x8000 else x


def imul16(a, b):
    return s16(a) * s16(b)


def mul16(a, b):
    return (a & 0xFFFF) * (b & 0xFFFF)


def mac(*p):
    return s32(sum(s16(p[i]) * s16(p[i + 1]) for i in range(0, len(p), 2)))


def render(img, W, H, cam, objects, focal, near=16, faces=512, verts=1024, light=(0, 11585, -11585), ambient=64,
           stats=None, textures=None, tw=0):
    table = pixels_of(textures) if textures and tw and textures[1] == tw else None
    levels = textures[0] if table else 0
    NEAR12 = near << 12
    GX = (W << 16) // focal
    GY = (H << 16) // focal
    RZ = focal << 16
    CX = (W // 2) << 16
    CY = (H // 2) << 16
    cx0, cy0, cz0, cyaw, pitch = cam
    cyaw &= 255
    pitch &= 255
    sy, cy = SIN[cyaw], SIN[(cyaw + 64) & 255]
    sp, cp = SIN[pitch], SIN[(pitch + 64) & 255]
    used = 0
    polys = []   # (corners [(x, y)], colour, key)
    keys = []
    for words, ox, oy, oz, w in objects:
        oyaw = w & 255   # w = 256: a floor (cam_floor), drawn before everything else
        nv, nf, r = words[0], words[1], words[2]
        dx, dy, dz = s32(ox - cx0), s32(oy - cy0), s32(oz - cz0)
        if not (abs(dx) + abs(dz) + r <= 32767 and abs(dy) + r <= 32767 and used + nv <= verts):
            continue
        tz = mac(imul16(cp, sy) >> 14, dx, sp, dy, imul16(cp, cy) >> 14, dz) >> 2
        if not s32(tz + (r << 12)) >= NEAR12:
            continue
        tx = mac(cy, dx, -sy, dz) >> 2
        ty = mac(-(imul16(sp, sy) >> 14), dx, cp, dy, -(imul16(sp, cy) >> 14), dz) >> 2
        a = (cyaw - oyaw) & 255
        sa, ca = SIN[a], SIN[(a + 64) & 255]
        m = [ca, -sa, -(imul16(sp, sa) >> 14), cp, -(imul16(sp, ca) >> 14), imul16(cp, sa) >> 14, sp,
             imul16(cp, ca) >> 14]
        so, co = SIN[oyaw], SIN[(oyaw + 64) & 255]
        e = (mac(co, -dx, -so, -dz) >> 14, -dy, mac(so, -dx, co, -dz) >> 14)
        lt = (mac(co, light[0], -so, light[2]) >> 14, light[1], mac(so, light[0], co, light[2]) >> 14)
        used += nv
        # corners
        vc = []
        for k in range(nv):
            vx, vy, vz = words[4 + 4 * k: 7 + 4 * k]
            x = s32((mac(m[0], vx, m[1], vz) >> 2) + tx)
            y = s32((mac(m[2], vx, m[3], vy, m[4], vz) >> 2) + ty)
            z = s32((mac(m[5], vx, m[6], vy, m[7], vz) >> 2) + tz)
            code = 0
            if s32(z - NEAR12) < 0:
                code = 1
            gx = fxmul(GX, z)
            if s32(gx - x) < 0:
                code |= 2
            if s32(gx + x) < 0:
                code |= 4
            gy = fxmul(GY, z)
            if s32(gy - y) < 0:
                code |= 8
            if s32(gy + y) < 0:
                code |= 16
            sx = sy_ = None
            if code == 0:
                rz = fxdiv(RZ, z)
                sx = s32(CX + fxmul(x, rz))
                sy_ = s32(CY - fxmul(y, rz))
            vc.append((x, y, z, sx, sy_, code))
        # faces
        fb = 4 + 4 * nv
        stride = 10 + words[3]
        lv = levels if words[3] else 0
        for k in range(nf):
            f = words[fb + stride * k: fb + stride * k + stride]
            if not (mac(f[6], e[0], f[7], e[1], f[8], e[2]) > f[9] and len(polys) < faces):
                continue
            n = f[0]
            cs = [vc[f[2 + j]] for j in range(n)]
            cor = cand = 0
            cand = 31
            for c in cs:
                cor |= c[5]
                cand &= c[5]
            if cand != 0:
                continue
            uv = [(((f[12 + j] >> 16) & 0xFFFF) << 8, (f[12 + j] & 0xFFFF) << 8) if lv else (0, 0) for j in range(n)]
            zmin = min(c[2] for c in cs)
            zmax = max(c[2] for c in cs)
            if stats is not None:
                stats["clipped"] = stats.get("clipped", 0) + (cor != 0)
                stats["near"] = stats.get("near", 0) + (cor & 1 != 0)
            if cor == 0:
                pts = [(c[3], c[4]) + uv[j] for j, c in enumerate(cs)]
            else:
                pts = clip([(c[0], c[1], c[2]) + uv[j] for j, c in enumerate(cs)], cor, NEAR12, GX, GY, RZ, CX, CY)
            dif = mac(f[6], lt[0], f[7], lt[1], f[8], lt[2]) >> 20
            dif = max(dif, 0)
            sh = ambient + (mul16(256 - ambient, dif) >> 8)
            col = f[1]
            cr = mul16((col >> 11) & 31, sh) >> 8
            cb = mul16((col >> 6) & 31, sh) >> 8
            cg = mul16(col & 63, sh) >> 8
            tex = None
            if lv and f[11] != 0:
                at = f[10] + max(((mul16(lv, sh) + 128) >> 8) - 1, 0) * f[11] * 8
                tex = table[at // 2: at // 2 + f[11] * 4]
                if stats is not None:
                    stats["textured"] = stats.get("textured", 0) + 1
            key = s32(zmin + zmax) >> 13
            key = max(0, min(32767, key))
            if w > 255:
                key = 32767
            keys.append(((32767 - key) << 16) | len(polys))
            polys.append((pts if len(pts) >= 3 else [], (cr << 11) | (cb << 6) | cg, tex))
    if stats is not None:
        stats.setdefault("clipped", 0)
        stats.setdefault("near", 0)
        stats.setdefault("textured", 0)
    order = sorted(keys, key=lambda e: (e >> 16) & 0x7FFF)
    drawn = 0
    for e in order:
        pts, col, tex = polys[e & 0xFFFF]
        nn = len(pts)
        k = 1
        while k + 1 < nn:
            c3 = pts[k + 2] if k + 2 < nn else pts[k + 1]
            q = [pts[0], pts[k], pts[k + 1], c3]
            if tex:
                draw(img, W, H, 16, q, "tex", tex=tex, tw=tw)
            else:
                draw(img, W, H, 16, q, "flat", col)
            k += 2
        drawn += nn >= 3
    return drawn


def pixels_of(words):
    """a texture table as 16-bit pixels"""
    return [p for w in words for p in ((w >> 16) & 0xFFFF, w & 0xFFFF)]


def clip(src, cor, NEAR12, GX, GY, RZ, CX, CY):
    bit = 1
    while bit < 32 and len(src) >= 3:
        if cor & bit:
            g, sel = (GY, 1) if bit >= 8 else (GX, 0)
            out = []
            nn = len(src)
            pa = None
            da = 0
            for j in range(nn + 1):
                pb = src[nn - 1] if j == 0 else src[j - 1]
                db = fxmul(g, pb[2])
                db = s32(db + pb[sel]) if bit & 20 else s32(db - pb[sel])
                if bit == 1:
                    db = s32(pb[2] - NEAR12)
                if j != 0:
                    if da >= 0:
                        out.append(pa)
                    if (da > 0 and db < 0) or (da < 0 and db > 0):
                        t = fxdiv(da, s32(da - db))
                        out.append(tuple(s32(pa[c] + fxmul(s32(pb[c] - pa[c]), t)) for c in range(5)))
                pa, da = pb, db
            src = out
        bit <<= 1
    pts = []
    for x, y, z, u, v in src:
        rz = fxdiv(RZ, z)
        pts.append((s32(CX + fxmul(x, rz)), s32(CY - fxmul(y, rz)), u, v))
    return pts
