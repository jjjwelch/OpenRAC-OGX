# Testing the Xbox build in xemu

The Xbox build runs in [xemu](https://github.com/xemu-project/xemu) with the user's Cerbios BIOS
(Cerbios V3.1.0 Generic). A 128 MB console places the game's RAM above the 64 MB the graphics
chip can read. A stock BIOS leaves xemu's kernel 64 MB: the high-memory search is skipped there,
and the game's RAM is placed in the top half of that 64 MB. Whether the boot working set then
fits has to be checked on that machine; nothing game-derived is kept here.

- Build xemu from source (`./build.sh`), with keycodemapdb and the berkeley-softfloat/testfloat
  wraps pointed at QEMU's GitHub mirrors and the system's libxxhash, nlohmann-json and
  tomlplusplus, where wrapdb.mesonbuild.com and gitlab.com cannot be reached.
- Pack a disc with XboxDev/extract-xiso (`extract-xiso -c disc rac1.iso`): `default.xbe` and
  `data/` (iso_data/rac1 with SCES_509.16, SYSTEM.CNF, IOPRP243.IMG, sectors.tsv, buildinfo.json,
  lumps/; xbox/ with the level_NN.xlv files, movies/, music/). Hard links keep it cheap.
- `xemu.toml.example`: BIOS, MCPX, HDD, disc, 128 MB, composite AV pack, keyboard as pad 1.
- `run.sh XBE`: swap a same-sized XBE into the disc (`swapxbe.py`), boot under Xvfb with
  llvmpipe and a dummy audio driver, and press through the title, the save questions and the
  intro to Veldin. `press.sh KEY [ms]`, `combo.sh KEY KEY`, `shot.sh FILE`: input and screenshots
  (Return Start, a/b/x/y, arrows D-pad, e/s/d/f left stick, i/j/k/l right stick, 1 White, 2 Black,
  BackSpace Back).
- xemu's gdb stub (`-s`, port 1234) reads and writes game memory (PS2 address + 0x8000000):
  `read_hero.gdb` prints Ratchet and the camera (PAL level 0), `teleport.gdb` moves Ratchet (the
  hero's position at 0x13F450 + 0x80). The renderer's debug view is `g_debug` in world_d3d.c
  (its address from `llvm-nm`); views 5-7 exist only for a debugger.
