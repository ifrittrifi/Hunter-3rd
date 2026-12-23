#!/bin/sh
# Compile changed generated files and link port/out/mhphost.
set -eu
cd "$(dirname "$0")/.."
W=work; P=third_party/psprecomp
mkdir -p $W/obj port/out
export CF="-O1 -g0 -w -foptimize-sibling-calls -fno-var-tracking -fno-strict-aliasing -fwrapv -I$P/include -I$W/generated"
for f in $W/generated/*.c; do o=$W/obj/$(basename "$f" .c).o; [ "$o" -nt "$f" ] || echo "$f"; done |
    xargs -r -P"$(nproc)" -I{} sh -c 'gcc $CF -c "$1" -o work/obj/$(basename "$1" .c).o' _ {}
gcc -O1 -I$P/include -c port/host/host.c -o $W/obj/host.o
gcc -O1 -I$P/include -c port/hle/mhp_hle.c -o $W/obj/mhp_hle.o
gcc -O1 -I$P/include -c port/hle/mhp_at3.c -o $W/obj/mhp_at3.o
gcc -O1 -c port/host/at3_codec_pc.c -o $W/obj/at3_codec_pc.o
gcc $W/obj/*.o $W/build/libpsprecomp.a -lm -lpthread -o port/out/mhphost
