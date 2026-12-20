set pagination off
target remote :1234
set $h = 0x8000000 + 0x13F450 + 0x80
printf "before %f %f %f\n", *(float*)$h, *(float*)($h+4), *(float*)($h+8)
set *(float*)($h) = 150.8
set *(float*)($h+4) = 102.4
set *(float*)($h+8) = 32.3
detach
