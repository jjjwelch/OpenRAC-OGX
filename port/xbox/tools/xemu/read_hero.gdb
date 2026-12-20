set pagination off
target remote :1234
set $hero = *(unsigned int*)(0x8000000 + 0x160098)
printf "hero %x\n", $hero
printf "hero pos %f %f %f\n", *(float*)(0x8000000+$hero+0x10), *(float*)(0x8000000+$hero+0x14), *(float*)(0x8000000+$hero+0x18)
printf "cam pos %f %f %f\n", *(float*)(0x8000000+0x166EC0), *(float*)(0x8000000+0x166EC4), *(float*)(0x8000000+0x166EC8)
detach
