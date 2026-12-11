"""A bot that plays the game without a window, to see whether it still works.

python playtest.py [SECONDS]     (build first: python build.py)

It starts jagrun --agent: one command per line, one JSON answer per line (docs/agent.md in the jaguar-tools folder).
Each turn it reads the game's data from memory, decides, holds the joypad and lets the game run a few pictures.
Adapt `play` to your game: put what the bot must see into `data` (here `seen` and `stars` in game.jc).
Exit code 0 when the checks at the end hold.
"""
import json
import subprocess
import sys

from build import B, tool


class Jaguar:
    """One emulated Jaguar with the program running in it."""

    def __init__(self, cof):
        self.p = subprocess.Popen([tool("jagrun"), str(cof), "--agent"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.DEVNULL, text=True, encoding="utf-8")
        self.answer()

    def answer(self):
        line = self.p.stdout.readline()
        if not line:
            sys.exit("jagrun ended unexpectedly")
        a = json.loads(line)
        if not a["ok"]:
            sys.exit("jagrun: " + a["error"])
        return a

    def cmd(self, text):
        self.p.stdin.write(text + "\n")
        self.p.stdin.flush()
        return self.answer()

    def run(self, pictures, keys="none"):
        """Hold these keys ("left", "a+up", "none") and let the game run."""
        self.cmd("pad " + keys)
        self.cmd(f"run {pictures}")

    def ints(self, name, n):
        """The first n longwords of the data `name`, signed."""
        h = self.cmd(f"mem {name} {4 * n}")["hex"]
        v = [int(h[8 * i:8 * i + 8], 16) for i in range(n)]
        return [x - (1 << 32) if x >> 31 else x for x in v]

    def shot(self, file):
        self.cmd(f"shot {file}")

    def close(self):
        self.p.stdin.close()
        self.p.wait(10)


def play(jag, seconds):
    """Catch the star that is lowest but still above the ship. Returns the score."""
    jag.run(30)
    for _ in range(seconds * 60 // 4):
        ship = jag.ints("seen", 1)[0]
        s = jag.ints("stars", 18)                       # x, y, dy of the six stars
        stars = [(s[i + 1], s[i]) for i in range(0, 18, 3) if s[i + 1] < 208]
        x = max(stars)[1] if stars else 152
        jag.run(4, "left" if x < ship - 8 else "right" if x > ship + 8 else "none")
    return jag.ints("seen", 2)[1]


def main():
    seconds = int(sys.argv[1]) if len(sys.argv) > 1 else 20
    jag = Jaguar(B / "game.cof")
    score = play(jag, seconds)
    jag.shot(B / "playtest.png")
    jag.close()
    ok = score > 0
    print(f"{'ok' if ok else 'FAILED'}: score {score} after {seconds} seconds, picture {B / 'playtest.png'}")
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
