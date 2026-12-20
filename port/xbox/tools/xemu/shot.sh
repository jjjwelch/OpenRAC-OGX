#!/bin/bash
xwd -root -display :7 | convert xwd:- -crop 640x480+192+144 "$1"
