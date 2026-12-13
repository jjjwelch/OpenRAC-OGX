/* Force-included (-include) in every C/C++ file of the original Xbox build.
 *
 * The Xbox is i686 (Pentium III): clang has no __int128 there, but it does have
 * _BitInt(128), 16 bytes, with the arithmetic done inline. The runtime and
 * hostgen's output use __int128 only for the EE's 128-bit registers (quadword
 * copies, MMI), so the name is mapped instead of changing upstream code.
 */
#ifndef OPENRAC_XBOX_COMPAT_H
#define OPENRAC_XBOX_COMPAT_H

#if defined(OPENRAC_XBOX) && !defined(__SIZEOF_INT128__)
#define __int128 _BitInt(128)
#endif

#endif
