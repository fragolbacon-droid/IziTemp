#!/bin/sh
# Build IziTemp.exe with w64devkit (or any MinGW-w64 toolchain).
windres izitemp.rc -O coff -o izitemp.res.o &&
gcc -O2 -s -mwindows -o IziTemp.exe izitemp.c izitemp.res.o \
    -lole32 -loleaut32 -lwbemuuid -lgdi32 -ladvapi32 -lshell32 -lcomdlg32 -lpdh -lcomctl32 \
    -lmfplat -lmfreadwrite -lm
