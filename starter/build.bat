@echo off
rem Build build\start.cof (load and run address $4000) with jagasm and jaglink from the Jaguar tools download.
rem "build.bat run" also starts it in the emulator jagemu.
rem "build.bat cart" also builds build\start.j64, a cartridge image (program in the cartridge at $802000,
rem variables in RAM at $4000), with jagcart's signed boot block so that a real console starts it (GameDrive,
rem burned cartridge).
rem The tools are looked for in %JAGTOOLS%\bin, in ..\bin (this folder inside jaguar-tools),
rem in ..\jaguar-tools\bin (this folder next to jaguar-tools) and then on the PATH.
rem build\start.lst (listing) and build\start.sym (symbols) next to the program give jagrun the labels and source lines.
setlocal
set "T="
if defined JAGTOOLS if exist "%JAGTOOLS%\bin\jagasm.exe" set "T=%JAGTOOLS%\bin\"
if not defined T if exist "%~dp0..\bin\jagasm.exe" set "T=%~dp0..\bin\"
if not defined T if exist "%~dp0..\jaguar-tools\bin\jagasm.exe" set "T=%~dp0..\jaguar-tools\bin\"
cd /d "%~dp0"
if not exist build mkdir build
"%T%jagasm" -fb -4 -lbuild\start.lst -o build\start.o start.s || exit /b 1
"%T%jaglink" -a 4000 x x -rq -w -e -o build\start.cof build\start.o || exit /b 1
echo built build\start.cof
if /i "%~1"=="run" "%T%jagemu" build\start.cof
if /i not "%~1"=="cart" exit /b 0
"%T%jaglink" -a 802000 x 4000 -rq -w -n -o build\start.abs build\start.o || exit /b 1
"%T%jagcart" --size 0x200000 --boot --put 0x802000 build\start.abs -o build\start.j64 || exit /b 1
echo built build\start.j64
