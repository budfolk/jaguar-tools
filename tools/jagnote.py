"""Music for jc: notes -> pitch steps and lengths for play(). Python 3 only.

Usage: python tools/jagnote.py TUNE.txt [--out FILE.jc] [--name NAME]
       python tools/jagnote.py --step NOTE BASE RATE [--mix RATE]      (one step, e.g. --step A4 C4 11025)

TUNE.txt, one thing per line, `#` at the start of a line is a comment:

  tempo 120                       quarter notes per minute
  mix 22050                       rate of `sound NAME: RATE ...` in the program (default 22050)
  fps 60                          how often the player is called per second (default 60)
  voice 0 base C4 rate 22050      starts voice 0: the note its sample sounds at (recorded pitch) and the sample's rate
  C4 E4 G4:2 - C5:4               notes: name, octave, :length in quarter notes (default 1, also 1/2 or 0.5); `-` is a
                                  pause; # or b after the name: F#4, Bb3. A4 is 440 Hz, C4 the middle C.

Output: for each voice `data NAME_vN: dram u32[...]`, two longwords per note: the pitch step in 16.16 (0 = pause) and the
length in player calls, with `const NAME_vN_len` (number of longwords). The file ends with a player to copy into the
program (as a comment).
"""
import argparse
import re
import sys
from fractions import Fraction
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from jagsnd import real_rate  # noqa: E402

SEMI = {"C": 0, "D": 2, "E": 4, "F": 5, "G": 7, "A": 9, "B": 11}


def midi(note):
    """Number of a note (A4 = 69)."""
    m = re.fullmatch(r"([A-Ga-g])(#|b)?(-?\d)", note)
    if not m:
        raise ValueError(f"not a note: {note!r} (C4, F#4, Bb3)")
    return 12 * (int(m.group(3)) + 1) + SEMI[m.group(1).upper()] + {"#": 1, "b": -1, None: 0}[m.group(2)]


def step(note, base, rate, mix):
    """16.16 pitch step that plays a sample recorded at note `base` with `rate` Hz as `note`."""
    return round(65536 * rate / real_rate(mix) * 2 ** ((midi(note) - midi(base)) / 12))


def parse(text):
    tempo, mix, fps, voices, cur = 120.0, 22050, 60.0, {}, None
    for no, line in enumerate(text.splitlines(), 1):
        f = line.split()
        if not f or f[0].startswith("#"):
            continue
        try:
            if f[0] == "tempo":
                tempo = float(f[1])
            elif f[0] == "mix":
                mix = int(f[1])
            elif f[0] == "fps":
                fps = float(f[1])
            elif f[0] == "voice":
                opt = dict(zip(f[2::2], f[3::2]))
                cur = voices.setdefault(int(f[1]), [])
                base, rate, beat = opt.get("base", "C4"), int(opt.get("rate", "22050")), Fraction(0)
                midi(base)
                end = sum(n for _, n in cur)
            else:
                if cur is None:
                    raise ValueError("notes before the first `voice`")
                for t in f:
                    name, _, ln = t.partition(":")
                    beat += Fraction(ln or "1")
                    # round the end of the note, not its length: voices stay together over the whole tune
                    stop = round(float(beat) * 60.0 / tempo * fps)
                    if stop > end:
                        cur.append((0 if name == "-" else step(name, base, rate, mix), stop - end))
                        end = stop
        except (ValueError, IndexError, ZeroDivisionError) as e:
            raise ValueError(f"line {no}: {e or 'incomplete'}") from None
    if not voices:
        raise ValueError("no `voice` line")
    return voices


PLAYER = """
// Player (copy into the program; here for voice 0 with the sample `beep`):
//
//   data note_pos: local u32[1];                     // longword of the next note
//   data note_left: local u32[1];                    // calls until then
//
//   gpu fn music() {                                 // call it once per pass of `frame`
//       if note_left[0] == 0 {
//           let i = note_pos[0];
//           let s = {name}_v{v}[i];
//           if s != 0 { play({v}, beep, beep_len, s, 160); } else { voice_off({v}); }
//           note_left[0] = {name}_v{v}[i + 1];
//           note_pos[0] = i + 2;
//           if i + 2 >= {name}_v{v}_len { note_pos[0] = 0; }      // and again from the start
//       }
//       note_left[0] -= 1;
//   }
"""


def main(argv=None):
    ap = argparse.ArgumentParser(description="notes -> pitch steps for jc")
    ap.add_argument("tune", nargs="?")
    ap.add_argument("--out")
    ap.add_argument("--name")
    ap.add_argument("--step", nargs=3, metavar=("NOTE", "BASE", "RATE"))
    ap.add_argument("--mix", type=int, default=22050)
    a = ap.parse_args(argv)
    try:
        if a.step:
            print(f"${step(a.step[0], a.step[1], int(a.step[2]), a.mix):X}")
            return
        if not a.tune:
            ap.error("TUNE.txt or --step")
        src = Path(a.tune)
        voices = parse(src.read_text(encoding="utf-8"))
    except (OSError, ValueError) as e:
        sys.exit(f"jagnote: {e}")
    name = a.name or re.sub(r"\W", "_", src.stem)
    out = Path(a.out) if a.out else src.with_suffix(".jc")
    L = [f"// {src.name}: notes as pitch step (16.16, 0 = pause) and length in calls; generated by jagnote.py"]
    for v, notes in sorted(voices.items()):
        flat = [x for n in notes for x in n]
        L += [f"const {name}_v{v}_len = {len(flat)};", f"data {name}_v{v}: dram u32[{len(flat)}] = {{"]
        for i in range(0, len(flat), 8):
            L.append("    " + ", ".join(f"${x:X}" if k % 2 == 0 else str(x) for k, x in enumerate(flat[i:i + 8])) + ",")
        L[-1] = L[-1].rstrip(",")
        L.append("};")
    first = min(voices)
    out.write_text("\n".join(L) + "\n" + PLAYER.replace("{name}", name).replace("{v}", str(first)), encoding="utf-8",
                   newline="\n")
    print(f"jagnote: {src.name} -> {out} (" + ", ".join(
        f"voice {v}: {len(n)} notes, {sum(x for _, x in n)} calls" for v, n in sorted(voices.items())) + ")")


if __name__ == "__main__":
    main()
