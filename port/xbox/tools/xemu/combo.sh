#!/bin/bash
export DISPLAY=:7
W=$(xdotool search --name xemu | head -1)
xdotool windowactivate --sync $W 2>/dev/null
xdotool keydown --window $W "$1"; xdotool keydown --window $W "$2"; sleep 0.4; xdotool keyup --window $W "$2"; xdotool keyup --window $W "$1"
