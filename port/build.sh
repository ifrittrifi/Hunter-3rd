#!/bin/sh
# Full PC build. Needs dump/EBOOT.elf (your own decrypted EBOOT) and iso/game.iso.
set -eu
cd "$(dirname "$0")/.."
mkdir -p work/generated work/ovl work/gen_ovl run port/out
cmake -S third_party/psprecomp -B work/build -DCMAKE_C_STANDARD_LIBRARIES=-lm
cmake --build work/build -j"$(nproc)"
[ -f work/seeds.txt ] || cp seeds.txt work/seeds.txt
ALLEGREX_SEEDS=work/seeds.txt work/build/tools/allegrexrecomp/allegrexrecomp emit dump/EBOOT.elf work/generated
python3 -I port/patch.py work/generated
python3 -I port/overlays.py
sh port/build_host.sh
