"""Import an existing Jaguar project (Makefile or build script with rmac, rln, gcc) into the Jaguar tools: no rewrite,
only the build moves over. Called as `python tools/jagnew.py --import FOLDER` or `python tools/jagimport.py FOLDER`.

Usage: python tools/jagimport.py FOLDER [--target T] [--var NAME=VALUE ...] [--arg A] [--ref-tools DIR]
                                 [--frames N] [--no-run]

  FOLDER        the project: a Makefile (GNU make), else build.bat / build.sh / build.ps1 / make.bat ...
  --target T    the make target or script argument to import (default: the default goal, no script argument)
  --var N=V     a make variable or environment variable the build needs (e.g. --var BJL_ROOT=../..)
  --arg A       first argument of a build script (e.g. --arg cart for "build.bat cart")
  --ref-tools D folder with the old rmac / rln / gcc for the byte comparison (default: the tools the build names,
                the project's own toolchain folders, the PATH)
  --frames N    fields for the emulator checks (default 300)
  --no-run      no emulator run (no profile, no audit)

What it does:
  1. reads the build (make with variables, conditionals, includes, pattern rules, target variables; .bat, .sh, .ps1
     scripts, also when a make rule calls one) and lists every command of the target in order;
  2. maps rmac -> jagasm, rln -> jaglink (same command lines), C compilers -> jagc (or gcc for files jagc cannot
     take), cat / cp / bzcat / truncate -> Python; the rest is reported;
  3. writes FOLDER/jagbuild.py (+ jagbuild.bat, jagbuild.sh): `python jagbuild.py [build|run|cart|test|compare]`;
  4. keeps the files the build would overwrite in FOLDER/jagbuild/shipped, builds with the old tools when they are
     there (FOLDER/jagbuild/ref), builds with the Jaguar tools and compares the outputs byte by byte;
  5. writes FOLDER/IMPORT.md: floating point in C, hardware traps (jagasm, b13scan, jagrun --audit), GPU/DSP code
     larger than the local RAM, what the Jaguar tools cannot do, and the 68000 functions that cost the most time
     (jagrun --profile) as candidates for jc on Tom.
"""
import argparse
import bz2
import fnmatch
import glob
import pprint
import os
import re
import shlex
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent  # jaguar-tools folder (or the compiler folder of the sources)

ASM_NAMES = {"rmac", "mac", "smac", "madmac", "jagasm"}
LINK_NAMES = {"rln", "aln", "sln", "jaglink"}
CC_RE = re.compile(r"^(m68k[-\w]*-)?(gcc|cc|clang|vc|vbcc[\w]*)(-[\d.]+)?$")
KNOWN_OTHER = {
    "lyxass": "lyxass (JRISC assembler with its own syntax): jagasm reads rmac syntax only; translate the source "
              "to rmac syntax, or build its output once with lyxass: the import then uses that file as it is",
    "tjass": "tjass (JRISC assembler with its own syntax): jagasm reads rmac syntax only",
    "jagcrypt": "jagcrypt (encrypted boot code); for a signed cartridge use jagcart --boot or tools/cofcart.py",
    "as": "GNU as: jagasm reads rmac syntax", "ld": "GNU ld: jaglink links BSD a.out objects",
    "objcopy": "objcopy", "upx": "upx", "lz4": "lz4 packer", "zx0": "zx0 packer", "exomizer": "exomizer packer",
}
LAUNCH = {"jcp", "jaggd", "bigpemu", "virtualjaguar", "jagemu", "jagrun", "wait", "start", "prlexec", "wine"}
FILEOPS = {"cat", "cp", "copy", "mv", "move", "bzcat", "truncate", "mkdir", "md", "rm", "del", "erase", "rmdir",
           "echo", "true", ":", "touch", "type"}


class ImportError_(Exception):
    pass


# ------------------------------------------------------------------------------------------------ GNU make (subset)

class Make:
    """Reads a GNU makefile into variables and rules and lists the commands of a goal as `make -B -n` would."""

    def __init__(self, path, overrides, env):
        self.dir = Path(path).parent
        self.vars = {}          # name -> (flavor 'r'|'s', value, origin)
        self.rules = []         # dict(targets, prereqs, recipe, pattern, double, tvars)
        self.tvars = {}         # target -> list of (name, op, value)
        self.phony = set()
        self.oneshell = False
        self.notes = []
        self.default_goal = None
        for k, v in env.items():
            self.vars[k] = ("s", v, "environment")
        for k, v in overrides.items():
            self.vars[k] = ("s", v, "command line")
        self.overrides = set(overrides)
        self.read(Path(path))

    # ---- expansion
    def get(self, name, local=None):
        if local and name in local:
            return local[name]
        v = self.vars.get(name)
        if v is None:
            return ""
        return self.expand(v[1], local) if v[0] == "r" else v[1]

    def expand(self, s, local=None):
        out = []
        i = 0
        while i < len(s):
            c = s[i]
            if c != "$":
                out.append(c)
                i += 1
                continue
            if i + 1 >= len(s):
                break
            n = s[i + 1]
            if n == "$":
                out.append("$")
                i += 2
            elif n in "({":
                close = ")" if n == "(" else "}"
                depth, j = 1, i + 2
                while j < len(s) and depth:
                    if s[j] == n:
                        depth += 1
                    elif s[j] == close:
                        depth -= 1
                    j += 1
                out.append(self.ref(s[i + 2:j - 1], local))
                i = j
            else:
                out.append(self.get(n, local))
                i += 2
        return "".join(out)

    def ref(self, body, local):
        m = re.match(r"^([\w.-]+)\s+(.*)$", body, re.S)
        if m and m.group(1) in FUNCS:
            return FUNCS[m.group(1)](self, m.group(2), local)
        name = self.expand(body, local) if "$" in body else body
        sub = re.match(r"^([^:=]+):(.*)=(.*)$", name)
        if sub:  # $(VAR:a=b) and $(VAR:%.c=%.o)
            words = self.get(sub.group(1), local).split()
            a, b = sub.group(2), sub.group(3)
            if "%" not in a:
                a, b = "%" + a, "%" + b
            return " ".join(patsubst(a, b, w) for w in words)
        if name in ("@D", "@F", "<D", "<F", "^D", "^F", "*D", "*F") and local:
            base = local.get(name[0], "")
            parts = base.split()
            if name[1] == "D":
                return " ".join(os.path.dirname(p) or "." for p in parts)
            return " ".join(os.path.basename(p) for p in parts)
        return self.get(name, local)

    # ---- reading
    def read(self, path):
        try:
            text = path.read_text(encoding="utf-8", errors="replace")
        except OSError as e:
            raise ImportError_(f"cannot read {path}: {e}")
        lines = text.replace("\r\n", "\n").split("\n")
        joined = []
        buf = ""
        for ln in lines:
            if ln.endswith("\\") and not ln.endswith("\\\\"):
                buf += ln[:-1] + " "
                continue
            joined.append(buf + ln)
            buf = ""
        if buf:
            joined.append(buf)
        cond = []          # stack of [active, taken]
        rule = None
        define = None
        for raw in joined:
            if define is not None:
                if raw.strip() == "endef":
                    if all(c[0] for c in cond):
                        self.vars[define] = ("r", "\n".join(dbuf), "file")
                    define = None
                else:
                    dbuf.append(raw)
                continue
            if raw.startswith("\t") and rule is not None:
                if all(c[0] for c in cond):
                    rule["recipe"].append(raw[1:])
                continue
            line = strip_comment(raw)
            st = line.strip()
            if not st:
                continue
            w = st.split(None, 1)
            kw = w[0]
            if kw in ("ifeq", "ifneq", "ifdef", "ifndef"):
                active = all(c[0] for c in cond)
                val = self.cond(kw, w[1] if len(w) > 1 else "") if active else False
                cond.append([active and val, val])
                continue
            if kw == "else":
                if not cond:
                    raise ImportError_(f"{path}: else without if")
                top = cond[-1]
                outer = all(c[0] for c in cond[:-1])
                rest = w[1].strip() if len(w) > 1 else ""
                if rest:
                    w2 = rest.split(None, 1)
                    val = (not top[1]) and outer and self.cond(w2[0], w2[1] if len(w2) > 1 else "")
                    top[0] = val
                    top[1] = top[1] or val
                else:
                    top[0] = outer and not top[1]
                    top[1] = True
                continue
            if kw == "endif":
                if not cond:
                    raise ImportError_(f"{path}: endif without if")
                cond.pop()
                continue
            if not all(c[0] for c in cond):
                continue
            if kw == "define":
                define = w[1].split()[0] if len(w) > 1 else ""
                dbuf = []
                continue
            if kw in ("include", "-include", "sinclude"):
                for f in self.expand(w[1] if len(w) > 1 else "").split():
                    p = Path(f) if os.path.isabs(f) else self.dir / f
                    if p.exists():
                        self.read(p)
                    elif kw == "include":
                        self.notes.append(f"include {f} not found")
                rule = None
                continue
            if kw in ("export", "unexport", "vpath") and ("=" not in st):
                continue
            if kw == "override" and len(w) > 1:
                st = w[1]
            if kw == "export" and len(w) > 1 and "=" in w[1]:
                st = w[1]
            m = re.match(r"^([\w.-]+)\s*(:=|::=|\?=|\+=|!=|=)\s*(.*)$", st)
            if m and not re.match(r"^[^=]*:[^=]", st[:st.find(m.group(2))] if m.group(2) != "=" else ""):
                self.assign(m.group(1), m.group(2), m.group(3))
                rule = None
                continue
            # rule
            rule = self.parse_rule(st)
        if cond:
            self.notes.append(f"{path.name}: if without endif")

    def cond(self, kw, rest):
        rest = rest.strip()
        if kw in ("ifdef", "ifndef"):
            name = self.expand(rest).strip()
            v = self.vars.get(name)
            d = v is not None and (self.expand(v[1]) if v[0] == "r" else v[1]) != ""
            return d if kw == "ifdef" else not d
        a, b = split_cond(rest)
        eq = self.expand(a).strip() == self.expand(b).strip()
        return eq if kw == "ifeq" else not eq

    def assign(self, name, op, value, target=None):
        if name in self.overrides:
            return
        value = value.strip()
        if op == "?=":
            if name not in self.vars:
                self.vars[name] = ("r", value, "file")
        elif op in (":=", "::="):
            self.vars[name] = ("s", self.expand(value), "file")
        elif op == "+=":
            old = self.vars.get(name)
            if old is None:
                self.vars[name] = ("r", value, "file")
            elif old[0] == "s":
                self.vars[name] = ("s", (old[1] + " " + self.expand(value)).strip(), old[2])
            else:
                self.vars[name] = ("r", (old[1] + " " + value).strip(), old[2])
        elif op == "!=":
            self.notes.append(f"{name} != (shell) not run, left empty")
            self.vars[name] = ("s", "", "file")
        else:
            self.vars[name] = ("r", value, "file")

    def parse_rule(self, st):
        recipe = []
        semi = find_unquoted(st, ";")
        if semi >= 0:
            recipe.append(st[semi + 1:].strip())
            st = st[:semi]
        # the colon of the rule: first ':' outside $(...) that is not a drive letter
        i = rule_colon(st)
        if i < 0:
            self.notes.append(f"line not understood: {st}")
            return None
        left = self.expand(st[:i])
        double = st[i:i + 2] == "::"
        right = st[i + (2 if double else 1):]
        targets = left.split()
        # target-specific variable
        m = re.match(r"^\s*(override\s+)?([\w.-]+)\s*(:=|\?=|\+=|=)\s*(.*)$", right)
        if m:
            for t in targets:
                self.tvars.setdefault(t, []).append((m.group(2), m.group(3), m.group(4)))
            return None
        # static pattern rule: targets: target-pattern: prereq-patterns
        j = rule_colon(right)
        static = None
        if j >= 0:
            static = (self.expand(right[:j]).strip(), right[j + 1:])
            right = static[1]
        pre = self.expand(right)
        order = ""
        if "|" in pre:
            pre, order = pre.split("|", 1)
        prereqs = pre.split() + order.split()
        for t in targets:
            if t == ".PHONY":
                self.phony.update(prereqs)
            elif t == ".ONESHELL":
                self.oneshell = True
        if targets and targets[0] in (".PHONY", ".SUFFIXES", ".PRECIOUS", ".SECONDARY", ".ONESHELL", ".DELETE_ON_ERROR",
                                      ".INTERMEDIATE", ".NOTPARALLEL", ".SILENT", ".EXPORT_ALL_VARIABLES",
                                      ".DEFAULT", ".IGNORE", ".LOW_RESOLUTION_TIME", ".POSIX"):
            return {"targets": [], "prereqs": [], "recipe": recipe, "pattern": False}
        if static:
            rules = []
            for t in targets:
                stem = match_pattern(static[0], t)
                if stem is None:
                    continue
                r = {"targets": [t], "prereqs": [p.replace("%", stem) for p in prereqs], "recipe": recipe,
                     "pattern": False, "stem": stem}
                self.rules.append(r)
                rules.append(r)
            return rules[0] if rules else None
        # old suffix rule .c.o:
        if len(targets) == 1 and re.match(r"^\.\w+\.\w+$", targets[0]) and not prereqs:
            a, b = targets[0][1:].split(".")
            targets = [f"%.{b}"]
            prereqs = [f"%.{a}"]
        r = {"targets": targets, "prereqs": prereqs, "recipe": recipe,
             "pattern": any("%" in t for t in targets), "double": double}
        self.rules.append(r)
        if self.default_goal is None and not r["pattern"]:
            for t in targets:
                if not t.startswith(".") or "/" in t:
                    self.default_goal = t
                    break
        return r

    # ---- planning
    def plan(self, goal):
        dg = self.vars.get(".DEFAULT_GOAL")
        goal = goal or (dg[1] if dg else None) or self.default_goal
        if not goal:
            raise ImportError_("the makefile has no target")
        self.goal = goal
        cmds = []
        done = set()
        self.build(goal, cmds, done, {}, [])
        return goal, cmds

    def explicit(self, t):
        return [r for r in self.rules if not r["pattern"] and t in r["targets"]]

    def exists(self, t):
        return (self.dir / t).exists()

    def find_pattern(self, t, depth=0):
        for r in reversed(self.rules) if False else self.rules:
            if not r["pattern"] or not r["recipe"]:
                continue
            for tp in r["targets"]:
                stem = match_pattern(tp, t)
                if stem is None:
                    continue
                pre = [p.replace("%", stem) for p in r["prereqs"]]
                if all(self.exists(p) or self.explicit(p) or (depth < 2 and self.find_pattern(p, depth + 1))
                       for p in pre):
                    return r, stem, pre
        return None

    def build(self, t, cmds, done, tv, stack):
        if t in done:
            return
        if t in stack:
            self.notes.append(f"circular dependency at {t}")
            return
        done.add(t)
        local_vars = dict(tv)
        for name, op, val in self.tvars.get(t, []):
            if op == "+=":
                local_vars[name] = (local_vars.get(name) or self.get(name)) + " " + self.expand(val, local_vars)
            elif op == "?=":
                local_vars.setdefault(name, self.expand(val, local_vars))
            else:
                local_vars[name] = self.expand(val, local_vars)
        ex = self.explicit(t)
        prereqs = []
        recipe = None
        stem = ""
        for r in ex:
            prereqs += [p for p in r["prereqs"] if p not in prereqs]
            if r["recipe"]:
                recipe = r["recipe"]
                stem = r.get("stem", "")
        if recipe is None and t not in self.phony:
            pr = self.find_pattern(t)
            if pr:
                r, stem, pre = pr
                recipe = r["recipe"]
                prereqs = pre + [p for p in prereqs if p not in pre]
        if recipe is None and not ex and not self.exists(t) and t not in self.phony:
            raise ImportError_(f"no rule to make {t}")
        for p in prereqs:
            self.build(p, cmds, done, local_vars, stack + [t])
        if recipe:
            first = prereqs[0] if prereqs else ""
            auto = dict(local_vars)
            auto.update({"@": t, "<": first, "^": " ".join(dict.fromkeys(prereqs)), "+": " ".join(prereqs),
                         "?": " ".join(prereqs), "*": stem})
            lines = [self.expand(x, auto) for x in recipe]
            cmds.append({"target": t, "lines": lines, "oneshell": self.oneshell})


FUNCS = {}


def _f(name):
    def deco(fn):
        FUNCS[name] = fn
        return fn
    return deco


def margs(mk, s, local, n):
    """split function arguments at top-level commas (at most n parts)"""
    parts, depth, cur = [], 0, ""
    for c in s:
        if c in "({":
            depth += 1
        elif c in ")}":
            depth -= 1
        if c == "," and depth == 0 and len(parts) < n - 1:
            parts.append(cur)
            cur = ""
        else:
            cur += c
    parts.append(cur)
    return parts


@_f("subst")
def f_subst(mk, s, l):
    a, b, t = (mk.expand(x, l) for x in margs(mk, s, l, 3))
    return t.replace(a, b) if a else t


@_f("patsubst")
def f_patsubst(mk, s, l):
    a, b, t = (mk.expand(x, l) for x in margs(mk, s, l, 3))
    return " ".join(patsubst(a.strip(), b.strip(), w) for w in t.split())


@_f("strip")
def f_strip(mk, s, l):
    return " ".join(mk.expand(s, l).split())


@_f("findstring")
def f_find(mk, s, l):
    a, t = (mk.expand(x, l) for x in margs(mk, s, l, 2))
    return a if a in t else ""


@_f("filter")
def f_filter(mk, s, l):
    p, t = (mk.expand(x, l) for x in margs(mk, s, l, 2))
    return " ".join(w for w in t.split() if any(match_pattern(q, w) is not None for q in p.split()))


@_f("filter-out")
def f_filter_out(mk, s, l):
    p, t = (mk.expand(x, l) for x in margs(mk, s, l, 2))
    return " ".join(w for w in t.split() if all(match_pattern(q, w) is None for q in p.split()))


@_f("sort")
def f_sort(mk, s, l):
    return " ".join(sorted(set(mk.expand(s, l).split())))


@_f("word")
def f_word(mk, s, l):
    n, t = (mk.expand(x, l) for x in margs(mk, s, l, 2))
    w = t.split()
    return w[int(n) - 1] if 0 < int(n) <= len(w) else ""


@_f("words")
def f_words(mk, s, l):
    return str(len(mk.expand(s, l).split()))


@_f("firstword")
def f_first(mk, s, l):
    w = mk.expand(s, l).split()
    return w[0] if w else ""


@_f("lastword")
def f_last(mk, s, l):
    w = mk.expand(s, l).split()
    return w[-1] if w else ""


@_f("dir")
def f_dir(mk, s, l):
    return " ".join((os.path.dirname(w) or ".") + "/" for w in mk.expand(s, l).split())


@_f("notdir")
def f_notdir(mk, s, l):
    return " ".join(os.path.basename(w) for w in mk.expand(s, l).split())


@_f("suffix")
def f_suffix(mk, s, l):
    return " ".join(os.path.splitext(w)[1] for w in mk.expand(s, l).split() if os.path.splitext(w)[1])


@_f("basename")
def f_basename(mk, s, l):
    return " ".join(os.path.splitext(w)[0] for w in mk.expand(s, l).split())


@_f("addsuffix")
def f_addsuffix(mk, s, l):
    a, t = (mk.expand(x, l) for x in margs(mk, s, l, 2))
    return " ".join(w + a for w in t.split())


@_f("addprefix")
def f_addprefix(mk, s, l):
    a, t = (mk.expand(x, l) for x in margs(mk, s, l, 2))
    return " ".join(a + w for w in t.split())


@_f("wildcard")
def f_wildcard(mk, s, l):
    out = []
    for pat in mk.expand(s, l).split():
        out += sorted(os.path.relpath(p, mk.dir).replace("\\", "/") for p in glob.glob(str(mk.dir / pat)))
    return " ".join(out)


@_f("abspath")
def f_abspath(mk, s, l):
    return " ".join(str((mk.dir / w).resolve()).replace("\\", "/") for w in mk.expand(s, l).split())


FUNCS["realpath"] = f_abspath


@_f("if")
def f_if(mk, s, l):
    p = margs(mk, s, l, 3)
    if mk.expand(p[0], l).strip():
        return mk.expand(p[1], l) if len(p) > 1 else ""
    return mk.expand(p[2], l) if len(p) > 2 else ""


@_f("or")
def f_or(mk, s, l):
    for p in margs(mk, s, l, 99):
        v = mk.expand(p, l).strip()
        if v:
            return v
    return ""


@_f("and")
def f_and(mk, s, l):
    v = ""
    for p in margs(mk, s, l, 99):
        v = mk.expand(p, l).strip()
        if not v:
            return ""
    return v


@_f("foreach")
def f_foreach(mk, s, l):
    var, lst, body = margs(mk, s, l, 3)
    out = []
    for w in mk.expand(lst, l).split():
        loc = dict(l or {})
        loc[mk.expand(var, l).strip()] = w
        out.append(mk.expand(body, loc))
    return " ".join(out)


@_f("call")
def f_call(mk, s, l):
    p = margs(mk, s, l, 99)
    loc = dict(l or {})
    for i, a in enumerate(p[1:], 1):
        loc[str(i)] = mk.expand(a, l)
    name = mk.expand(p[0], l).strip()
    v = mk.vars.get(name)
    return mk.expand(v[1], loc) if v else ""


@_f("value")
def f_value(mk, s, l):
    v = mk.vars.get(mk.expand(s, l).strip())
    return v[1] if v else ""


@_f("origin")
def f_origin(mk, s, l):
    v = mk.vars.get(mk.expand(s, l).strip())
    return v[2] if v else "undefined"


@_f("shell")
def f_shell(mk, s, l):
    cmd = mk.expand(s, l).strip()
    if cmd == "uname -s":
        return "Windows_NT" if os.name == "nt" else os.uname().sysname
    if cmd == "pwd":
        return str(mk.dir).replace("\\", "/")
    mk.notes.append(f"$(shell {cmd}) not run, left empty")
    return ""


@_f("error")
def f_error(mk, s, l):
    raise ImportError_("make: " + mk.expand(s, l))


@_f("warning")
def f_warning(mk, s, l):
    mk.notes.append("make warning: " + mk.expand(s, l))
    return ""


FUNCS["info"] = lambda mk, s, l: ""


def strip_comment(line):
    out, i = [], 0
    while i < len(line):
        c = line[i]
        if c == "\\" and i + 1 < len(line) and line[i + 1] == "#":
            out.append("#")
            i += 2
            continue
        if c == "#":
            break
        out.append(c)
        i += 1
    return "".join(out)


def split_cond(rest):
    rest = rest.strip()
    if rest.startswith("("):
        inner = rest[1:rest.rfind(")")]
        depth = 0
        for i, c in enumerate(inner):
            if c in "({":
                depth += 1
            elif c in ")}":
                depth -= 1
            elif c == "," and depth == 0:
                return inner[:i], inner[i + 1:]
        return inner, ""
    parts = re.findall(r"\"[^\"]*\"|'[^']*'", rest)
    if len(parts) >= 2:
        return parts[0][1:-1], parts[1][1:-1]
    return rest, ""


def find_unquoted(s, ch):
    depth = 0
    for i, c in enumerate(s):
        if c in "({":
            depth += 1
        elif c in ")}":
            depth -= 1
        elif c == ch and depth == 0:
            return i
    return -1


def rule_colon(s):
    depth = 0
    for i, c in enumerate(s):
        if c in "({":
            depth += 1
        elif c in ")}":
            depth -= 1
        elif c == ":" and depth == 0:
            if i == 1 and s[0].isalpha() and i + 1 < len(s) and s[i + 1] in "/\\":
                continue  # C:/...
            return i
    return -1


def match_pattern(pat, word):
    if "%" not in pat:
        return "" if pat == word else None
    a, b = pat.split("%", 1)
    if word.startswith(a) and word.endswith(b) and len(word) >= len(a) + len(b):
        return word[len(a):len(word) - len(b)]
    return None


def patsubst(a, b, w):
    stem = match_pattern(a, w)
    if stem is None:
        return w
    return b.replace("%", stem, 1) if "%" in b else b


# ------------------------------------------------------------------------------------------------ build scripts

def win_split(s):
    """split a cmd.exe / PowerShell command line: quotes group, they are removed"""
    out, cur, q, has = [], "", None, False
    for c in s:
        if q:
            if c == q:
                q = None
            else:
                cur += c
        elif c in "\"'":
            q = c
            has = True
        elif c.isspace():
            if cur or has:
                out.append(cur)
            cur, has = "", False
        else:
            cur += c
    if cur or has:
        out.append(cur)
    return out


def read_bat(path, args, env, notes):
    """the commands of a .bat file with the given arguments, as (cwd, argv, redirect) in order"""
    d = Path(path).resolve().parent
    vars_ = {k.upper(): v for k, v in env.items()}
    cwd = d
    stack = []
    out = []
    lines = Path(path).read_text(encoding="utf-8", errors="replace").replace("\r\n", "\n").split("\n")

    def ex(s):
        s = s.replace("%~dp0", str(d) + os.sep).replace("%~f0", str(path))
        for i in range(1, 10):
            a = args[i - 1] if i <= len(args) else ""
            s = s.replace(f"%~{i}", a).replace(f"%{i}", a)
        return re.sub(r"%(\w+)%", lambda m: vars_.get(m.group(1).upper(), ""), s)

    def cond(s):
        """evaluate the conditions at the start of s; return (value, rest)"""
        s = s.strip()
        neg = False
        if s.lower().startswith("/i "):
            s = s[3:].strip()
        if s.lower().startswith("not "):
            neg, s = True, s[4:].strip()
        if s.lower().startswith("/i "):
            s = s[3:].strip()
        m = re.match(r"(?i)^defined\s+(\S+)\s+(.*)$", s)
        if m:
            v = m.group(1).upper() in vars_ and vars_[m.group(1).upper()] != ""
            return v != neg, m.group(2)
        m = re.match(r"(?i)^exist\s+(\"[^\"]*\"|\S+)\s+(.*)$", s)
        if m:
            p = m.group(1).strip('"')
            v = (cwd / p).exists() if not os.path.isabs(p) else Path(p).exists()
            return v != neg, m.group(2)
        m = re.match(r'^("[^"]*"|\S+)\s*==\s*("[^"]*"|\S+)\s+(.*)$', s)
        if m:
            v = m.group(1).strip('"').lower() == m.group(2).strip('"').lower()
            return v != neg, m.group(3)
        m = re.match(r"(?i)^errorlevel\s+\d+\s+(.*)$", s)
        if m:
            return neg, m.group(1)
        notes.append(f"{Path(path).name}: condition not understood: if {s}")
        return False, ""

    def do(line):
        nonlocal cwd
        line = line.strip().lstrip("@").strip()
        if not line or line.lower().startswith(("rem ", "rem\t", "::")) or line.lower() == "rem":
            return True
        low = line.lower()
        if low.startswith("if "):
            v, rest = cond(ex(line[3:]))
            if v:
                return do(rest)
            return True
        line = ex(line)
        low = line.lower()
        for sep in ("||",):
            if sep in line:
                line = line.split(sep)[0].strip()
        for part in [p.strip() for p in line.split("&&")]:
            low = part.lower()
            if low in ("setlocal", "endlocal") or low.startswith(("setlocal ", "echo", "title ", "color ", "pause")):
                continue
            if low.startswith("set "):
                body = part[4:].strip()
                if body.startswith("/a") or body.startswith("/p"):
                    continue
                body = body.strip('"')
                if "=" in body:
                    k, v = body.split("=", 1)
                    vars_[k.strip().upper()] = v
                continue
            if low.startswith(("exit", "goto :eof", "goto:eof")):
                return False
            if low.startswith("goto "):
                notes.append(f"{Path(path).name}: goto not followed: {part}")
                return False
            if low.startswith(("cd ", "chdir ", "pushd ")):
                p = part.split(None, 1)[1].strip()
                if p.lower().startswith("/d "):
                    p = p[3:].strip()
                p = p.strip('"')
                if low.startswith("pushd "):
                    stack.append(cwd)
                cwd = (cwd / p).resolve()
                continue
            if low == "popd":
                cwd = stack.pop() if stack else cwd
                continue
            if low.startswith("call "):
                part = part[5:].strip()
            argv, red = redirects(win_split(part))
            if argv and argv[0].lower().endswith((".bat", ".cmd")):
                out.extend(read_bat((cwd / argv[0]).resolve(), argv[1:], {**env, **vars_}, notes))
                continue
            out.append((cwd, argv, red))
        return True

    for ln in lines:
        if ln.strip().startswith(":"):
            continue
        if not do(ln):
            break
    return out


def read_sh(path, args, env, notes):
    """the commands of a POSIX shell script (simple scripts: variables, cd, if [ ]; then ... fi)"""
    d = Path(path).resolve().parent
    vars_ = dict(env)
    vars_["0"] = str(path)
    for i, a in enumerate(args, 1):
        vars_[str(i)] = a
    cwd = d
    out = []
    skip = []  # stack of active flags
    text = Path(path).read_text(encoding="utf-8", errors="replace").replace("\r\n", "\n").replace("\\\n", " ")

    def ex(s):
        dd = str(d).replace("\\", "/")
        s = re.sub(r'\$\(\s*dirname\s+"?\$0"?\s*\)', lambda m: dd, s)
        s = re.sub(r'\$\(\s*cd\s+"?\$\(dirname\s+"?\$0"?\)"?\s*(&&|;)\s*pwd\s*\)', lambda m: dd, s)
        s = re.sub(r"\$\{(\w+):-([^}]*)\}", lambda m: vars_.get(m.group(1)) or m.group(2), s)
        s = re.sub(r"\$\{(\w+)\}", lambda m: vars_.get(m.group(1), ""), s)
        return re.sub(r"\$(\w+)", lambda m: vars_.get(m.group(1), ""), s)

    def test(c):
        c = ex(c).strip()
        m = re.match(r'^\[\s+(.*)\s+\]$', c)
        if not m:
            notes.append(f"{Path(path).name}: condition not understood: {c}")
            return False
        t = shlex.split(m.group(1))
        if len(t) == 3 and t[1] in ("=", "=="):
            return t[0] == t[2]
        if len(t) == 3 and t[1] == "!=":
            return t[0] != t[2]
        if len(t) == 2 and t[0] in ("-f", "-e", "-d", "-x"):
            return (cwd / t[1]).exists()
        if len(t) == 2 and t[0] == "-n":
            return t[1] != ""
        if len(t) == 2 and t[0] == "-z":
            return t[1] == ""
        return False

    for raw in text.split("\n"):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        for stmt in [s.strip() for s in re.split(r";\s*(?=then\b|fi\b|else\b)|;\s*$", line) if s.strip()]:
            m = re.match(r"^if\s+(.*?)\s*;?\s*(then)?$", stmt)
            if m and stmt.startswith("if "):
                active = all(skip) and test(m.group(1))
                skip.append(active)
                continue
            if stmt == "then":
                continue
            if stmt == "else":
                if skip:
                    skip[-1] = (not skip[-1]) and all(skip[:-1])
                continue
            if stmt == "fi":
                if skip:
                    skip.pop()
                continue
            if not all(skip):
                continue
            if stmt.startswith(("set ", "export ")) and "=" not in stmt:
                continue
            m = re.match(r"^(export\s+)?(\w+)=(.*)$", stmt)
            if m:
                v = shlex.split(ex(m.group(3))) if m.group(3).strip() else [""]
                vars_[m.group(2)] = " ".join(v)
                continue
            if stmt.startswith(("exit", "return")):
                return out
            if stmt.startswith("echo") or stmt in ("true", ":"):
                continue
            for part in [p.strip() for p in re.split(r"&&|\|\|", ex(stmt))]:
                if not part:
                    continue
                try:
                    argv = shlex.split(part)
                except ValueError:
                    argv = part.split()
                if argv and argv[0] == "cd":
                    cwd = (cwd / (argv[1] if len(argv) > 1 else ".")).resolve()
                    continue
                argv, red = redirects(argv)
                if argv and argv[0] in ("sh", "bash") and len(argv) > 1 and argv[1].endswith(".sh"):
                    out.extend(read_sh((cwd / argv[1]).resolve(), argv[2:], vars_, notes))
                    continue
                out.append((cwd, argv, red))
    return out


def read_ps1(path, args, env, notes):
    """the commands of a PowerShell build script (variables, Join-Path, Split-Path, Push-Location, & tool args)"""
    d = Path(path).resolve().parent
    vars_ = {"PSScriptRoot": str(d)}
    for k, v in env.items():
        vars_["env:" + k] = v
    cwd = d
    stack = []
    out = []
    text = Path(path).read_text(encoding="utf-8", errors="replace").replace("\r\n", "\n").replace("`\n", " ")

    def ex(s):
        s = re.sub(r"\$\(Split-Path\s+-Parent\s+\$MyInvocation\.MyCommand\.Path\)", lambda m: str(d), s)
        return re.sub(r"\$(env:\w+|\w+)", lambda m: vars_.get(m.group(1), "$" + m.group(1)), s)

    def value(rhs):
        rhs = rhs.strip()
        m = re.match(r"^Split-Path\s+-Parent\s+(.*)$", rhs)
        if m:
            inner = m.group(1).strip()
            if inner == "$MyInvocation.MyCommand.Path":
                return str(d)
            return str(Path(value(inner)).parent)
        m = re.match(r"^Join-Path\s+(\S+)\s+(.+)$", rhs)
        if m:
            return str(Path(value(m.group(1))) / value(m.group(2)))
        m = re.match(r"^\w[\w-]*\s+@\((.*)\)", rhs)  # Resolve-Tool @("rmac", "mac")
        if m:
            names = re.findall(r"[\"']([^\"']+)[\"']", m.group(1))
            return names[0] if names else ""
        m = re.match(r"^\(Get-Command\s+(\S+).*\)", rhs)
        if m:
            return m.group(1).strip("\"'")
        if rhs.startswith('"') and rhs.endswith('"'):
            return ex(rhs[1:-1])
        if rhs.startswith("'") and rhs.endswith("'"):
            return rhs[1:-1]
        if rhs.startswith("$"):
            return ex(rhs)
        return rhs

    depth_skip = 0
    for raw in text.split("\n"):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if depth_skip:
            depth_skip += line.count("{") - line.count("}")
            continue
        if line == "}" or re.match(r"^\}?\s*(finally|catch|try)\b\s*\{?$", line):
            continue
        if re.match(r"^(function|if|foreach|while|elseif|else|\}\s*else)\b", line):
            depth_skip += line.count("{") - line.count("}")
            continue
        m = re.match(r"^\$(env:\w+|\w+)\s*=\s*(.+)$", line)
        if m:
            vars_[m.group(1)] = value(m.group(2))
            continue
        m = re.match(r"^(Push-Location|Set-Location|cd|pushd)\s+(.+)$", line, re.I)
        if m:
            if m.group(1).lower() in ("push-location", "pushd"):
                stack.append(cwd)
            cwd = (cwd / value(m.group(2))).resolve()
            continue
        if re.match(r"^(Pop-Location|popd)\b", line, re.I):
            cwd = stack.pop() if stack else cwd
            continue
        if re.match(r"^(Write-Host|Write-Output|echo|\$ErrorActionPreference|Set-StrictMode|param)\b", line, re.I):
            continue
        m = re.match(r"(?i)^New-Item\s+.*-ItemType\s+Directory.*-Path\s+(\S+)", line)
        if m:
            out.append((cwd, ["mkdir", "-p", value(m.group(1))], None))
            continue
        if line.startswith("&"):
            argv = win_split(ex(line[1:].split("|")[0]))
            out.append((cwd, argv, None))
            continue
        m = re.match(r"^(\S+\.exe|rmac|rln|jagasm|jaglink|gcc|m68k-\S+)\b(.*)$", line)
        if m:
            out.append((cwd, win_split(ex(line)), None))
            continue
        if re.match(r"^(exit|return)\b", line):
            continue
        notes.append(f"{Path(path).name}: line not followed: {line}")
    return out


def redirects(argv):
    """take > FILE and >> FILE off an argument list"""
    red = None
    out = []
    i = 0
    while i < len(argv):
        a = argv[i]
        if a in (">", ">>") and i + 1 < len(argv):
            red = (a, argv[i + 1])
            i += 2
            continue
        m = re.match(r"^(>>?)(.+)$", a)
        if m:
            red = (m.group(1), m.group(2))
            i += 1
            continue
        if a in ("2>&1",) or a.startswith("2>"):
            i += 1 if a != "2>" else 2
            continue
        out.append(a)
        i += 1
    return out, red


def split_recipe(cmd, cwd, oneshell):
    """recipe lines of one make target -> (cwd, argv, redirect) in order; `cd` carries inside one shell"""
    out = []
    lines = cmd["lines"]
    for ln in lines:
        here = cwd if not oneshell else None
        for part in re.split(r"&&|;(?![^()]*\))", ln):
            part = part.strip().lstrip("@-+").strip()
            if "||" in part:
                part = part.split("||")[0].strip()
            if not part:
                continue
            try:
                argv = shlex.split(part, comments=True, posix=True)
            except ValueError:
                argv = part.split()
            if not argv:
                continue
            c = here if here is not None else cwd
            if argv[0] == "cd":
                c = (c / (argv[1] if len(argv) > 1 else ".")).resolve()
                if oneshell:
                    cwd = c
                else:
                    here = c
                continue
            argv, red = redirects(argv)
            out.append((c, argv, red, cmd["target"]))
    return out


# ------------------------------------------------------------------------------------------------ steps

def tool_name(a):
    b = os.path.basename(a.replace("\\", "/")).lower()
    for e in (".exe", ".cmd", ".bat"):
        if b.endswith(e):
            b = b[:-len(e)]
    return b


def classify(argv):
    n = tool_name(argv[0])
    if n in ASM_NAMES:
        return "asm"
    if n in LINK_NAMES:
        return "link"
    if CC_RE.match(n):
        return "cc"
    if n in FILEOPS:
        return "file"
    if n in LAUNCH or n.startswith(("bigpemu", "virtualjaguar")):
        return "launch"
    if n in ("powershell", "pwsh", "sh", "bash", "cmd") or n.endswith((".sh", ".ps1")):
        return "script"
    return "other"


def asm_io(argv, cwd):
    """(inputs, outputs, listing) of an rmac command line"""
    src, out, lst = None, None, None
    i = 1
    while i < len(argv):
        a = argv[i]
        if a == "-o" and i + 1 < len(argv):
            out = argv[i + 1]
            i += 2
            continue
        if a.startswith("-o") and len(a) > 2:
            out = a[2:]
        elif a.startswith("-l") and len(a) > 2:
            lst = a[2:].lstrip("*")
        elif a == "-l":
            lst = ""
        elif a in ("-i",) and i + 1 < len(argv):
            i += 2
            continue
        elif not a.startswith(("-", "+", "~")):
            src = a
        i += 1
    if src is None:
        return [], [], None
    if out is None:
        out = os.path.splitext(src)[0] + ".o"
    if lst == "":
        lst = os.path.splitext(src)[0] + ".prn"
    return [src], [out], lst


def link_io(argv):
    ins, out = [], None
    i = 1
    while i < len(argv):
        a = argv[i]
        if a == "-o" and i + 1 < len(argv):
            out = argv[i + 1]
            i += 2
            continue
        if a == "-a" and i + 3 < len(argv):
            i += 4
            continue
        if a in ("-c", "-i", "-ii") and i + 1 < len(argv):
            i += 2 if a == "-c" else 3
            continue
        if not a.startswith("-"):
            ins.append(a)
        i += 1
    return ins, [out] if out else []


def cc_io(argv):
    src, out, inc, defs, other, compile_only = [], None, [], [], [], False
    i = 1
    while i < len(argv):
        a = argv[i]
        if a == "-o" and i + 1 < len(argv):
            out = argv[i + 1]
            i += 2
            continue
        if a == "-c":
            compile_only = True
        elif a.startswith("-I"):
            if a == "-I" and i + 1 < len(argv):
                inc.append(argv[i + 1])
                i += 2
                continue
            inc.append(a[2:])
        elif a.startswith("-D"):
            if a == "-D" and i + 1 < len(argv):
                defs.append(argv[i + 1])
                i += 2
                continue
            defs.append(a[2:])
        elif a.startswith("-"):
            other.append(a)
        else:
            src.append(a)
        i += 1
    return src, out, inc, defs, other, compile_only


def to_steps(cmds, root, notes):
    """(cwd, argv, redirect, target) -> step dicts with paths relative to root"""
    global NORM_ROOT
    NORM_ROOT = root.name
    steps = []
    for cwd, argv, red, target in cmds:
        if not argv:
            continue
        argv = [argv[0]] + [rel_arg(a, cwd) for a in argv[1:]]
        if red:
            red = (red[0], rel_arg(red[1], cwd))
        kind = classify(argv)
        rel = os.path.relpath(cwd, root).replace("\\", "/")
        st = {"cwd": rel, "orig": " ".join(shlex.quote(a) for a in argv) + (f" {red[0]} {red[1]}" if red else ""),
              "target": target}
        n = tool_name(argv[0])
        if kind == "asm":
            ins, outs, lst = asm_io(argv, cwd)
            st.update(kind="asm", tool=argv[0], args=argv[1:], inputs=ins, outputs=outs + ([lst] if lst else []))
        elif kind == "link":
            ins, outs = link_io(argv)
            st.update(kind="link", tool=argv[0], args=argv[1:], inputs=ins, outputs=outs)
        elif kind == "cc":
            src, out, inc, defs, other, c_only = cc_io(argv)
            if not c_only or len([s for s in src if s.endswith(".c")]) != 1:
                st.update(kind="other", tool=argv[0], args=argv[1:], inputs=[], outputs=[],
                          why="C compiler used to link or with several sources in one call: split it into one "
                              "`-c file.c -o file.o` per source")
            else:
                c = [s for s in src if s.endswith(".c")][0]
                st.update(kind="cc", tool=argv[0], args=argv[1:], inputs=[c],
                          outputs=[out or os.path.splitext(os.path.basename(c))[0] + ".o"], inc=inc, defs=defs,
                          flags=other)
        elif kind == "file":
            st.update(file_step(n, argv, red))
        elif kind == "launch":
            continue
        elif kind == "script":
            st.update(kind="other", tool=argv[0], args=argv[1:], inputs=[], outputs=[],
                      why="script not followed")
        else:
            st.update(kind="other", tool=argv[0], args=argv[1:], inputs=[], outputs=guess_outputs(argv, red),
                      why=KNOWN_OTHER.get(n, f"{n}: not a Jaguar tools command"))
        steps.append(st)
    return steps


def rel_arg(a, cwd):
    """absolute paths (also behind -o, -i, -l) relative to the step's folder, so the project can move"""
    m = re.match(r"^(-[a-zA-Z]{1,2})?([A-Za-z]:[\\/].*|/.*)$", a)
    if not m or a.startswith("//"):
        return a
    p = m.group(2)
    if not os.path.isabs(p):
        return a
    try:
        r = os.path.relpath(p, cwd)
    except ValueError:
        return a
    if r.count("..") > 4:
        return a
    return (m.group(1) or "") + r


def guess_outputs(argv, red):
    outs = []
    for i, a in enumerate(argv[:-1]):
        if a == "-o":
            outs.append(argv[i + 1])
    if red:
        outs.append(red[1])
    return outs


def file_step(n, argv, red):
    args = argv[1:]
    if n in ("cat", "type", "bzcat"):
        return {"kind": "cat", "bz2": n == "bzcat", "inputs": [a for a in args if not a.startswith("-")],
                "outputs": [red[1]] if red else [], "append": bool(red and red[0] == ">>"), "args": args}
    if n in ("cp", "copy", "mv", "move"):
        files = [a for a in args if not a.startswith(("-", "/"))]
        if len(files) >= 2:
            return {"kind": "move" if n in ("mv", "move") else "copy", "inputs": files[:-1], "outputs": [files[-1]],
                    "args": args}
    if n == "truncate":
        size, f = None, []
        i = 0
        while i < len(args):
            if args[i] == "-s" and i + 1 < len(args):
                size = args[i + 1]
                i += 2
                continue
            if args[i].startswith("--size="):
                size = args[i][7:]
            elif not args[i].startswith("-"):
                f.append(args[i])
            i += 1
        return {"kind": "truncate", "size": size, "inputs": f, "outputs": f, "args": args}
    if n in ("mkdir", "md"):
        return {"kind": "mkdir", "inputs": [], "outputs": [], "args": [a for a in args if not a.startswith("-")]}
    if n in ("rm", "del", "erase", "rmdir"):
        return {"kind": "rm", "inputs": [], "outputs": [], "args": [a for a in args if not a.startswith(("-", "/"))]}
    if n == "touch":
        return {"kind": "touch", "inputs": [], "outputs": args, "args": args}
    return {"kind": "skip", "inputs": [], "outputs": [], "args": args}


def parse_size(s):
    m = re.match(r"^([+-]?)(\d+)([KMG]?)(i?B)?$", s or "", re.I)
    if not m:
        raise ImportError_(f"truncate size not understood: {s}")
    v = int(m.group(2)) * {"": 1, "K": 1024, "M": 1024 ** 2, "G": 1024 ** 3}[m.group(3).upper()]
    return m.group(1), v


# ------------------------------------------------------------------------------------------------ tools

def tools_root():
    """the jaguar-tools folder (package) or the compiler folder (sources)"""
    for r in [os.environ.get("JAGTOOLS"), ROOT]:
        if r and ((Path(r) / "bin").exists() or (Path(r) / "build").exists()):
            return Path(r)
    return ROOT


def jag_tool(name):
    r = tools_root()
    env = os.environ.get({"jagasm": "JAGASM", "jaglink": "JAGLINK", "jagc": "JAGC", "jagrun": "JAGRUN",
                          "jagemu": "JAGEMU", "jagcart": "JAGCART"}.get(name, "X"))
    cands = [env] + [r / d / (name + e) for d in ("bin", "build", "build/release", "../build/release")
                     for e in (".exe", "")]
    for c in cands:
        if c and Path(c).exists():
            return str(c)
    w = shutil.which(name)
    if w:
        return w
    raise ImportError_(f"{name} not found (set JAGTOOLS to the jaguar-tools folder)")


def find_ref(tool, root, ref_dirs):
    """the old tool a step names: as written, in --ref-tools, in the project's toolchain folders, on the PATH"""
    p = Path(tool)
    if p.is_absolute() and p.exists():
        return str(p)
    n = {"jagasm": "rmac", "jaglink": "rln"}.get(tool_name(tool), tool_name(tool))
    for d in ref_dirs:
        for e in (".exe", ""):
            c = Path(d) / (n + e)
            if c.exists():
                return str(c)
    for up in [root] + list(root.parents)[:3]:
        for sub in ("toolchain/bin", "tools/bin", "bin", "tools"):
            for e in (".exe", ""):
                c = up / sub / (n + e)
                if c.exists():
                    return str(c)
    return shutil.which(n) or (shutil.which(tool) if n == tool_name(tool) else None)


# ------------------------------------------------------------------------------------------------ running steps

class Runner:
    def __init__(self, root, mode, ref_dirs=(), log=None, gcc=None):
        self.root = Path(root)
        self.mode = mode          # "jag" or "ref"
        self.ref_dirs = list(ref_dirs)
        self.log = log if log is not None else []
        self.gcc = gcc
        self.rt_objs = None
        self.messages = []        # (step index, text) of the tools

    def run(self, steps):
        """run all steps; returns list of (index, status, text)"""
        res = []
        jagc_used = any(s["kind"] == "cc" and s.get("use") != "gcc" for s in steps) and self.mode == "jag"
        for i, s in enumerate(steps):
            try:
                st, txt = self.step(s, jagc_used)
            except (ImportError_, OSError, ValueError) as e:
                st, txt = "failed", str(e)
            res.append((i, st, txt))
            if st == "failed" or (st == "no-ref" and self.mode == "ref"):
                break
        return res

    def sh(self, cmd, cwd):
        r = subprocess.run([str(c) for c in cmd], cwd=cwd, capture_output=True, text=True, encoding="utf-8",
                           errors="replace", timeout=600)
        return r.returncode, (r.stdout + r.stderr).strip()

    def step(self, s, jagc_used):
        cwd = (self.root / s["cwd"]).resolve()
        k = s["kind"]
        if k in ("asm", "link"):
            if self.mode == "jag":
                tool = jag_tool("jagasm" if k == "asm" else "jaglink")
                args = list(s["args"])
                if k == "link" and jagc_used:
                    args = self.with_rt(args, cwd)
            else:
                tool = find_ref(s["tool"], self.root, self.ref_dirs)
                if not tool:
                    return "no-ref", f"{tool_name(s['tool'])} not found"
                args = s["args"]
            rc, out = self.sh([tool] + args, cwd)
            if out:
                self.messages.append((s, out))
            if k == "link" and rc == 0 and self.mode == "jag" and s["outputs"]:
                o = cwd / s["outputs"][0]
                sym = o.with_suffix(".sym")
                if sym.exists():  # two outputs with the same stem share NAME.sym: keep each one's own
                    d = self.root / "jagbuild" / "sym"
                    d.mkdir(parents=True, exist_ok=True)
                    shutil.copyfile(sym, d / (norm(s["cwd"], s["outputs"][0]).replace("/", "_") + ".sym"))
            return ("ok" if rc == 0 else "failed"), out
        if k == "cc":
            if self.mode == "ref":
                tool = find_ref(s["tool"], self.root, self.ref_dirs)
                if not tool:
                    return "no-ref", f"{tool_name(s['tool'])} not found"
                rc, out = self.sh([tool] + s["args"], cwd)
                return ("ok" if rc == 0 else "failed"), out
            return self.cc(s, cwd)
        if k == "other":
            outs = [cwd / o for o in s["outputs"]]
            if outs and all(o.exists() for o in outs):
                return "kept", "not run, the file from the folder is used: " + ", ".join(s["outputs"])
            return "skipped", s.get("why", "")
        if k == "cat":
            data = b""
            for f in s["inputs"]:
                b = (cwd / f).read_bytes()
                data += bz2.decompress(b) if s.get("bz2") else b
            if not s["outputs"]:
                return "ok", "(to the screen)"
            o = cwd / s["outputs"][0]
            o.parent.mkdir(parents=True, exist_ok=True)
            with open(o, "ab" if s.get("append") else "wb") as fh:
                fh.write(data)
            return "ok", ""
        if k in ("copy", "move"):
            dst = cwd / s["outputs"][0]
            for f in s["inputs"]:
                d = dst / Path(f).name if dst.is_dir() else dst
                shutil.copyfile(cwd / f, d)
                if k == "move":
                    (cwd / f).unlink()
            return "ok", ""
        if k == "truncate":
            sign, n = parse_size(s["size"])
            for f in s["inputs"]:
                p = cwd / f
                cur = p.stat().st_size if p.exists() else 0
                new = cur + n if sign == "+" else cur - n if sign == "-" else n
                with open(p, "ab") as fh:
                    fh.truncate(max(new, 0))
            return "ok", ""
        if k == "mkdir":
            for f in s["args"]:
                (cwd / f).mkdir(parents=True, exist_ok=True)
            return "ok", ""
        if k == "touch":
            for f in s["args"]:
                (cwd / f).touch()
            return "ok", ""
        return "ok", ""

    def cc(self, s, cwd):
        c = cwd / s["inputs"][0]
        o = cwd / s["outputs"][0]
        o.parent.mkdir(parents=True, exist_ok=True)
        inc = [f"-I{x}" for x in s.get("inc", [])]
        defs = [f"-D{x}" for x in s.get("defs", [])]
        if s.get("use") == "gcc":
            if not self.gcc:
                return "failed", f"{s['inputs'][0]} needs gcc (floating point): set JAGGCC to an m68k-elf gcc"
            sys.path.insert(0, str(HERE))
            import elf2aout
            e = o.with_suffix(".gcc.elf")
            rc, out = self.sh([self.gcc, "-B" + str(Path(self.gcc).parent) + os.sep, "-m68000", "-O2", "-fomit-frame-pointer", "-fno-common", "-isystem",
                               rt_dir() / "include"] + inc + defs + ["-c", c, "-o", e], cwd)
            if rc:
                return "failed", out
            ld = gnu_ld(self.gcc)
            lib = libgcc(self.gcc)
            whole = o.with_suffix(".gcc_all.elf")
            rc, out2 = self.sh([ld, "-r", "-o", whole, e] + ([lib] if lib else []), cwd)
            if rc:
                return "failed", out2
            o.write_bytes(elf2aout.convert(whole.read_bytes(), ("__",)))
            return "ok", out
        sfile = o.with_suffix(".jagc.s")
        rc, out = self.sh([jag_tool("jagc"), "-S", "-isystem", rt_dir() / "include"] + inc + defs
                          + [c, "-o", sfile], cwd)
        if rc:
            return "failed", out
        rc, out2 = self.sh([jag_tool("jagasm"), "-fb", "-4", "+oall"] + [f"-i{x}" for x in s.get("inc", [])]
                           + ["-o", o, sfile], cwd)
        return ("ok" if rc == 0 else "failed"), (out + "\n" + out2).strip()

    def with_rt(self, args, cwd):
        """jagc code needs the small C library and the multiply/divide helpers: append them to the link"""
        if self.rt_objs is None:
            d = self.root / "jagbuild" / "rt"
            d.mkdir(parents=True, exist_ok=True)
            objs = []
            for f in ("libc.c", "jagrt32.s", "jagrt.s"):
                src = rt_dir() / f
                o = d / (Path(f).stem + ".o")
                if f.endswith(".c"):
                    sf = d / "libc.jagc.s"
                    rc, out = self.sh([jag_tool("jagc"), "-S", "-isystem", rt_dir() / "include", src, "-o", sf], d)
                    if rc:
                        raise ImportError_(out)
                    src = sf
                rc, out = self.sh([jag_tool("jagasm"), "-fb", "-4", "+oall", "-o", o, src], d)
                if rc:
                    raise ImportError_(out)
                objs.append(o)
            self.rt_objs = objs
        return args + [os.path.relpath(o, cwd) for o in self.rt_objs]


def rt_dir():
    r = tools_root()
    for c in (r / "rt", ROOT / "rt", HERE.parent / "rt"):
        if (c / "libc.c").exists():
            return c
    raise ImportError_("rt/ (C library of the tools) not found")


def gnu_ld(gcc):
    g = Path(gcc)
    k = g.name.rfind("gcc")
    return str(g.with_name(g.name[:k] + "ld" + g.name[k + 3:])) if k >= 0 else "ld"


def libgcc(gcc):
    try:
        r = subprocess.run([gcc, "-m68000", "-print-libgcc-file-name"], capture_output=True, text=True)
        p = Path(r.stdout.strip())
        if p.is_absolute() and p.exists():
            return str(p)
    except OSError:
        pass
    p = Path(gcc).parent.parent / "lib" / "libgcc.a"
    return str(p) if p.exists() else None


# ------------------------------------------------------------------------------------------------ analysis

def finals(steps):
    """outputs no later step reads: the program files"""
    out = []
    for i, s in enumerate(steps):
        for o in s.get("outputs", []):
            key = norm(s["cwd"], o)
            later = any(norm(t["cwd"], x) == key for t in steps[i + 1:] for x in t.get("inputs", []))
            later_writer = any(norm(t["cwd"], x) == key for t in steps[i + 1:] for x in t.get("outputs", []))
            if not later and not later_writer and key not in out:
                out.append(key)
    return out


def all_outputs(steps):
    out = []
    for s in steps:
        for o in s.get("outputs", []):
            k = norm(s["cwd"], o)
            if k not in out:
                out.append(k)
    return out


def norm(cwd, p):
    """a path of a step relative to the project folder (cwd is relative to it)"""
    q = os.path.normpath(os.path.join(cwd, p))
    parts = Path(q).parts
    # ../NAME/x where NAME is the project folder itself -> x
    if NORM_ROOT and len(parts) >= 2 and parts[0] == ".." and parts[1] == NORM_ROOT:
        q = os.path.join(*parts[2:]) if len(parts) > 2 else "."
    return q.replace("\\", "/")


NORM_ROOT = None


def program_of(root, steps):
    """the file to start: a .cof/.abs/.j64/.rom/.bin among the final outputs (preferring .cof)"""
    fs = [f for f in finals(steps) if (root / f).exists()]
    for ext in (".cof", ".j64", ".rom", ".abs", ".bin"):
        for f in fs:
            if f.lower().endswith(ext):
                return f
    return None


def float_check(root, steps):
    """per C step: jagc's verdict (ok, floating point at lines, other error)"""
    res = []
    for s in steps:
        if s["kind"] != "cc":
            continue
        cwd = (root / s["cwd"]).resolve()
        tmp = root / "jagbuild" / "check.s"
        tmp.parent.mkdir(parents=True, exist_ok=True)
        r = subprocess.run([jag_tool("jagc"), "-S", "-isystem", str(rt_dir() / "include")]
                           + [f"-I{x}" for x in s.get("inc", [])] + [f"-D{x}" for x in s.get("defs", [])]
                           + [s["inputs"][0], "-o", str(tmp)], cwd=cwd, capture_output=True, text=True,
                           encoding="utf-8", errors="replace")
        msg = (r.stdout + r.stderr).strip()
        if r.returncode == 0:
            res.append((s, "ok", ""))
        elif "floating point" in msg:
            res.append((s, "float", msg))
        else:
            res.append((s, "error", msg))
    return res


def risc_blocks(root, steps):
    """GPU/DSP blocks of each assembler source: (source, cpu, org, bytes) from a listing of jagasm"""
    out = []
    for s in steps:
        if s["kind"] != "asm" or not s["inputs"]:
            continue
        cwd = (root / s["cwd"]).resolve()
        d = root / "jagbuild" / "lst"
        d.mkdir(parents=True, exist_ok=True)
        lst = d / (Path(s["inputs"][0]).stem + ".prn")
        args = [a for a in s["args"] if not a.startswith("-l") and a != "-o"]
        # drop the value of -o
        clean, skip = [], False
        for a in s["args"]:
            if skip:
                skip = False
                continue
            if a == "-o":
                skip = True
                continue
            if a.startswith(("-l", "-o")):
                continue
            clean.append(a)
        r = subprocess.run([jag_tool("jagasm")] + clean + ["--no-errata", f"-l{lst}", "-o", str(d / "x.o")],
                           cwd=cwd, capture_output=True, text=True, encoding="utf-8", errors="replace")
        if r.returncode or not lst.exists():
            continue
        out += scan_listing(lst.read_text(encoding="utf-8", errors="replace"), s["inputs"][0])
    return out


def scan_listing(text, src):
    equ = {}
    blocks = []
    cur = None
    for ln in text.split("\n"):
        m = re.match(r"^\s*\d+\s+=([0-9A-F]{8})\s+(\w+)", ln)
        if m:
            equ[m.group(2)] = int(m.group(1), 16)
        body = ln[40:] if len(ln) > 40 else ""
        code = body.split(";")[0].strip()
        low = code.lower()
        me = re.match(r"^(\w+):?\s*(\.equ|equ|=|\.set|set|==)\s*(.+)$", code, re.I)
        if me and me.group(1) not in equ:
            v = eval_expr(me.group(3), equ)
            if v is not None:
                equ[me.group(1)] = v
        m2 = re.match(r"^\s*\d+\s+([0-9A-F]{8})\s+([0-9A-F]+)\s", ln)
        if re.match(r"^(\w+:)?\s*\.(gpu|dsp)\b", low):
            cur = {"cpu": "GPU" if ".gpu" in low else "DSP", "org": None, "first": None, "last": None}
            blocks.append(cur)
            continue
        if re.match(r"^(\w+:)?\s*\.(68000|68k)\b", low):
            cur = None
            continue
        if cur is not None and re.match(r"^\.org\b", low):
            expr = code.split(None, 1)[1] if len(code.split(None, 1)) > 1 else ""
            cur["org"] = eval_expr(expr, equ)
            continue
        if cur is not None and m2:
            a = int(m2.group(1), 16)
            n = len(m2.group(2)) // 2
            md = re.match(r"^(\w+:)?\s*\.(dcb|ds)(\.([bwlpq]))?\s+([^,]+)", code, re.I)
            if md:  # the listing shows only the first bytes of a block
                cnt = eval_expr(md.group(5), equ)
                if cnt is not None:
                    n = cnt * {"b": 1, "w": 2, "l": 4, "p": 8, "q": 8}[(md.group(4) or "w").lower()]
            if cur["first"] is None:
                cur["first"] = a
            cur["last"] = max(cur["last"] or 0, a + n)
    res = []
    for b in blocks:
        if b["first"] is None:
            continue
        res.append({"src": src, "cpu": b["cpu"], "org": b["org"], "bytes": b["last"] - b["first"]})
    return res


def eval_expr(e, equ):
    e = e.strip()
    try:
        t = re.sub(r"\$([0-9A-Fa-f]+)", lambda m: str(int(m.group(1), 16)), e)
        t = re.sub(r"[A-Za-z_]\w*", lambda m: str(equ.get(m.group(0), "x")), t)
        if "x" in t or not re.match(r"^[\d\s+\-*/()<>|&]+$", t):
            return None
        return int(eval(t, {"__builtins__": {}}))
    except Exception:
        return None


RAM = {"GPU": (0xF03000, 0xF04000), "DSP": (0xF1B000, 0xF1D000)}


def b13scan(root, steps):
    script = None
    for c in (HERE / "b13scan.py", Path(os.environ.get("JAG_B13SCAN", "")) if os.environ.get("JAG_B13SCAN") else None):
        if c and c.exists():
            script = c
            break
    if not script:
        return None
    hits = []
    for s in steps:
        if s["kind"] != "asm" or not s["inputs"]:
            continue
        cwd = (root / s["cwd"]).resolve()
        r = subprocess.run([sys.executable, str(script), s["inputs"][0]], cwd=cwd, capture_output=True, text=True,
                           encoding="utf-8", errors="replace")
        for ln in (r.stdout or "").split("\n"):
            if ln.strip() and not ln.startswith("hits:"):
                hits.append(ln.strip())
    return hits


def profile(root, prog, frames):
    """68000 time per symbol (jagrun --profile) and the --audit lines"""
    jr = jag_tool("jagrun")
    d = root / "jagbuild"
    csv = d / "profile.csv"
    p = root / prog
    r = subprocess.run([jr, str(p), "--frames", str(frames), "--profile", str(csv), "--audit"], capture_output=True,
                       text=True, encoding="utf-8", errors="replace", timeout=1800)
    txt = (r.stdout + r.stderr)
    audit = []
    on = False
    for ln in txt.split("\n"):
        m = re.match(r"^Silicon audit:\s*(\d+)", ln)
        if m:
            on = int(m.group(1)) > 0
            continue
        if on and ln.strip().startswith(("Checked:", "Not checked")):
            on = False
        if on and ln.strip():
            audit.append(ln.rstrip())
    own = root / "jagbuild" / "sym" / (prog.replace("/", "_") + ".sym")
    syms = read_syms(own if own.exists() else p.with_suffix(".sym"))
    costs = {}
    total = 0
    if csv.exists():
        for ln in csv.read_text(encoding="utf-8", errors="replace").split("\n")[1:]:
            f = ln.split(",")
            if len(f) < 5 or f[0] != "68000" or f[1] == "STOP":
                continue
            try:
                pc, t = int(f[1], 16), int(f[4])
            except ValueError:
                continue
            total += t
            name = owner(syms, pc)
            costs[name] = costs.get(name, 0) + t
    shot = d / "shot.png"
    subprocess.run([jr, str(p), "--frames", str(min(frames, 300)), "--shot", str(shot)], capture_output=True,
                   timeout=900)
    return {"rc": r.returncode, "audit": audit[:40], "costs": costs, "total": total,
            "shot": shot.exists(), "out": txt[-3000:]}


def read_syms(s):
    s = Path(s)
    syms = []
    if s.exists():
        for ln in s.read_text(encoding="utf-8", errors="replace").split("\n"):
            m = re.match(r"^(\S+)\s+([0-9A-Fa-f]+)\s*$", ln)
            if m and "$" not in m.group(1) and not m.group(1).startswith((".", "L_")):  # local labels of libgcc
                syms.append((int(m.group(2), 16), m.group(1)))
    syms.sort()
    return syms


def owner(syms, pc):
    lo, hi = 0, len(syms) - 1
    best = None
    while lo <= hi:
        mid = (lo + hi) // 2
        if syms[mid][0] <= pc:
            best = syms[mid]
            lo = mid + 1
        else:
            hi = mid - 1
    return best[1] if best else f"${pc:06X}"


def c_functions(root, steps):
    names = set()
    for s in steps:
        if s["kind"] != "cc":
            continue
        try:
            t = (root / s["cwd"] / s["inputs"][0]).read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        t = re.sub(r"/\*.*?\*/|//[^\n]*", "", t, flags=re.S)
        for m in re.finditer(r"^[\w\s\*]*?\b(\w+)\s*\([^;{)]*\)\s*\{", t, re.M):
            if m.group(1) not in ("if", "while", "for", "switch", "return"):
                names.add(m.group(1))
    return names


# ------------------------------------------------------------------------------------------------ the import

def find_build(folder, target, args, vars_, notes):
    """the commands of the build: (kind, file, goal, commands)"""
    env = dict(os.environ)
    env.update(vars_)
    for n in ("GNUmakefile", "makefile", "Makefile"):
        p = folder / n
        if p.exists():
            mk = Make(p, vars_, guess_vars(p, folder, env))
            goal, cmds = mk.plan(target)
            notes += mk.notes
            flat = []
            for c in cmds:
                for cwd, argv, red, t in split_recipe(c, folder, c["oneshell"]):
                    k = classify(argv)
                    if k == "script":
                        flat += follow_script(cwd, argv, env, notes, t)
                    else:
                        flat.append((cwd, argv, red, t))
            return "make", p, goal, flat, mk
    for n in ("build.bat", "make.bat", "build.cmd", "build.ps1", "build.sh", "make.sh"):
        p = folder / n
        if p.exists():
            a = [target] if target else list(args)
            if n.endswith((".bat", ".cmd")):
                c = read_bat(p, a, env, notes)
            elif n.endswith(".ps1"):
                c = read_ps1(p, a, env, notes)
            else:
                c = read_sh(p, a, env, notes)
            return "script", p, target or "", [(cwd, argv, red, n) for cwd, argv, red in c], None
    raise ImportError_(f"no Makefile and no build script (build.bat, build.sh, build.ps1) in {folder}")


def follow_script(cwd, argv, env, notes, target):
    n = tool_name(argv[0])
    script = None
    rest = []
    if n in ("powershell", "pwsh"):
        for i, a in enumerate(argv):
            if a.lower() == "-file" and i + 1 < len(argv):
                script, rest = argv[i + 1], argv[i + 2:]
                break
    elif n in ("sh", "bash") and len(argv) > 1:
        script, rest = argv[1], argv[2:]
    elif n == "cmd":
        for i, a in enumerate(argv):
            if a.lower() in ("/c", "/k") and i + 1 < len(argv):
                script, rest = argv[i + 1], argv[i + 2:]
    elif argv[0].endswith((".sh", ".ps1")):
        script, rest = argv[0], argv[1:]
    if not script:
        notes.append(f"command not followed: {' '.join(argv)}")
        return []
    p = (cwd / script).resolve()
    if not p.exists():
        notes.append(f"script not found: {script}")
        return []
    if p.suffix.lower() == ".ps1":
        c = read_ps1(p, rest, env, notes)
    elif p.suffix.lower() in (".bat", ".cmd"):
        c = read_bat(p, rest, env, notes)
    else:
        c = read_sh(p, rest, env, notes)
    return [(cwd2, a, red, f"{target} ({p.name})") for cwd2, a, red in c]


def guess_vars(mkfile, folder, env):
    """environment variables the makefile uses as a path prefix but nobody set: look for the folder upwards"""
    text = mkfile.read_text(encoding="utf-8", errors="replace")
    for inc in re.findall(r"^\s*-?include\s+(\S+)", text, re.M):
        p = folder / inc
        if p.exists():
            text += p.read_text(encoding="utf-8", errors="replace")
    out = dict(env)
    out["_guessed"] = ""
    guessed = []
    for name in set(re.findall(r"\$\((\w+)\)/", text)):
        if name in out or re.search(rf"^\s*(override\s+)?{name}\s*[:?+]?=", text, re.M):
            continue
        rests = re.findall(rf"\$\({name}\)/([\w./-]+)", text)
        for up in list(folder.parents)[:4]:
            if rests and any((up / r).exists() for r in rests):
                out[name] = os.path.relpath(up, folder).replace("\\", "/")
                guessed.append(f"{name}={out[name]}")
                break
    out["_guessed"] = " ".join(guessed)
    return out


def snapshot(root, files, dest):
    n = 0
    for f in files:
        p = root / f
        if p.exists() and p.is_file():
            d = dest / f.replace("../", "_up_/")
            d.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(p, d)
            n += 1
    return n


LISTING = (".prn", ".lst", ".map", ".sym", ".txt")


def compare(root, files, dest):
    """byte comparison of the outputs (listings, maps and symbol files are text for people: not compared)"""
    res = []
    for f in files:
        if f.lower().endswith(LISTING):
            continue
        a, b = root / f, dest / f.replace("../", "_up_/")
        if not b.exists():
            continue
        if not a.exists():
            res.append((f, "missing", None))
            continue
        x, y = a.read_bytes(), b.read_bytes()
        if x == y:
            res.append((f, "same", len(x)))
        else:
            off = next((i for i in range(min(len(x), len(y))) if x[i] != y[i]), min(len(x), len(y)))
            res.append((f, "differs", (off, len(x), len(y))))
    return res


GEN_PY = r'''r"""Build of this project with the Jaguar tools, written by jagimport.py from {src} ({when}).

python jagbuild.py           build (the same commands as before, rmac -> jagasm, rln -> jaglink, C -> jagc)
python jagbuild.py run       build and start {prog} in the emulator jagemu
python jagbuild.py test      build and run 300 fields headless in jagrun: jagbuild/shot.png
python jagbuild.py cart      build and make a cartridge image of the .cof in jagbuild/ (tools/cofcart.py)
python jagbuild.py compare   build and compare with jagbuild/ref (old tools) and jagbuild/shipped (files that were
                             in the folder before the import)
The steps below can be edited. The tools: JAGTOOLS (the jaguar-tools folder) or {tools}.
"""
import os
import sys
from pathlib import Path

TOOLS = os.environ.get("JAGTOOLS") or {tools!r}
sys.path.insert(0, str(Path(TOOLS) / "tools"))
import jagimport  # noqa: E402

PROGRAM = {prog!r}
STEPS = {steps}

if __name__ == "__main__":
    sys.exit(jagimport.project_main(Path(__file__).resolve().parent, STEPS, PROGRAM, sys.argv[1:]))
'''


def project_main(root, steps, prog, argv):
    """jagbuild.py: build, run, test, cart, compare"""
    cmd = argv[0] if argv else "build"
    os.environ.setdefault("JAGTOOLS", str(tools_root()))
    gcc = os.environ.get("JAGGCC")
    r = Runner(root, "jag", gcc=gcc)
    res = r.run(steps)
    bad = [x for x in res if x[1] == "failed"]
    for s, txt in r.messages:
        print(txt)
    for i, st, txt in res:
        if st in ("failed", "skipped"):
            print(f"{st}: {steps[i]['orig']}\n  {txt}")
    if bad:
        return 1
    print(f"built: {prog}")
    emu = None
    if cmd == "run":
        try:
            emu = jag_tool("jagemu")
        except ImportError_:            # Linux and macOS packages have no emulator window
            print("jagemu, the emulator window, is not in this package: running 300 fields without a window in jagrun")
    if emu:
        subprocess.run([emu, str(root / prog)])
    elif cmd in ("run", "test"):
        r2 = subprocess.run([jag_tool("jagrun"), str(root / prog), "--frames", "300", "--shot",
                             str(root / "jagbuild" / "shot.png")], capture_output=True, text=True)
        print((r2.stdout + r2.stderr).strip()[-2000:])
    elif cmd == "cart":
        if not prog.lower().endswith(".cof"):
            print("cart: the program is not a .cof; it is already " + prog)
            return 0
        sys.path.insert(0, str(HERE))
        from cofcart import make_cart
        out = root / "jagbuild" / (Path(prog).stem + ".j64")  # not next to the program: the build may own that name
        out.parent.mkdir(exist_ok=True)
        make_cart(root / prog, out)
    elif cmd == "compare":
        for name in ("ref", "shipped"):
            for f, st, info in compare(root, all_outputs(steps), root / "jagbuild" / name):
                print(f"{name}: {f}: {st}" + (f" at byte {info[0]} ({info[1]} / {info[2]} bytes)"
                                               if st == "differs" else ""))
    return 0


def main():
    ap = argparse.ArgumentParser(description="Import a Makefile/rmac/rln/gcc project into the Jaguar tools")
    ap.add_argument("folder")
    ap.add_argument("--target")
    ap.add_argument("--arg", action="append", default=[])
    ap.add_argument("--var", action="append", default=[])
    ap.add_argument("--ref-tools", action="append", default=[])
    ap.add_argument("--frames", type=int, default=300)
    ap.add_argument("--no-run", action="store_true")
    a = ap.parse_args()
    folder = Path(a.folder).resolve()
    if not folder.is_dir():
        sys.exit(f"jagimport: not a folder: {folder}")
    try:
        return do_import(folder, a)
    except ImportError_ as e:
        sys.exit(f"jagimport: {e}")


def do_import(folder, a):
    if (folder / "build.py").exists() and "jagnew" in (folder / "build.py").read_text(encoding="utf-8",
                                                                                      errors="replace")[:400]:
        print(f"{folder.name}: already a project of the Jaguar tools (build.py from jagnew), nothing to import")
        return 0
    vars_ = dict(v.split("=", 1) for v in a.var)
    notes = []
    kind, bfile, goal, cmds, mk = find_build(folder, a.target, a.arg, vars_, notes)
    guessed = mk.vars.get("_guessed", ("", ""))[1] if mk else ""
    steps = to_steps(cmds, folder, notes)
    if not steps:
        raise ImportError_(f"{bfile.name}: no build commands found for '{goal}'")
    gcc = os.environ.get("JAGGCC")
    jb = folder / "jagbuild"
    jb.mkdir(exist_ok=True)
    # C: jagc where it can, gcc for floating point when a gcc is there
    fl = float_check(folder, steps)
    for s, st, msg in fl:
        if st == "float" and gcc:
            s["use"] = "gcc"
    outs = all_outputs(steps)
    if (jb / "shipped").exists():  # imported before: the first copy is the one from before any import
        nship = sum(1 for f in outs if (jb / "shipped" / f.replace("../", "_up_/")).exists())
    else:
        nship = snapshot(folder, outs, jb / "shipped")
    # build with the old tools
    ref_dirs = [str(Path(d).resolve()) for d in a.ref_tools]
    ref = Runner(folder, "ref", ref_dirs)
    ref_res = ref.run(steps)
    ref_ok = all(st in ("ok", "kept", "skipped") for _, st, _ in ref_res) and any(
        st == "ok" and steps[i]["kind"] in ("asm", "link", "cc") for i, st, _ in ref_res)
    if ref_ok:
        if (jb / "ref").exists():
            shutil.rmtree(jb / "ref")
        snapshot(folder, outs, jb / "ref")
    # build with the Jaguar tools (the shipped files first back, so that "kept" steps see them)
    restore(folder, outs, jb / "shipped")
    jr = Runner(folder, "jag", gcc=gcc)
    jag_res = jr.run(steps)
    jag_ok = not any(st == "failed" for _, st, _ in jag_res) and len(jag_res) == len(steps)
    cmp_ref = compare(folder, outs, jb / "ref") if ref_ok else []
    cmp_ship = compare(folder, finals(steps), jb / "shipped") if jag_ok else []
    prog = program_of(folder, steps) if jag_ok else None
    # analysis
    blocks = risc_blocks(folder, steps) if jag_ok else []
    b13 = b13scan(folder, steps)
    warn = []
    for s, txt in jr.messages:
        for ln in txt.split("\n"):
            if "warning" in ln.lower():
                warn.append(ln.strip())
    prof = None
    if prog and not a.no_run:
        prof = profile(folder, prog, a.frames)
    # write the project files
    tools = str(tools_root())
    (folder / "jagbuild.py").write_bytes((GEN_PY.format(src=bfile.name + (f" {goal}" if goal else ""),
                                                      when=__import__("datetime").date.today().isoformat(),
                                                      prog=prog or "", tools=tools,
                                                      steps=pprint.pformat(steps, width=116, sort_dicts=False))).encode())
    (folder / "jagbuild.bat").write_bytes("@python \"%~dp0jagbuild.py\" %*\r\n".encode())
    (folder / "jagbuild.sh").write_bytes('#!/bin/sh\nexec python3 "$(dirname "$0")/jagbuild.py" "$@"\n'.encode())
    rep = report(folder, bfile, goal, kind, steps, guessed, notes, ref_res, jag_res, ref_ok, jag_ok, cmp_ref,
                 cmp_ship, nship, prog, fl, gcc, blocks, b13, warn, prof, c_functions(folder, steps))
    (folder / "IMPORT.md").write_bytes(rep.encode())
    print(summary(folder, steps, ref_ok, jag_ok, cmp_ref, cmp_ship, prog, fl, warn, blocks, prof))
    print(f"report: {folder / 'IMPORT.md'}; build again with: python jagbuild.py [build|run|test|cart|compare]")
    return 0 if jag_ok else 1


def restore(root, files, src):
    for f in files:
        b = src / f.replace("../", "_up_/")
        if b.exists():
            shutil.copy2(b, root / f)


def summary(folder, steps, ref_ok, jag_ok, cmp_ref, cmp_ship, prog, fl, warn, blocks, prof):
    same = sum(1 for _, st, _ in cmp_ref if st == "same")
    ship_same = sum(1 for _, st, _ in cmp_ship if st == "same")
    lines = [f"{folder.name}: {len(steps)} build steps, Jaguar tools build: {'ok' if jag_ok else 'FAILED'}"]
    if ref_ok:
        lines.append(f"  old tools: {same} of {len(cmp_ref)} outputs byte-identical")
    else:
        lines.append("  old tools: not available or failed, no reference build")
    if cmp_ship:
        lines.append(f"  files shipped in the folder: {ship_same} of {len(cmp_ship)} byte-identical")
    if prog:
        lines.append(f"  program: {prog}")
    nf = sum(1 for _, st, _ in fl if st == "float")
    if fl:
        lines.append(f"  C files: {len(fl)}, {nf} with floating point")
    over = [b for b in blocks if b["org"] is not None and b["org"] + b["bytes"] > RAM[b["cpu"]][1]]
    lines.append(f"  hardware trap warnings: {len(warn)}, GPU/DSP blocks over the local RAM: {len(over)}")
    if prof and prof["costs"]:
        top = sorted(prof["costs"].items(), key=lambda x: -x[1])[:3]
        lines.append("  68000 time: " + ", ".join(f"{n} {100 * c / max(prof['total'], 1):.0f} %" for n, c in top))
    return "\n".join(lines)


def report(folder, bfile, goal, kind, steps, guessed, notes, ref_res, jag_res, ref_ok, jag_ok, cmp_ref, cmp_ship,
           nship, prog, fl, gcc, blocks, b13, warn, prof, cfuncs):
    L = [f"# Import of {folder.name}", ""]
    L.append(f"Read from `{bfile.name}`" + (f", target `{goal}`" if goal else "") + f": {len(steps)} build steps.")
    if guessed:
        L.append(f"Variables not set anywhere, taken from the folders above: `{guessed}` (override with --var).")
    L.append("")
    L.append("Build again: `python jagbuild.py` (also `run`, `test`, `cart`, `compare`); `jagbuild.bat` and "
             "`jagbuild.sh` do the same.")
    if nship:
        L.append(f"{nship} files that the build overwrites were in the folder before; copies are in "
                 "`jagbuild/shipped`.")
    L.append("")
    L.append("## Build steps")
    L.append("")
    L.append("| # | Command (as before) | Jaguar tools | Old tools | Jaguar tools result |")
    L.append("|---|---|---|---|---|")
    rr = {i: st for i, st, _ in ref_res}
    jj = {i: (st, t) for i, st, t in jag_res}
    for i, s in enumerate(steps):
        new = {"asm": "jagasm", "link": "jaglink", "cc": "gcc + elf2aout" if s.get("use") == "gcc" else "jagc + jagasm",
               "cat": "Python", "copy": "Python", "move": "Python", "truncate": "Python", "mkdir": "Python",
               "touch": "Python", "rm": "(not run)", "skip": "(not run)", "other": "**not supported**"}[s["kind"]]
        o = s["orig"].replace("|", "\\|")
        if len(o) > 110:
            o = o[:107] + "..."
        st = jj.get(i, ("not reached", ""))[0]
        L.append(f"| {i + 1} | `{o}` | {new} | {rr.get(i, '-')} | {st} |")
    L.append("")
    L.append("## Byte comparison")
    L.append("")
    if ref_ok:
        same = [f for f, st, _ in cmp_ref if st == "same"]
        L.append(f"Against the old tools (`jagbuild/ref`): {len(same)} of {len(cmp_ref)} outputs byte-identical.")
        for f, st, info in cmp_ref:
            if st != "same":
                L.append(f"- `{f}`: {st}" + (f" from byte {info[0]} ({info[1]} bytes now, {info[2]} before)"
                                            if st == "differs" else ""))
    else:
        L.append("No build with the old tools (not found or failed): pass their folder with `--ref-tools DIR`.")
    if cmp_ship:
        same = [f for f, st, _ in cmp_ship if st == "same"]
        L.append(f"Against the program files that were in the folder: {len(same)} of {len(cmp_ship)} identical.")
        for f, st, info in cmp_ship:
            if st != "same":
                L.append(f"- `{f}`: {st}" + (f" from byte {info[0]} ({info[1]} bytes now, {info[2]} before)"
                                            if st == "differs" else "") + "; the shipped file may come from another "
                         "version of the sources or other options")
    L.append("")
    L.append("## What the Jaguar tools cannot do here")
    L.append("")
    unsup = [(i, s) for i, s in enumerate(steps) if s["kind"] == "other"]
    fails = [(i, t) for i, st, t in jag_res if st == "failed"]
    if not unsup and not fails and not notes:
        L.append("Nothing: every step runs with the Jaguar tools.")
    for i, s in unsup:
        kept = jj.get(i, ("", ""))[0] == "kept"
        L.append(f"- step {i + 1} `{s['orig'][:80]}`: {s.get('why', '')}"
                 + ("; its output file was in the folder and is used as it is" if kept else ""))
    for i, t in fails:
        L.append(f"- step {i + 1} failed with the Jaguar tools:")
        L.append("")
        L.append("```")
        L += t.split("\n")[:15]
        L.append("```")
    for n in notes:
        L.append(f"- {n}")
    L.append("")
    if fl:
        L.append("## C sources")
        L.append("")
        for s, st, msg in fl:
            f = s["inputs"][0]
            if st == "ok":
                L.append(f"- `{f}`: jagc compiles it.")
            elif st == "float":
                where = ", ".join(sorted(set(re.findall(r":(\d+):", msg))))
                L.append(f"- `{f}`: floating point (line {where}). The 68000 has no FPU and soft float is slow: "
                         "rewrite in fixed point (16.16 in an int32_t; faster on the Jaguar). If that is not "
                         "possible, an m68k-elf gcc builds this file: set JAGGCC "
                         + ("(used for this import)." if gcc else "(not set for this import, the file was not built)."))
            else:
                first = msg.split("\n")[0][:200]
                L.append(f"- `{f}`: jagc stops: `{first}`")
        L.append("")
    L.append("## Hardware traps")
    L.append("")
    if warn:
        L.append(f"jagasm warns {len(warn)} times (known Tom/Jerry bugs in GPU/DSP code):")
        L.append("")
        L += [f"- {w}" for w in warn[:30]]
        if len(warn) > 30:
            L.append(f"- ... {len(warn) - 30} more")
    else:
        L.append("jagasm: no warnings for known Tom/Jerry bugs in the GPU/DSP code.")
    if b13 is not None:
        L.append(f"b13scan (bug 13 and late writers): {len(b13)} places." if b13 else "b13scan: no places.")
        L += [f"- {h}" for h in b13[:20]]
    if prof is not None:
        if prof["audit"]:
            L.append("")
            L.append(f"jagrun --audit over the run:")
            L.append("")
            L.append("```")
            L += prof["audit"]
            L.append("```")
        else:
            L.append("jagrun --audit: nothing reported.")
    L.append("")
    L.append("## GPU and DSP code against the local RAM")
    L.append("")
    if blocks:
        L.append("| Source | Processor | .org | Bytes | Fits |")
        L.append("|---|---|---|---:|---|")
        for b in blocks:
            lo, hi = RAM[b["cpu"]]
            org = f"${b['org']:06X}" if b["org"] is not None else "?"
            fits = "?" if b["org"] is None else (
                "yes" if lo <= b["org"] and b["org"] + b["bytes"] <= hi else
                f"**no**: ends at ${b['org'] + b['bytes']:06X}, the RAM ends at ${hi:06X}")
            L.append(f"| `{b['src']}` | {b['cpu']} | {org} | {b['bytes']} | {fits} |")
        L.append("")
        L.append("Blocks are counted on their own (code that is copied in at different times shares the RAM).")
    else:
        L.append("No `.gpu` / `.dsp` blocks in the rmac sources.")
    L.append("")
    L.append("## Candidates for jc")
    L.append("")
    if prof is None:
        L.append("No emulator run (no program or --no-run).")
    elif not prof["costs"]:
        L.append("The 68000 profile is empty (the program did not run on the 68000 or jagrun failed).")
    else:
        tot = max(prof["total"], 1)
        ranked = sorted(prof["costs"].items(), key=lambda x: -x[1])
        cands = [(n, c) for n, c in ranked if n in cfuncs][:3] if cfuncs else ranked[:3]
        L.append("68000 time over the run (jagrun --profile, idle STOP not counted), the most expensive places:")
        L.append("")
        L.append("| Function or label | Share of the 68000's work |")
        L.append("|---|---:|")
        for n, c in ranked[:8]:
            L.append(f"| `{n}` | {100 * c / tot:.1f} % |")
        L.append("")
        if cands:
            L.append("Candidates to move to Tom as jc functions (" + (
                "C keeps calling them through jc_gpu_call" if cfuncs else
                "the 68000 code calls them through jc_gpu_call, or the blitter takes over fills and copies")
                + "; see docs/program-build.md and examples/mix.c):")
            L.append("")
            for n, c in cands:
                L.append(f"- `{n}`: {100 * c / tot:.1f} % of the 68000's work")
            L.append("")
            L.append("Worth it for loops over arrays, pixels, sound or maths; not for code that mostly waits for the "
                     "hardware. `tools/speedcheck.py` shows C against jc for typical jobs.")
    L.append("")
    return "\n".join(L)


if __name__ == "__main__":
    sys.exit(main())
