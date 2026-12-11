# The `.jdb` format (symbol and line table, version 1)

Text file, one entry per line, fields separated by spaces, addresses in hexadecimal without `$`.

```
JDB 1
SRCFILE <path.jc>
FUNC <name> <gpu|dsp> <start> <end> <line> <endline>
DATA <name> <address> <bytes>
LINE <address> <function> <line>
SRC <line> <source text>
ORIGIN <line> <path.jc> <line in that file>
PRED <function> <cycles>
```

- `PRED` only for a program build (`--build`): jagcc's prediction for one complete call of the entry function
  (including the frame), for comparison with `jagcc profil`.
- `LINE` per instruction word; line 0 = inserted by the compiler (frame, guards).
- Reading: `jagcc annotate X.jdb` reads a jagrun trace (`--gpu-trace`, `--dsp-trace`, lines `GPU xxxxxx ...` or
  `PC $xxxxxx`) from stdin and appends `<- function+offset line n: source text`.

Example:

```
jagrun abnahme_gpu.cof --console --frames 3000 --gpu-trace 5480 14 | grep ^GPU | jagcc annotate abnahme_gpu.jdb
GPU F03398 5480 op21  2281720 (+0)  ...   <- mittel+30 line 41: return s / n;
```

(The exact wording of the appended annotation is whatever the installed jagcc prints.)

## Profile from an emulator run

`jagcc profil X.jdb [N]` reads the trace `jagrun --gpu-trace - COUNT` (or `--dsp-trace`, `-` = from the first
instruction) from stdin and assigns to each instruction the cycles until the next one. Output: cycles, share,
instructions, calls and cycles per call for each function, next to the prediction from `PRED`, plus the N most
expensive source lines. Convenient:

```
python tools/jcbuild.py examples/demo.jc --profile 100000 --frames 5
```

writes `build/demo_profil.md` for Tom and Jerry. demo: main 552 cycles in the run (plus 42 in the frame), predicted
592 including the frame; dsp_main 538, predicted 559.

`ORIGIN` appears only with `import`: `<line>` in `FUNC`, `LINE` and `SRC` counts in the combined text (the imported
file stands at the place of its `import` line), and `ORIGIN` gives the file and line a used line comes from. Lines
without `ORIGIN` are from `SRCFILE`, but shifted by the imported text before them.
