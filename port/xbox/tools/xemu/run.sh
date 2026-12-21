#!/bin/bash
# run.sh XBE : boot XBE in xemu and get to Veldin gameplay
X=/tmp/xemu
pkill -f qemu-system-i386; while pgrep -f qemu-system-i386 >/dev/null; do sleep 1; done; sleep 1
if ! python3 $X/swapxbe.py $X/rac1.iso $X/disc/default.xbe "$1"; then
  cp "$1" $X/disc/default.xbe && rm -f $X/rac1.iso $X/rac1.iso.xbe_offset && $X/extract-xiso/build/extract-xiso -c $X/disc $X/rac1.iso >/dev/null || exit 1
fi
pgrep Xvfb >/dev/null || (Xvfb :7 -screen 0 1024x768x24 >$X/xvfb.log 2>&1 &)
cd $X/run; export DISPLAY=:7 LIBGL_ALWAYS_SOFTWARE=1 SDL_AUDIODRIVER=dummy
nohup /home/claude/xemu-project/xemu/build/qemu-system-i386 -config_path $X/run/xemu.toml -monitor unix:$X/mon,server,nowait -s > $X/xemu.log 2>&1 &
sleep 95; $X/press.sh Return 300; sleep 8; $X/press.sh a 300; sleep 8; $X/press.sh y 300; sleep 6; $X/press.sh a 300; sleep 12
for i in 1 2 3; do $X/press.sh Return 300; sleep 6; done; sleep 30
$X/shot.sh $X/shots/run_level.png
gdb-multiarch -batch -x $X/rd.gdb 2>&1 | grep -E "hero pos|cam"
