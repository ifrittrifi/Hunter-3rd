#!/bin/sh
# Start the game paused, waiting for commands from port/drive.py.
cd "$(dirname "$0")/.."; mkdir -p run work/ovl; cd run; rm -f fifo *.ppm; mkfifo fifo
PSP_HLE_TRACE=${TRACE:-} PES6_DISC_ISO=../iso/game.iso MHP_FIFO=fifo MHP_END=100000000 MHP_EVERY=100000000 nohup ../port/out/mhphost ../dump/EBOOT.elf > run.log 2>&1 &
