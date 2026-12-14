"""Draws examples/scroll_level.png (the level of the scroll example, own graphics): python tests/scroll_level.py examples/scroll_level.png"""
import sys
sys.path.insert(0, "tools")
from jagimg import write_png
W, H, T = 1024, 240, 16
NONE = (0, 0, 0, 0)
def grass(x, y):   # top tile of the ground
    if y < 3: return (60 + 20 * ((x // 3) % 2), 180, 60, 255)
    if y < 5: return (40, 140 - 20 * ((x + y) % 2), 40, 255)
    return dirt(x, y)
def dirt(x, y):
    v = ((x * 7 + y * 13) % 37) < 5
    return (120 - 30 * v, 80 - 20 * v, 40, 255)
def brick(x, y):
    row = y // 8
    edge = y % 8 == 7 or (x + 8 * (row % 2)) % 16 == 15
    return (90, 90, 100, 255) if edge else (170, 70, 50, 255)
def stone(x, y):
    return (130 + 10 * ((x // 4 + y // 4) % 2), 130, 140, 255)
ground = [12 if (tx // 8) % 3 else 11 for tx in range(W // T)]   # ground height in tiles (row where grass is)
for tx in range(20, 24): ground[tx] = 15  # a gap
img = [[NONE] * W for _ in range(H)]
for x in range(W):
    tx = x // T
    g = ground[tx]
    for ty in range(g, 15):
        for y in range(T):
            img[ty * T + y][x] = grass(x % T, y) if ty == g else dirt(x, ty * T + y)
# floating brick platforms and stone pillars
for (px, py, n) in [(5, 7, 4), (14, 6, 3), (28, 8, 5), (40, 5, 3), (50, 7, 4), (58, 4, 2)]:
    for k in range(n):
        for y in range(T):
            for x in range(T):
                img[py * T + y][(px + k) * T + x] = brick(x, y)
for px in (9, 33, 45):
    for ty in range(8, ground[px]):
        for y in range(T):
            for x in range(4, 12):
                img[ty * T + y][px * T + x] = stone(x, y)
write_png(sys.argv[1], W, H, img)
