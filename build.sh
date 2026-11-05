#!/bin/sh
set -e
cd "$(dirname "$0")"
ZIG="python3 -m ziglang"
T=x86_64-windows-gnu
mkdir -p build out
for f in denoise celt_lpc kiss_fft pitch rnn rnn_data rnn_reader; do
  $ZIG cc -target $T -O2 -c rnnoise/src/$f.c -Irnnoise/include -o build/$f.o
done
$ZIG c++ -target $T -O2 -std=c++17 -municode -Wl,--subsystem,windows -Irnnoise/include \
  src/main.cpp src/app.rc build/*.o -o out/LiteMixer.exe \
  -lole32 -luuid -lcomctl32 -lshell32 -luser32 -lgdi32 -ladvapi32 -s
ls -la out/LiteMixer.exe
