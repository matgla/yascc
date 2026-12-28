/*
 * Copyright (c) 2026 Mateusz Stadnik
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation.
 */
/* Inline asm 't' / 'w' operands took a core register (pair) each for as long
 * as the asm ran, only to move the value to and from its VFP register: four
 * doubles and one "r" ran out of r0-r8 as soon as r7 was the frame pointer
 * ("asm constraint 2 ('w') could not be satisfied").  They need none now.
 * An output stored through a pointer in a register the asm destroys went through
 * the destroyed register. */
#include <stdio.h>
#include <string.h>

/* A VLA keeps the frame pointer, so r7 is not free either. */
__attribute__((noinline)) double swap_fp(double a, double b, int n)
{
  char vla[n];
  double ra, rb, tmp[2];
  memset(vla, n, (size_t)n);
  double live = a + 10.0;
  __asm__ volatile("vstr %2, [%4]\n\tvstr %3, [%4, #8]\n\tvldr %0, [%4, #8]\n\tvldr %1, [%4]"
                   : "=&w"(ra), "=&w"(rb)
                   : "w"(a), "w"(b), "r"(tmp)
                   : "d0", "memory");
  return ra * 2.0 + rb + live + vla[n - 1];
}

/* More doubles than there are core register pairs. */
__attribute__((noinline)) void rotate6(double *p, const double *q, double *tmp)
{
  double a = q[0], b = q[1], c = q[2];
  __asm__ volatile("vstr %0, [%6]\n\tvstr %1, [%6, #8]\n\tvstr %2, [%6, #16]\n\t"
                   "vstr %3, [%6, #24]\n\tvstr %4, [%6, #32]\n\tvstr %5, [%6, #40]\n\t"
                   "vldr %0, [%6, #40]\n\tvldr %1, [%6, #32]\n\tvldr %2, [%6, #24]"
                   : "+&w"(a), "+&w"(b), "+&w"(c)
                   : "w"(q[3]), "w"(q[4]), "w"(q[5]), "r"(tmp)
                   : "memory");
  p[0] = a;
  p[1] = b;
  p[2] = c;
}

/* Ten floats, one of them a core operand's neighbour. */
__attribute__((noinline)) int sum10(const float *f, int bias)
{
  float s = f[0];
  int r;
  __asm__ volatile("vadd.f32 %0, %0, %2\n\tvadd.f32 %0, %0, %3\n\tvadd.f32 %0, %0, %4\n\t"
                   "vadd.f32 %0, %0, %5\n\tvadd.f32 %0, %0, %6\n\tvadd.f32 %0, %0, %7\n\t"
                   "vadd.f32 %0, %0, %8\n\tvadd.f32 %0, %0, %9\n\tvadd.f32 %0, %0, %10\n\tadd %1, %11, #1"
                   : "+&t"(s), "=&r"(r)
                   : "t"(f[1]), "t"(f[2]), "t"(f[3]), "t"(f[4]), "t"(f[5]), "t"(f[6]), "t"(f[7]), "t"(f[8]), "t"(f[9]),
                     "r"(bias));
  return r + (int)s;
}

/* The core operands' registers hold the VFP operands' values and the other way
 * round; the results are the arguments of the call after the asm. */
__attribute__((noinline)) void show(int i, int j, float x, double d, float y)
{
  printf("%d %d %.2f %.2f %.2f\n", i, j, (double)x, d, (double)y);
}

__attribute__((noinline)) void mixed(int i, float x, int j, float y, double d)
{
  int oi, oj;
  float ox, oy;
  __asm__ volatile("mov %0, %5\n\tmov %1, %4\n\tvneg.f32 %2, %7\n\tvneg.f32 %3, %6"
                   : "=&r"(oi), "=&r"(oj), "=&t"(ox), "=&t"(oy)
                   : "r"(i), "r"(j), "t"(x), "t"(y));
  show(oi, oj, ox, d, oy);
}

/* Homes in the registers the asm saves, and pointers in the frame. */
__attribute__((noinline)) double saved(double a, float *pf, double *pd)
{
  double r;
  __asm__ volatile("mov r4, #0\n\tmov r5, #0\n\tmov r6, #0\n\tmov r8, #0\n\tvmov.f32 %0, #2.0\n\t"
                   "vstr %2, [%3]\n\tvldr %1, [%3]"
                   : "=&t"(*pf), "=&w"(r)
                   : "w"(a), "r"(pd)
                   : "r4", "r5", "r6", "r8", "s16", "s20", "memory");
  return r + *pf + pd[1];
}

/* The register an output is stored through is one the asm destroys. */
__attribute__((noinline)) int through_clobbered(int *pi, double *pd, float *pf, int k)
{
  __asm__ volatile("mov r4, #0\n\tmov r5, #0\n\tmov r6, #0\n\tmov r8, #0\n\tmov r10, #0\n\tmov r11, #0\n\t"
                   "mov %0, #2\n\tvmov.f32 %1, #3.0"
                   : "=&r"(*pi), "=&t"(*pf)
                   :
                   : "r4", "r5", "r6", "r8", "r10", "r11", "memory");
  return *pi + (int)*pf + (int)pd[1] + k;
}

/* A matched input, an immediate, a result stored through a computed address. */
__attribute__((noinline)) void through(double *out, float *fout, int i)
{
  __asm__ volatile("" : "=w"(out[i]) : "0"(6.5));
  __asm__ volatile("vadd.f32 %0, %1, %2" : "=t"(fout[i]) : "0"(1.5f), "t"(fout[i + 1]));
}

int main(void)
{
  double q[6] = {1, 2, 3, 4, 5, 6}, p[3], tmp[6];
  float f[10] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
  printf("%.2f\n", swap_fp(1.5, 2.25, 5));
  rotate6(p, q, tmp);
  printf("%.0f %.0f %.0f | %.0f %.0f %.0f %.0f %.0f %.0f\n", p[0], p[1], p[2], tmp[0], tmp[1], tmp[2], tmp[3], tmp[4],
         tmp[5]);
  printf("%d\n", sum10(f, 100));
  mixed(1, 2.5f, 3, 4.5f, 5.5);
  printf("%.2f\n", saved(3.25, f, q));
  int i = 7;
  printf("%d\n", through_clobbered(&i, q, f, 100));
  through(q, f, 2);
  printf("%.2f %.2f %.2f\n", q[2], (double)f[2], (double)f[3]);
  return 0;
}
