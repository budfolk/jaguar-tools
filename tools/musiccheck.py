"""Music player acceptance: builds a small jc program that plays examples/music_data.jc (the table jagmusic.py makes
from examples/music_song.jmt) with tempo, volume and stop commands from Tom, runs it in jagrun with --wav and compares
the output sample by sample with the model of Jerry's player and mixer in tools/jagmusic.py (it finds the block in
which each command took effect). It also checks that jagmusic.py still makes the same table from the song.

Usage: python tools/musiccheck.py [--work DIR]        jagrun from $JAGRUN, bin/ beside tools/ or build/release
       python tools/musiccheck.py DATA.jc OUT.wav      only compare an existing WAV
"""
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import wave
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from jagmusic import Player, read_jmt, read_mod  # noqa: E402

HERE = Path(__file__).resolve().parent
EX = HERE.parent / "examples"
PROGRAM = """// written by tools/musiccheck.py: the example song, then faster, at half volume, stopped
import "music_data.jc";

sound snd: 22050 voices 4 music 4;

gpu fn wait_blocks(n: u32) {
    let t = snd_blocks[0];
    while snd_blocks[0] - t < n { }
}

gpu fn main() -> u32 {
    music_play(tune);
    wait_blocks(2000);
    music_tempo(320);
    wait_blocks(1500);
    music_volume(128);
    wait_blocks(1000);
    music_stop();
    wait_blocks(100);
    return music_playing();
}
"""


MOD_PROGRAM = """// written by tools/musiccheck.py: a module made by musiccheck.py, converted by jagmusic.py
import "mod_data.jc";

sound snd: 22050 voices 4 music 4;

gpu fn main() -> u32 {
    music_play(tune);
    let t = snd_blocks[0];
    while snd_blocks[0] - t < 4000 { }
    return music_playing();
}
"""


def make_mod():
    """a small 4-channel ProTracker module made here: a square and a ramp sample, notes and the common effects
    (arpeggio 0, slides 1 2, tone portamento 3, vibrato 4, offset 9, volume slide A, volume C, speed and tempo F,
    pattern break D, loop to the start)"""
    sq = bytes([0x50] * 16 + [0xB0] * 16) * 4
    ramp = bytes([(i * 4 - 128) & 255 for i in range(64)]) * 2
    h = bytearray(b"musiccheck".ljust(20, b"\0"))
    for i, (d, lp) in enumerate([(sq, True), (ramp, False)] + [(b"", False)] * 29):
        h += b"".ljust(22, b"\0") + struct.pack(">HBBHH", len(d) // 2, 0, 48 if d else 0, 0, len(d) // 2 if lp else 1)
    h += bytes([2, 0]) + bytes([0, 1] + [0] * 126) + b"M.K."
    per = [428, 381, 339, 320, 285, 254, 226, 214]

    def cell(s, p, fx, par):
        return bytes([(s & 0xF0) | (p >> 8), p & 255, ((s & 15) << 4) | fx, par])
    pats = []
    for pn in range(2):
        rows = []
        for r in range(64):
            c = [cell(0, 0, 0, 0)] * 4
            if r == 0 and pn == 0:
                c[3] = cell(0, 0, 0xF, 5)
                c[2] = cell(0, 0, 0xF, 140)
            if r % 4 == 0:
                c[0] = cell(1, per[(r // 4) % 8], 0, 0x37 if r % 16 == 0 else 0)
            if r % 8 == 2:
                c[1] = cell(2, per[(r // 8 + pn) % 8] * 2, 0x9, 1) if r % 16 == 2 else cell(2, per[(r // 8) % 8] * 2, 0xC, 40)
            if r % 16 == 6:
                c[1] = cell(0, 0, 0xA, 0x03)
            if r == 8:
                c[2] = cell(1, 856, 0, 0)
            if r == 12:
                c[2] = cell(0, 428, 3, 8)
            if r == 24:
                c[2] = cell(0, 0, 4, 0x48)
            if r == 32:
                c[2] = cell(0, 0, 1, 3)
            if r == 36:
                c[2] = cell(0, 0, 2, 2)
            if pn == 1 and r == 40:
                c[3] = cell(0, 0, 0xD, 0)
            rows.append(b"".join(c))
        pats.append(b"".join(rows))
    return bytes(h) + b"".join(pats) + sq + ramp


def _mod_file(work):
    work.mkdir(parents=True, exist_ok=True)
    mod = work / "check.mod"
    mod.write_bytes(make_mod())
    return mod


def find_jagrun():
    for c in [os.environ.get("JAGRUN"), HERE.parent / "bin" / "jagrun.exe", HERE.parent / "bin" / "jagrun",
              HERE.parent / "build" / "release" / "jagrun.exe", HERE.parent / "build" / "release" / "jagrun"]:
        if c and Path(c).exists():
            return Path(c)
    sys.exit("musiccheck: jagrun not found (set JAGRUN)")


def build_and_run(work):
    data = EX / "music_data.jc"
    made = read_jmt(EX / "music_song.jmt", 22050).jc("tune", "music_song.jmt")
    if made != data.read_text(encoding="utf-8"):
        sys.exit("musiccheck: examples/music_data.jc differs from what jagmusic.py makes of examples/music_song.jmt")
    print("table: jagmusic.py makes examples/music_data.jc again byte for byte")
    work.mkdir(parents=True, exist_ok=True)
    shutil.copy2(data, work / "music_data.jc")
    (work / "music_check.jc").write_text(PROGRAM, encoding="utf-8", newline="\n")
    r = subprocess.run([sys.executable, str(HERE / "jcbuild.py"), str(work / "music_check.jc")], capture_output=True,
                       text=True)
    if r.returncode:
        sys.exit("musiccheck: build failed\n" + r.stdout + r.stderr)
    for line in r.stdout.splitlines():
        if line.startswith(("Sound", "Music")):
            print(line)
    wav = work / "music_check.wav"
    r = subprocess.run([str(find_jagrun()), str(work / "build" / "music_check.cof"), "--frames", "1500", "--wav",
                        str(wav)], capture_output=True, text=True)
    if r.returncode or not wav.exists():
        sys.exit("musiccheck: jagrun failed\n" + r.stdout + r.stderr)
    return data, wav


def check_sharp(work):
    """`C#4` is a note, `#` after a space a comment (a song with both in one line)"""
    work.mkdir(parents=True, exist_ok=True)
    src = work / "sharp.jmt"
    src.write_text("tempo 120  # beats\ninstrument lead square vol=90\npattern a\n  C#4 lead  # a comment\n  ---\nend\n"
                   "song a\n", encoding="utf-8")
    song = read_jmt(src, 22050)
    notes = [song.ev[i + 1] for i, x in enumerate(song.ev) if x >> 24 == 1]
    want = int(277.1826 * 64 / song.rate * 65536)
    if len(notes) != 1 or abs(notes[0] - want) > 64:
        sys.exit(f"sharp.jmt: C#4 not read as a note ({notes}, expected about {want})")
    print("sharp.jmt: C#4 is a note, # after a space a comment")


def check_loop(name, song):
    """a song with `loop`, played by the model past its end twice: the END must jump to the loop target as a longword
    index into the table (behind the instruments), and what follows must be the same events as the first time"""
    w = song.table()
    start = w[0]
    end = next(i for i in range(start, len(w)) if w[i] >> 24 == 5 and (i - start) == len(song.ev) - 1)
    target = w[end] & 0xFFFFFF
    if target == 0xFFFFFF:
        sys.exit(f"{name}: the song has no loop")
    if not start <= target < end:
        sys.exit(f"{name}: loop target {target} is not an event (events {start}..{end})")
    p = Player(w, 4, 4, B)
    p.trace = []
    p.play()
    while p.trace.count(end) < 2 and p.playing and len(p.trace) < 2000000:
        p.block()
    if p.trace.count(end) < 2:
        sys.exit(f"{name}: the model did not reach the end of the song twice")
    k = p.trace.index(end)
    after = p.trace[k + 1:]
    first = p.trace[p.trace.index(target):k + 1]
    if after[:len(first)] != first:
        sys.exit(f"{name}: after the loop the player reads other events than the first time")
    print(f"{name}: loop jumps to longword {target} (event {target - start}), {len(first)} events repeat")


def check_mod(work):
    """the converter path: a module to a table, played on jagrun against the model"""
    work.mkdir(parents=True, exist_ok=True)
    mod = work / "check.mod"
    mod.write_bytes(make_mod())
    song = read_mod(mod, 22050)
    (work / "mod_data.jc").write_text(song.jc("tune", "check.mod"), encoding="utf-8", newline="\n")
    (work / "mod_check.jc").write_text(MOD_PROGRAM, encoding="utf-8", newline="\n")
    r = subprocess.run([sys.executable, str(HERE / "jcbuild.py"), str(work / "mod_check.jc")], capture_output=True,
                       text=True)
    if r.returncode:
        sys.exit("musiccheck: module build failed\n" + r.stdout + r.stderr)
    wav = work / "mod_check.wav"
    r = subprocess.run([str(find_jagrun()), str(work / "build" / "mod_check.cof"), "--frames", "700", "--wav",
                        str(wav)], capture_output=True, text=True)
    if r.returncode or not wav.exists():
        sys.exit("musiccheck: jagrun failed on the module\n" + r.stdout + r.stderr)
    w = wave.open(str(wav))
    n = w.getnframes()
    s = struct.unpack("<%dh" % (2 * n), w.readframes(n))[0::2]
    first = next(i for i, v in enumerate(s) if v)
    got = list(s[first:])
    nb = len(got) // B - 1
    p = Player(song.table(), 4, 4, B)
    p.play()
    out = []
    for b in range(nb):
        if b == 0:
            seq = p.seq
            p.seq = lambda: None
            p.ms[4] += p.tempo * B
            while p.ms[1] and p.ms[4] >= p.ms[5]:
                p.ms[4] -= p.ms[5]
                p.tick()
            out += p.block()
            p.seq = seq
        else:
            out += p.block()
    bad = next((i for i in range(nb * B) if out[i] != got[i]), None)
    if bad is not None:
        sys.exit(f"module: model and jagrun differ at sample {bad} (block {bad // B})")
    print(f"module: {len(song.ev)} event longwords (the module ends after {song.loop_rows} rows and loops), all {nb * B} samples equal "
          f"to the model ({nb * B / 21867.5:.1f} s)")

B = 64


def table(src):
    m = re.search(r"data \w+: dram u32\[\d+\] = \{(.*?)\};", src, re.S)
    return [int(x.strip().replace("$", "0x"), 0) for x in m.group(1).replace("\n", " ").split(",")]


def main():
    args = sys.argv[1:]
    if len(args) == 2 and not args[0].startswith("-"):
        data, wav = Path(args[0]), Path(args[1])
    else:
        work = Path(args[1]) if len(args) == 2 and args[0] == "--work" else Path(tempfile.mkdtemp(prefix="musiccheck"))
        check_sharp(work)
        check_loop("music_song.jmt", read_jmt(EX / "music_song.jmt", 22050))
        check_loop("module", read_mod(_mod_file(work), 22050))
        check_mod(work)
        data, wav = build_and_run(work)
    tab = table(data.read_text(encoding="utf-8"))
    w = wave.open(str(wav))
    n = w.getnframes()
    s = struct.unpack("<%dh" % (2 * n), w.readframes(n))
    L, R = s[0::2], s[1::2]
    if L != R:
        sys.exit("left and right differ")
    first = next(i for i, v in enumerate(L) if v)
    got = list(L[first:])
    total = len(got) // B

    def run(cmds, upto):
        """cmds: (block, kind, value); the music starts in block 0"""
        p = Player(tab, 4, 4, B)
        out = []
        for b in range(upto):
            for cb, kind, val in cmds:
                if cb == b:
                    if kind == "play":
                        p.play_pending = True
                    elif kind == "tempo":
                        p.tempo = val
                    elif kind == "vol":
                        p.master = val
                    elif kind == "stop":
                        p.ms[1] = 0
                        p.hush()
            if b == 0:
                p.ms[0] = 1
                p.play()
                p.ms[4] = 0
                # the first block: seq() after play() adds one block to the tick counter as well
                p.ms[4] += p.tempo * B
                while p.ms[1] and p.ms[4] >= p.ms[5]:
                    p.ms[4] -= p.ms[5]
                    p.tick()
                out += mix_only(p)
            else:
                out += p.block()
        return out

    def mix_only(p):
        seq = p.seq
        p.seq = lambda: None
        r = p.block()
        p.seq = seq
        return r

    cmds = []
    done = 0

    def ok(c, upto):
        m = run(c, upto)
        return m[:upto * B] == got[:upto * B]

    # the end of the song-only part: search the block of each command
    for kind, val, near in (("tempo", 320, 2000), ("vol", 128, 3500), ("stop", 0, 4500)):
        hit = None
        for cb in range(near - 6, near + 7):
            c2 = cmds + [(cb, kind, val)]
            if ok(c2, min(cb + 300, total)):
                hit = cb
                break
        if hit is None:
            m = run(cmds, near)
            bad = next((i for i in range(min(len(m), len(got))) if m[i] != got[i]), None)
            sys.exit(f"{kind}: no block matches (model and jagrun first differ at sample {bad}, block {bad // B if bad is not None else '-'})")
        cmds.append((hit, kind, val))
        print(f"{kind} {val}: block {hit}")
    if not ok(cmds, total):
        sys.exit("after stop: samples differ")
    print(f"all {total * B} samples equal to the model ({total} blocks, {total * B / 21867.5:.1f} s)")


if __name__ == "__main__":
    main()
