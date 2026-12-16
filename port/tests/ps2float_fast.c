/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * The Xbox build's inline add/sub/mul fast paths (openrac/ps2float.h) against the exact
 * functions, bit for bit, on 80 million operand pairs (ordinary, near exponents, cancelling,
 * near the top and the bottom of the range). Not part of the CMake build (the fast paths are the
 * Xbox's); on a 32-bit x86 host:
 *   clang++ -std=c++20 -O2 -m32 -march=pentium3 -mfpmath=sse -Iport -Iport/runtime/include \
 *       -c port/runtime/ps2float.cpp port/common/ps2_float.cpp
 *   clang -O2 -m32 -march=pentium3 -mfpmath=sse -DOPENRAC_XBOX=1 -Iport/runtime/include \
 *       port/tests/ps2float_fast.c ps2float.o ps2_float.o -lstdc++ -lm && ./a.out
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <xmmintrin.h>
#include "openrac/ps2float.h"
#undef openrac_ps2_add
#undef openrac_ps2_sub
#undef openrac_ps2_mul
static uint32_t rnd(void){ static uint64_t x=88172645463325252ull; x^=x<<13; x^=x>>7; x^=x<<17; return (uint32_t)x; }
static float F(uint32_t u){float f; memcpy(&f,&u,4); return f;}
static uint32_t B(float f){uint32_t u; memcpy(&u,&f,4); return u;}
int main(void){
  _mm_setcsr(0x1f80 | 0x6000 | 0x8000);
  long bad=0,n=0;
  for(long i=0;i<80000000;i++){
    uint32_t a=rnd(), b=rnd();
    int m=i%6;
    if(m==1) b=(b&0x807fffff)|((((a>>23)&0xff)+(int)(rnd()%60)-30)&0xff)<<23;
    if(m==2) b=a^0x80000000u^(rnd()&0xff);
    if(m==3) { a=(a&0x807fffff)|((240+rnd()%16)<<23); b=(b&0x807fffff)|((120+rnd()%16)<<23); }
    if(m==4) { a=(a&0x807fffff)|((rnd()%8)<<23); b=(b&0x807fffff)|((60+rnd()%8)<<23); }
    if(m==5) b=(b&0x807fffff)|((((a>>23)&0xff)+(int)(rnd()%3)-1)&0xff)<<23;
    n++;
    if(B(openrac_ps2_add_fast_(F(a),F(b)))!=B(openrac_ps2_add(F(a),F(b)))) { if(bad++<5) printf("add %08x %08x\n",a,b); }
    if(B(openrac_ps2_sub_fast_(F(a),F(b)))!=B(openrac_ps2_sub(F(a),F(b)))) { if(bad++<5) printf("sub %08x %08x\n",a,b); }
    if(B(openrac_ps2_mul_fast_(F(a),F(b)))!=B(openrac_ps2_mul(F(a),F(b)))) { if(bad++<5) printf("mul %08x %08x\n",a,b); }
  }
  printf("%ld cases, %ld differ\n",n,bad); return bad!=0;
}
