# Rumble (from Promises/rac1-rumble)

Henning Berge's rumble mod for OpenRAC (<https://github.com/Promises/rac1-rumble>, 1.0.2 at 54ece1c0),
GPL-3.0-or-later; `src/actuator.c` and `.h`, which it copies from OpenRAC's rac2-decomp, are GPL-3.0-only
(LICENSE, THIRD_PARTY_NOTICES.md). Its patterns and what they follow are used as they are, unchanged.

Left out: `mod.cpp`, the part that talks to a mod loader, which the Xbox build has not. Its place is taken by
`xbox/game/rumble.cpp`; the motors are driven in `xbox/platform/pad_xbox.c`, and the option is
`xbox/game/controls.c`.
