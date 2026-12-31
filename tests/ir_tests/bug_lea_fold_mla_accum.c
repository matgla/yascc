/*
 *  TCC - Tiny C Compiler
 *
 *  Copyright (c) 2026 Mateusz Stadnik
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */

/* A local's address used by 8-byte loads and stores and as the base of
 * `p + i * j`: tcc_ir_opt_lea_fold and tcc_ir_opt_lea_rmw_fold
 * (opt/late/fusion/lea_fold.c, for one access, and lea_rmw_fold.c) turned
 * the accesses into direct ones and removed the address, not looking at the
 * accumulator of the MLA the addition had become.  The MLA then added a
 * register nothing had set, and the store went through that pointer.  Every
 * operand that names the address has to be seen before it goes. */
#include <stdio.h>

__attribute__((noinline)) static long long base_is_accum(int i, int j, int k)
{
  union { long long a[8]; char c[64]; } u;
  long long *p = &u.a[0];
  *p = k;
  *p += 3;
  char *q = (char *)p + i * j;
  long long r = *p;
  *(long long *)q = 9;
  return r + u.a[0] + *(long long *)q;
}

/* the address after a member offset, and the product read back */
__attribute__((noinline)) static long long member_is_accum(int i, int j, long long k)
{
  struct { long long pad, a[8]; } s;
  long long *p = &s.a[0];
  *p = k;
  *p -= 5;
  long long *q = (long long *)((char *)p + i * j);
  *q += 100;
  return s.a[0];
}

/* what the fold is for: only 8-byte accesses name the address */
__attribute__((noinline)) static long long only_accesses(int i, int j, long long k)
{
  struct { long long pad, a; } s;
  long long *p = &s.a;
  *p = k;
  *p += i * j;
  return *p;
}

int main(void)
{
  printf("%lld %lld\n", base_is_accum(0, 5, 4), base_is_accum(2, 4, 4));
  printf("%lld\n", member_is_accum(0, 3, 40));
  printf("%lld\n", only_accesses(6, 7, 100));
  return 0;
}
