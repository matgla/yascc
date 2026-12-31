/*
 *  TCC regression - a float compare's flags die in the ALU op before their reader
 *
 *  Copyright (c) 2026 Mateusz Stadnik
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation.
 */
/* `v < 0 ? -t : t` if-converts to FCMP; SUB; SELECT.  Codegen tracked the
 * flags as live after CMP and TEST_ZERO but not after FCMP, so the SUB between
 * was free to set them (x86_64: `ucomiss; sub; cmovb`) and the SELECT read the
 * SUB's.  The integer compares are the case that always worked. */
#include <stdio.h>

__attribute__((noinline)) int f_neg(float v, int t) { return v < 0 ? -t : t; }
__attribute__((noinline)) int f_add(float v, int t, int u) { return v < 0 ? t + u : t; }
__attribute__((noinline)) int d_neg(double v, int t) { return v > 1.0 ? -t : t; }
__attribute__((noinline)) int f_eq(float v, float w, int t) { return v == w ? t - 5 : t; }
__attribute__((noinline)) int i_neg(int v, int t) { return v < 0 ? -t : t; }

int main(void)
{
  static const float fv[] = {-1.5f, 0.0f, 2.5f};
  static const int tv[] = {-7, 0, 5, 7};
  for (unsigned i = 0; i < sizeof(fv) / sizeof(fv[0]); i++)
    for (unsigned k = 0; k < sizeof(tv) / sizeof(tv[0]); k++)
      printf("%d %d: %d %d %d %d %d\n", (int)i, tv[k], f_neg(fv[i], tv[k]), f_add(fv[i], tv[k], 3),
             d_neg(fv[i], tv[k]), f_eq(fv[i], 2.5f, tv[k]), i_neg((int)i - 1, tv[k]));
  return 0;
}
