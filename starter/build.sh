#!/bin/sh
# Build build/start.cof (load and run address $4000) with jagasm and jaglink from the Jaguar tools download.
# "./build.sh run" also starts it in the emulator jagemu.
# "./build.sh cart" also builds build/start.j64, a cartridge image (program in the cartridge at $802000,
# variables in RAM at $4000), with jagcart's signed boot block so that a real console starts it (GameDrive,
# burned cartridge).
# For Linux, macOS and, on Windows, Git Bash or MSYS2 (build.bat is for the command prompt).
# They are looked for in $JAGTOOLS/bin, in ../bin (this folder inside jaguar-tools),
# in ../jaguar-tools/bin (this folder next to jaguar-tools) and then on the PATH.
# build/start.lst (listing) and build/start.sym (symbols) next to the program give jagrun the labels and source lines.
set -e
cd "$(dirname "$0")"
T=
for d in "$JAGTOOLS/bin" ../bin ../jaguar-tools/bin; do
  if [ -z "$T" ] && { [ -e "$d/jagasm" ] || [ -e "$d/jagasm.exe" ]; }; then T="$d/"; fi
done
mkdir -p build
"${T}jagasm" -fb -4 -lbuild/start.lst -o build/start.o start.s
"${T}jaglink" -a 4000 x x -rq -w -e -o build/start.cof build/start.o
echo "built build/start.cof"
if [ "$1" = run ]; then
  if command -v "${T}jagemu" >/dev/null 2>&1; then "${T}jagemu" build/start.cof
  else
    echo "jagemu, the emulator window, is not in this package: running 300 fields without a window in jagrun"
    "${T}jagrun" build/start.cof --frames 300 --shot build/start.png
  fi
fi
if [ "$1" = cart ]; then
  "${T}jaglink" -a 802000 x 4000 -rq -w -n -o build/start.abs build/start.o
  "${T}jagcart" --size 0x200000 --boot --put 0x802000 build/start.abs -o build/start.j64
  echo "built build/start.j64"
fi
