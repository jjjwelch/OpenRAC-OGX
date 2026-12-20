#!/bin/bash
# press.sh KEY [hold_ms] : press a key in the xemu window
export DISPLAY=:7
W=$(xdotool search --name xemu | head -1)
xdotool windowactivate --sync $W 2>/dev/null; xdotool windowfocus $W 2>/dev/null
xdotool keydown --window $W "$1"; sleep $(python3 -c "print(${2:-250}/1000)"); xdotool keyup --window $W "$1"
