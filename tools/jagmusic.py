"""Music for the jc music player on Jerry (`sound NAME: RATE voices N music M;`): converts a song in the text format
below (.jmt) or a ProTracker module (.mod, 4 to 8 channels) into a jc data table that `music_play(NAME)` plays.

Usage: python tools/jagmusic.py SONG.jmt|SONG.mod [-o OUT.jc] [--name NAME] [--rate 22050] [--block 64]
       python tools/jagmusic.py SONG... --wav OUT.wav [--seconds S]   a WAV from the model of Jerry's player

  --rate     the rate of the `sound` declaration (the table holds steps for the real rate, e.g. 21867.5 for 22050)
  --block    its block (default 64); only for --wav
  --name     the name of the table (default: the file name)
  --wav      writes what the jc player will play, sample for sample (the same model tools/musiccheck.py compares with
             jagrun's output), to listen before building

The song table (dram u32): [0] start of the events in longwords, [1] number of instruments, from [2] four longwords
per instrument (offset of its 8-bit samples from the start of the table in bytes, length << 16, loop start << 16,
flags: bit 0 loop, bit 1 eight bit), then the events, then the samples (four per longword, unsigned, $80 silence).
An event is a longword with its kind in the top byte and the voice in bits 0..3:
  0 WAIT n ticks      1 NOTE (instrument << 16 | volume << 8 | voice), then the step 16.16
  2 VOL (volume << 8 | voice)   3 OFF voice   4 TEMPO (samples per tick x 256)   5 END (loop target or $FFFFFF)
  6 PITCH voice, then the step  7 NOTE from a sample offset: like 1, then step and offset << 16

The text format (.jmt), one statement per line, # at the start of a line or after a space starts a comment (C#4
is a note):

  tempo 120                    beats per minute
  rows 4                       rows per beat (default 4)
  ticks 6                      ticks per row (default 6): envelopes and slides change once per tick
  instrument NAME WAVE [key=value ...]
      WAVE: square, saw, triangle, sine (a looped cycle of 64 samples, any pitch), noise, kick, snare, hat (one-shot
      drums made here); keys: vol=0..255 (default 200), duty=0.1..0.9 (square), attack= decay= release= in ms,
      sustain=0..255 (level after decay; default vol), len= ms (drums and noise, default 200)
  pattern NAME
      one line per row, voices separated by |; a cell is `---` (nothing), `C-4 NAME [vNNN]` (note, instrument, volume
      0..255), `off` (release), `vNNN` (volume only); `.` alone is the same as `---`
  end
  song NAME NAME ...           the order of the patterns
  loop NAME                    after the end, go on at the first NAME in the song (without: play once)

Notes: C-4 is middle C (261.6 Hz), A-4 440 Hz; sharps as C#4. Everything here is made from scratch: no samples of
other songs are needed.
"""
import argparse
import math
import random
import re
import struct
import sys
import wave
from pathlib import Path

CLK = 26590906.0
PAL_AMIGA = 7093789.2
NOTES = {"C": 0, "D": 2, "E": 4, "F": 5, "G": 7, "A": 9, "B": 11}


def real_rate(rate):
    sclk = int(round(CLK / (64.0 * rate))) - 1
    return CLK / (64.0 * (sclk + 1))


def note_freq(name):
    m = re.match(r"^([A-Ga-g])([-#b]?)(\d)$", name)
    if not m:
        raise ValueError(f"not a note: {name}")
    n = NOTES[m.group(1).upper()] + {"-": 0, "": 0, "#": 1, "b": -1}[m.group(2)]
    midi = 12 * (int(m.group(3)) + 1) + n
    return 440.0 * 2 ** ((midi - 69) / 12.0)


class Err(Exception):
    pass


# ------------------------------------------------------------------------------------------------ events

class Song:
    """instruments (8-bit samples) and an event stream; writes the jc table"""

    def __init__(self, rate):
        self.rate = rate
        self.inst = []      # dict(name, data(bytes unsigned), loop, loop_start, base)
        self.ev = []        # longwords
        self.loop_at = None
        self.notes = []

    def add_inst(self, name, data, loop=False, loop_start=0):
        self.inst.append({"name": name, "data": bytes(data), "loop": loop, "loop_start": loop_start})
        return len(self.inst) - 1

    def wait(self, n):
        while n > 0:
            k = min(n, 0xFFFFFF)
            if self.ev and (self.ev[-1] >> 24) == 0 and not self._pinned and (self.ev[-1] & 0xFFFFFF) + k <= 0xFFFFFF:
                self.ev[-1] += k
            else:
                self.ev.append(k)
            self._pinned = False
            n -= k

    _pinned = False

    def mark(self):
        """index of the next event (a loop target); a WAIT after it is not merged into the one before"""
        self._pinned = True
        return len(self.ev)

    def note(self, ch, inst, vol, step, offset=0):
        vol = max(0, min(255, int(vol)))
        if offset:
            self.ev += [(7 << 24) | (inst << 16) | (vol << 8) | ch, int(step) & 0xFFFFFFFF, (offset << 16) & 0xFFFFFFFF]
        else:
            self.ev += [(1 << 24) | (inst << 16) | (vol << 8) | ch, int(step) & 0xFFFFFFFF]
        self._pinned = False

    def vol(self, ch, vol):
        self.ev.append((2 << 24) | (max(0, min(255, int(vol))) << 8) | ch)
        self._pinned = False

    def off(self, ch):
        self.ev.append((3 << 24) | ch)
        self._pinned = False

    def tempo(self, samples_per_tick):
        self.ev.append((4 << 24) | max(1, min(0xFFFFFF, int(round(samples_per_tick * 256)))))
        self._pinned = False

    def pitch(self, ch, step):
        self.ev += [(6 << 24) | ch, int(step) & 0xFFFFFFFF]
        self._pinned = False

    def end(self, loop_index=None):
        """END; loop_index is an event index (mark()), table() writes it as a longword index into the whole table,
        which is what Jerry's player and the model jump to"""
        self.loop_at = loop_index
        self.ev.append((5 << 24) | 0xFFFFFF)

    def table(self):
        head = 2 + 4 * len(self.inst)
        start = head
        off = (start + len(self.ev)) * 4
        words = [start, len(self.inst)]
        blobs = []
        for it in self.inst:
            d = it["data"]
            n = len(d)
            pad = d + bytes([0x80]) * (-n % 4)
            words += [off, n << 16, (it["loop_start"] << 16) if it["loop"] else 0, (1 if it["loop"] else 0) | 2]
            blobs.append(pad)
            off += len(pad)
        ev = list(self.ev)
        if self.loop_at is not None:
            ev[-1] = (5 << 24) | (start + self.loop_at)   # absolute (start of the events + event index)
        words += ev
        for b in blobs:
            words += [int.from_bytes(b[i:i + 4], "big") for i in range(0, len(b), 4)]
        return words

    def jc(self, name, src):
        w = self.table()
        lines = [f"// generated by tools/jagmusic.py from {src}: {len(self.inst)} instruments, {len(self.ev)} event "
                 f"longwords, {len(w) * 4} bytes; steps for {self.rate:.1f} Hz",
                 f"data {name}: dram u32[{len(w)}] = {{"]
        for i in range(0, len(w), 8):
            lines.append("    " + ", ".join(f"${x:08X}" for x in w[i:i + 8]) + ("," if i + 8 < len(w) else ""))
        lines.append("};")
        return "\n".join(lines) + "\n"


# ------------------------------------------------------------------------------------------------ synth (.jmt)

WAVES = ("square", "saw", "triangle", "sine")
DRUMS = ("noise", "kick", "snare", "hat")
CYCLE = 64


def u8(x):
    return max(0, min(255, int(round(x * 127.0)) + 128))


def make_wave(kind, duty, rnd, rate, ms):
    if kind in WAVES:
        out = []
        for i in range(CYCLE):
            ph = i / CYCLE
            if kind == "square":
                v = 1.0 if ph < duty else -1.0
            elif kind == "saw":
                v = 2.0 * ph - 1.0
            elif kind == "triangle":
                v = 4.0 * ph - 1.0 if ph < 0.5 else 3.0 - 4.0 * ph
            else:
                v = math.sin(2 * math.pi * ph)
            out.append(u8(v * 0.9))
        return out, True
    n = max(16, int(rate * ms / 1000.0))
    out = []
    if kind == "noise" or kind == "hat":
        lp = 0.0
        for i in range(n):
            r = rnd.uniform(-1, 1)
            if kind == "hat":  # brighter: high pass
                v, lp = r - lp, r
            else:
                v = r
            out.append(u8(v * 0.8 * (1 - i / n) ** 2))
    elif kind == "kick":
        ph = 0.0
        for i in range(n):
            t = i / rate
            f = 50 + 110 * math.exp(-t * 30)
            ph += f / rate
            out.append(u8(math.sin(2 * math.pi * ph) * 0.95 * math.exp(-t * 9)))
    elif kind == "snare":
        ph = 0.0
        for i in range(n):
            t = i / rate
            ph += 190 / rate
            v = 0.45 * math.sin(2 * math.pi * ph) * math.exp(-t * 25) + 0.6 * rnd.uniform(-1, 1) * math.exp(-t * 14)
            out.append(u8(v))
    return out, False


def read_jmt(path, rate):
    rnd = random.Random(1)
    rr = real_rate(rate)
    song = Song(rr)
    tempo, rows_per_beat, ticks = 120.0, 4, 6
    insts = {}
    patterns = {}
    order = []
    loop = None
    cur = None
    for no, raw in enumerate(Path(path).read_text(encoding="utf-8").split("\n"), 1):
        line = re.sub(r"(^|\s)#.*", "", raw).rstrip()   # # after a space or at the start (C#4 is a note)
        if not line.strip():
            continue
        if cur is not None:
            if line.strip() == "end":
                cur = None
                continue
            patterns[cur].append((no, [c.strip() for c in line.split("|")]))
            continue
        w = line.split()
        k = w[0]
        try:
            if k == "tempo":
                tempo = float(w[1])
            elif k == "rows":
                rows_per_beat = int(w[1])
            elif k == "ticks":
                ticks = int(w[1])
            elif k == "instrument":
                name, kind = w[1], w[2]
                kv = dict(x.split("=", 1) for x in w[3:])
                if kind not in WAVES + DRUMS:
                    raise Err(f"unknown wave {kind}")
                data, lp = make_wave(kind, float(kv.get("duty", 0.5)), rnd, rr, float(kv.get("len", 200)))
                idx = song.add_inst(name, data, loop=lp)
                vol = float(kv.get("vol", 200))
                insts[name] = {"idx": idx, "kind": kind, "vol": vol, "attack": float(kv.get("attack", 0)),
                               "decay": float(kv.get("decay", 0)), "sustain": float(kv.get("sustain", vol)),
                               "release": float(kv.get("release", 0)), "loop": lp}
            elif k == "pattern":
                cur = w[1]
                patterns[cur] = []
            elif k == "song":
                order = w[1:]
            elif k == "loop":
                loop = w[1]
            elif k == "title":
                pass
            else:
                raise Err(f"unknown statement {k}")
        except (IndexError, ValueError, Err) as e:
            raise Err(f"{path}:{no}: {e}")
    if not order:
        raise Err(f"{path}: no song line")
    for p in order:
        if p not in patterns:
            raise Err(f"{path}: pattern {p} not defined")
    nch = max(len(r) for p in order for _, r in patterns[p])
    if nch > 16:
        raise Err("at most 16 voices")
    tick_s = 60.0 / (tempo * rows_per_beat * ticks)
    song.tempo(tick_s * rr)
    tick_ms = tick_s * 1000.0
    # per voice: instrument, env phase, level, time in phase (ms), cell volume
    st = [None] * nch
    loop_index = None

    def env_level(s):
        it = s["it"]
        peak = it["vol"] * s["cv"] / 255.0
        sus = it["sustain"] * s["cv"] / 255.0
        t = s["t"]
        if s["rel"] is not None:
            r = it["release"]
            lv = s["rel_from"] * (1 - (t - s["rel"]) / r) if r > 0 else 0.0
            return max(0.0, lv)
        if it["attack"] > 0 and t < it["attack"]:
            return peak * t / it["attack"]
        t2 = t - it["attack"]
        if it["decay"] > 0 and t2 < it["decay"]:
            return peak + (sus - peak) * t2 / it["decay"]
        return sus if it["decay"] > 0 or it["attack"] > 0 or it["sustain"] != it["vol"] else peak

    for pi, pname in enumerate(order):
        if loop is not None and pname == loop and loop_index is None:
            loop_index = song.mark()
        for no, cells in patterns[pname]:
            for tk in range(ticks):
                for ch in range(nch):
                    cell = cells[ch] if ch < len(cells) else "---"
                    s = st[ch]
                    if tk == 0 and cell not in ("---", ".", ""):
                        parts = cell.split()
                        if parts[0] == "off":
                            if s:
                                if s["it"]["release"] > 0:
                                    s["rel_from"] = s["lv"]
                                    s["rel"] = s["t"]
                                else:
                                    song.off(ch)
                                    st[ch] = None
                                    continue
                        elif parts[0].startswith("v") and len(parts) == 1:
                            if s:
                                s["cv"] = float(parts[0][1:])
                        else:
                            if len(parts) < 2 or parts[1] not in insts:
                                raise Err(f"{path}:{no}: voice {ch + 1}: `{cell}`: note and instrument expected")
                            it = insts[parts[1]]
                            cv = float(parts[2][1:]) if len(parts) > 2 and parts[2].startswith("v") else 255.0
                            f = note_freq(parts[0])
                            if it["loop"]:
                                step = f * CYCLE / rr * 65536
                            else:
                                step = f / note_freq("C-4") * 65536  # drums: C-4 plays them as made
                            s = st[ch] = {"it": it, "t": 0.0, "cv": cv, "rel": None, "lv": None}
                            lv = env_level(s)
                            s["lv"] = lv
                            song.note(ch, it["idx"], lv, step)
                            continue
                    if s is None:
                        continue
                    lv = env_level(s)
                    if s["rel"] is not None and lv <= 0:
                        song.off(ch)
                        st[ch] = None
                        continue
                    if int(lv) != int(s["lv"]):
                        song.vol(ch, lv)
                        s["lv"] = lv
                for ch in range(nch):
                    if st[ch] is not None:
                        st[ch]["t"] += tick_ms
                song.wait(1)
    song.end(loop_index)
    return song


# ------------------------------------------------------------------------------------------------ ProTracker (.mod)

PERIODS = [856, 808, 762, 720, 678, 640, 604, 570, 538, 508, 480, 453,
           428, 404, 381, 360, 339, 320, 302, 285, 269, 254, 240, 226,
           214, 202, 190, 180, 170, 160, 151, 143, 135, 127, 120, 113]
SINE = [0, 24, 49, 74, 97, 120, 141, 161, 180, 197, 212, 224, 235, 244, 250, 253,
        255, 253, 250, 244, 235, 224, 212, 197, 180, 161, 141, 120, 97, 74, 49, 24]


def finetuned(period, ft):
    if ft == 0 or period == 0:
        return period
    return int(round(period * 2 ** (-ft / (12.0 * 8))))


def read_mod(path, rate):
    b = Path(path).read_bytes()
    if len(b) < 1084:
        raise Err(f"{path}: too short for a module")
    tag = b[1080:1084].decode("latin-1")
    m = re.match(r"^(\d)CHN$", tag)
    if tag in ("M.K.", "M!K!", "FLT4", "4CHN"):
        nch = 4
    elif m:
        nch = int(m.group(1))
    elif tag in ("FLT8", "OCTA", "CD81"):
        nch = 8
    else:
        raise Err(f"{path}: not a 31-sample ProTracker module (tag {tag!r})")
    rr = real_rate(rate)
    song = Song(rr)
    samples = []
    for i in range(31):
        h = b[20 + 30 * i:50 + 30 * i]
        ln = struct.unpack(">H", h[22:24])[0] * 2
        ft = h[24] & 15
        ft = ft - 16 if ft > 7 else ft
        vol = min(64, h[25])
        ls = struct.unpack(">H", h[26:28])[0] * 2
        ll = struct.unpack(">H", h[28:30])[0] * 2
        samples.append({"len": ln, "ft": ft, "vol": vol, "ls": ls, "ll": ll})
    songlen = b[950]
    orders = list(b[952:952 + 128])[:songlen]
    npat = max(b[952:952 + 128]) + 1
    pos = 1084
    pats = []
    for p in range(npat):
        rows = []
        for r in range(64):
            row = []
            for c in range(nch):
                x = b[pos:pos + 4]
                pos += 4
                row.append(((x[0] & 0xF0) | (x[2] >> 4), ((x[0] & 15) << 8) | x[1], x[2] & 15, x[3]))
            rows.append(row)
        pats.append(rows)
    inst_of = {}
    for i, s in enumerate(samples):
        d = b[pos:pos + s["len"]]
        pos += s["len"]
        if not s["len"]:
            continue
        data = [((x + 128) & 255) for x in d]
        loop = s["ll"] > 2
        if loop:
            data = data[:s["ls"] + s["ll"]]
        inst_of[i + 1] = song.add_inst(f"sample{i + 1}", data, loop=loop, loop_start=s["ls"] if loop else 0)
    notes = set()

    def step_of(period):
        return PAL_AMIGA / (2.0 * max(period, 1)) / rr * 65536 if period else 0

    speed, bpm = 6, 125
    song.tempo(2.5 / bpm * rr)
    ch = [{"smp": 0, "per": 0, "vol": 0, "target": 0, "pspeed": 0, "vpos": 0, "vspeed": 0, "vdepth": 0,
           "out_per": None, "out_vol": None, "on": False, "loop_row": 0, "loop_cnt": 0, "offset": 0}
          for _ in range(nch)]
    visited = {}
    o, r = 0, 0
    loop_index = None
    guard = 0
    while o < len(orders):
        key = (o, r)
        if key in visited:
            loop_index = visited[key]
            break
        visited[key] = song.mark()
        guard += 1
        if guard > 100000:
            break
        row = pats[orders[o]][r]
        nxt_o, nxt_r = o, r + 1
        jump = False
        pdelay = 0
        for c, (sm, per, fx, par) in enumerate(row):
            if fx == 0xF and par:
                if par < 32:
                    speed = par
                else:
                    bpm = par
                    song.tempo(2.5 / bpm * rr)
        for tk in range(speed):
            for c, (sm, per, fx, par) in enumerate(row):
                s = ch[c]
                x, y = par >> 4, par & 15
                trig = False
                if tk == 0:
                    if sm:
                        s["smp"] = sm
                        s["vol"] = samples[sm - 1]["vol"]
                    if per:
                        ft = samples[s["smp"] - 1]["ft"] if s["smp"] else 0
                        p = finetuned(per, ft)
                        if fx == 3 or fx == 5:
                            s["target"] = p
                        elif not (fx == 0xE and x == 0xD and y):
                            s["per"] = p
                            trig = True
                    if fx == 0xC:
                        s["vol"] = min(64, par)
                    elif fx == 0x9:
                        if par:
                            s["offset"] = par * 256
                    elif fx == 0xB:
                        nxt_o, nxt_r, jump = par, 0, True
                    elif fx == 0xD:
                        if not jump:
                            nxt_o = o + 1
                        nxt_r, jump = x * 10 + y, True
                    elif fx == 0xE:
                        if x == 1:
                            s["per"] = max(113, s["per"] - y)
                        elif x == 2:
                            s["per"] = min(856, s["per"] + y)
                        elif x == 0xA:
                            s["vol"] = min(64, s["vol"] + y)
                        elif x == 0xB:
                            s["vol"] = max(0, s["vol"] - y)
                        elif x == 6:
                            if y == 0:
                                s["loop_row"] = r
                            else:
                                if s["loop_cnt"] == 0:
                                    s["loop_cnt"] = y
                                else:
                                    s["loop_cnt"] -= 1
                                if s["loop_cnt"]:
                                    nxt_o, nxt_r, jump = o, s["loop_row"], True
                                    visited = {k: v for k, v in visited.items() if k[0] != o}
                        elif x == 0xE:
                            pdelay = y
                    if fx == 3 and par:
                        s["pspeed"] = par
                    if fx == 4:
                        if x:
                            s["vspeed"] = x
                        if y:
                            s["vdepth"] = y
                    if fx not in (0, 1, 2, 3, 4, 5, 6, 0xA, 0x9, 0xB, 0xC, 0xD, 0xE, 0xF) or (fx == 0xE and x not in (
                            1, 2, 6, 0xA, 0xB, 0xC, 0xD, 0xE)):
                        notes.add(f"effect {fx:X}{par:02X} not supported (ignored)")
                else:
                    if fx == 1:
                        s["per"] = max(113, s["per"] - par)
                    elif fx == 2:
                        s["per"] = min(856, s["per"] + par)
                    elif fx in (3, 5):
                        if s["target"]:
                            sp = s["pspeed"]
                            if s["per"] < s["target"]:
                                s["per"] = min(s["target"], s["per"] + sp)
                            elif s["per"] > s["target"]:
                                s["per"] = max(s["target"], s["per"] - sp)
                    elif fx in (4, 6):
                        s["vpos"] = (s["vpos"] + s["vspeed"]) & 63
                    if fx in (0xA, 5, 6):
                        if x:
                            s["vol"] = min(64, s["vol"] + x)
                        else:
                            s["vol"] = max(0, s["vol"] - y)
                if fx == 0xE and x == 0xC and tk == y:
                    s["vol"] = 0
                if fx == 0xE and x == 0xD and y and tk == y and per:
                    s["per"] = finetuned(per, samples[s["smp"] - 1]["ft"] if s["smp"] else 0)
                    trig = True
                if fx == 0xE and x == 9 and y and tk and tk % y == 0:
                    trig = True
                # what the voice plays this tick
                p = s["per"]
                if fx == 0 and par:
                    k = (0, x, y)[tk % 3]
                    if k:
                        p = int(round(p / 2 ** (k / 12.0)))
                if fx in (4, 6):
                    d = SINE[s["vpos"] & 31] * s["vdepth"] // 128
                    p = p + (d if s["vpos"] < 32 else -d)
                v = s["vol"] * 255 // 64
                if trig and s["smp"] and s["smp"] in inst_of:
                    off = s["offset"] if fx == 9 else 0
                    song.note(c, inst_of[s["smp"]], v, step_of(p), off)
                    s["out_per"], s["out_vol"], s["on"] = p, v, True
                    continue
                if not s["on"]:
                    continue
                if p != s["out_per"]:
                    song.pitch(c, step_of(p))
                    s["out_per"] = p
                if v != s["out_vol"]:
                    song.vol(c, v)
                    s["out_vol"] = v
            song.wait(1)
        if pdelay:
            song.wait(pdelay * speed)
        o, r = nxt_o, nxt_r
        if r >= 64:
            o, r = o + 1, 0
    if loop_index is None and o >= len(orders):
        restart = b[951]
        if restart < len(orders) and (restart, 0) in visited and restart != 127:
            loop_index = visited[(restart, 0)]
    song.end(loop_index)
    song.loop_rows = len(visited)
    song.notes = sorted(notes)
    return song


# ------------------------------------------------------------------------------------------------ model of the player

def imul16(a, b):
    a &= 0xFFFF
    b &= 0xFFFF
    a -= (a >> 15) << 16
    b -= (b >> 15) << 16
    return a * b


class Player:
    """Jerry's player and mixer as jagcc writes them (front.cpp music_lib, sound_lib), block by block"""

    def __init__(self, table, voices, music, block, base=0):
        self.w = table
        self.base = base
        self.B = block
        self.V = voices
        self.M = music
        self.vs = [[0] * 8 for _ in range(voices)]
        self.ms = [0] * (8 + music)
        self.tempo = 256
        self.master = 256
        self.loop = 1
        self.playing = False
        self.trace = None   # list: indices of the events read (tests)

    def byte_at(self, addr):
        a = addr - self.base
        return (self.w[a >> 2] >> (24 - 8 * (a & 3))) & 255

    def play(self):
        self.ms[1] = 1
        self.hush()
        self.ms[2] = self.w[0]
        self.ms[3] = 0
        self.ms[4] = 0
        self.ms[6] = self.master
        self.playing = True
        self.tick()

    def hush(self):
        for v in range(self.M):
            self.vs[v][3] = 0

    def tick(self):
        if self.ms[3]:
            self.ms[3] -= 1
            return
        w = self.w
        i = self.ms[2]
        while True:
            if self.trace is not None:
                self.trace.append(i)
            x = w[i]
            tag, chn = x >> 24, x & 15
            v = self.vs[chn] if chn < len(self.vs) else [0] * 8
            if tag == 0:
                self.ms[3] = (x & 0xFFFFFF) - 1
                i += 1
                break
            if tag in (1, 7):
                ins = 2 + (((x >> 16) & 255) << 2)
                vol = (x >> 8) & 255
                self.ms[8 + chn] = vol
                v[0] = self.base + w[ins]
                v[2] = w[i + 1]
                v[3] = w[ins + 1]
                v[5] = w[ins + 2]
                v[6] = w[ins + 3]
                v[4] = (vol * self.ms[6]) >> 8
                if tag == 7:
                    v[1] = w[i + 2]
                    i += 3
                else:
                    v[1] = 0
                    i += 2
            elif tag == 2:
                vol = (x >> 8) & 255
                self.ms[8 + chn] = vol
                v[4] = (vol * self.ms[6]) >> 8
                i += 1
            elif tag == 3:
                v[3] = 0
                i += 1
            elif tag == 4:
                self.ms[5] = x & 0xFFFFFF
                i += 1
            elif tag == 6:
                v[2] = w[i + 1]
                i += 2
            elif tag == 5:
                lp = x & 0xFFFFFF
                if lp != 0xFFFFFF and self.loop:
                    i = lp
                else:
                    self.ms[1] = 0
                    self.hush()
                    self.playing = False
                    break
            else:
                i += 1
        self.ms[2] = i

    def seq(self):
        if not self.ms[1]:
            return
        if self.master != self.ms[6]:
            self.ms[6] = self.master
            for v in range(self.M):
                self.vs[v][4] = (self.ms[8 + v] * self.master) >> 8
        self.ms[4] += self.tempo * self.B
        while self.ms[1] and self.ms[4] >= self.ms[5]:
            self.ms[4] -= self.ms[5]
            self.tick()

    def block(self):
        self.seq()
        acc = [0] * self.B
        for x in self.vs:
            pos, e = x[1], x[3]
            if pos >= e:
                continue
            st, vol, fl = x[2], x[4], x[6]
            k = 0
            while k < self.B:
                n = (e - pos + st - 1) // st if st else self.B
                n = min(n, self.B - k)
                for _ in range(n):
                    if fl & 2:
                        b = self.byte_at(x[0] + (pos >> 16))
                        acc[k] += imul16((b - 128) << 8, vol) >> 8
                    else:
                        acc[k] += 0
                    pos = (pos + st) & 0xFFFFFFFF
                    k += 1
                if pos >= e:
                    if not (fl & 1):
                        k = self.B
                    else:
                        pos = pos - e + x[5]
            x[1] = pos
        return [max(-32768, min(32767, a)) for a in acc]


def write_wav(path, samples, rate):
    with wave.open(str(path), "wb") as f:
        f.setnchannels(1)
        f.setsampwidth(2)
        f.setframerate(int(round(rate)))
        f.writeframes(struct.pack(f"<{len(samples)}h", *samples))


def main():
    ap = argparse.ArgumentParser(description="Song (.jmt) or module (.mod) to a jc table for the music player")
    ap.add_argument("src")
    ap.add_argument("-o", "--out")
    ap.add_argument("--name")
    ap.add_argument("--rate", type=int, default=22050)
    ap.add_argument("--block", type=int, default=64)
    ap.add_argument("--wav")
    ap.add_argument("--seconds", type=float, default=20.0)
    a = ap.parse_args()
    src = Path(a.src)
    try:
        song = read_mod(src, a.rate) if src.suffix.lower() == ".mod" else read_jmt(src, a.rate)
    except Err as e:
        sys.exit(f"jagmusic: {e}")
    name = a.name or re.sub(r"\W", "_", src.stem)
    for n in song.notes:
        print(f"jagmusic: {n}")
    if a.wav:
        nvo = max((x & 15) for x in song.ev if (x >> 24) in (1, 7)) + 1 if song.ev else 1
        p = Player(song.table(), nvo, nvo, a.block)
        p.play()
        out = []
        for _ in range(int(a.seconds * song.rate / a.block)):
            out += p.block()
            if not p.playing and not any(v[1] < v[3] for v in p.vs):
                break
        write_wav(a.wav, out, song.rate)
        print(f"jagmusic: {a.wav}: {len(out) / song.rate:.1f} s")
    text = song.jc(name, src.name)
    out = Path(a.out) if a.out else src.with_name(src.stem + "_music.jc")
    if a.out or not a.wav:
        out.write_text(text, encoding="utf-8", newline="\n")
        print(f"jagmusic: {out}: {name}, {len(song.inst)} instruments, {len(song.table()) * 4} bytes")


if __name__ == "__main__":
    main()
