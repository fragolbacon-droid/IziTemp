#!/bin/sh
# Build IziTemp.exe with w64devkit (or any MinGW-w64 toolchain).
# If this folder is called "source", the exe goes into the folder above it;
# otherwise it is built right here.
cd "$(dirname "$0")" || exit 1
out=.
[ "$(basename "$(pwd)")" = source ] && out=..
windres izitemp.rc -O coff -o izitemp.res.o &&
gcc -O2 -s -mwindows -o "$out/IziTemp.exe" izitemp.c izitemp.res.o \
    -lole32 -loleaut32 -lwbemuuid -lgdi32 -ladvapi32 -lshell32 -lcomdlg32 -lpdh -lcomctl32 \
    -lmfplat -lmfreadwrite -lm &&
rm -f izitemp.res.o &&
echo "Built $out/IziTemp.exe"
