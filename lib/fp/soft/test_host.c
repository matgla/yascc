/*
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

/*
 * Host-side test for soft-float division
 * Compile with: gcc -O2 -DHOST_TEST -I../../../include test_host.c -o test_host -lm && ./test_host
 */

#include "test_sources.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>

/* ===== TEST FRAMEWORK ===== */

typedef union
{
  double d;
  uint64_t u;
} dbl_u;
typedef union
{
  float f;
  uint32_t u;
} flt_u;

static int test_count = 0;
static int fail_count = 0;

#define TEST_DDIV(a_val, b_val)                                                                                        \
  do                                                                                                                   \
  {                                                                                                                    \
    dbl_u a, b, got, exp;                                                                                              \
    a.d = a_val;                                                                                                       \
    b.d = b_val;                                                                                                       \
    got.d = __aeabi_ddiv(a.d, b.d);                                                                                    \
    exp.d = a.d / b.d;                                                                                                 \
    test_count++;                                                                                                      \
    if (got.u != exp.u)                                                                                                \
    {                                                                                                                  \
      printf("FAIL ddiv(%g, %g): got=0x%016llX exp=0x%016llX\n", a.d, b.d, (unsigned long long)got.u,                  \
             (unsigned long long)exp.u);                                                                               \
      fail_count++;                                                                                                    \
    }                                                                                                                  \
  } while (0)

#define TEST_FDIV(a_val, b_val)                                                                                        \
  do                                                                                                                   \
  {                                                                                                                    \
    flt_u a, b, got, exp;                                                                                              \
    a.f = a_val;                                                                                                       \
    b.f = b_val;                                                                                                       \
    got.f = __aeabi_fdiv(a.f, b.f);                                                                               \
    exp.f = a.f / b.f;                                                                                                 \
    test_count++;                                                                                                      \
    if (got.u != exp.u)                                                                                                \
    {                                                                                                                  \
      printf("FAIL fdiv(%g, %g): got=0x%08X (%.7g) exp=0x%08X (%.7g)\n", a.f, b.f, got.u, got.f, exp.u, exp.f);        \
      fail_count++;                                                                                                    \
    }                                                                                                                  \
  } while (0)

int main(void)
{
  printf("=== Testing soft-float division on host ===\n\n");

  /* ===== DOUBLE PRECISION TESTS ===== */
  printf("--- Double precision (ddiv) ---\n");

  /* Basic divisions */
  TEST_DDIV(1.5, 2.0);    /* 0.75 */
  TEST_DDIV(6.0, 3.0);    /* 2.0 */
  TEST_DDIV(6.0, 2.0);    /* 3.0 */
  TEST_DDIV(9.0, 3.0);    /* 3.0 - was failing */
  TEST_DDIV(10.0, 3.0);   /* 3.333... - was failing */
  TEST_DDIV(1.0, 3.0);    /* 0.333... - was failing */
  TEST_DDIV(2.0, 3.0);    /* 0.666... - was failing */
  TEST_DDIV(4.0, 2.0);    /* 2.0 */
  TEST_DDIV(5.0, 2.0);    /* 2.5 */
  TEST_DDIV(7.0, 2.0);    /* 3.5 */
  TEST_DDIV(1.0, 7.0);    /* 0.142857... */
  TEST_DDIV(22.0, 7.0);   /* ~3.14... */
  TEST_DDIV(1.0, 10.0);   /* 0.1 */
  TEST_DDIV(100.0, 3.0);  /* 33.333... */
  TEST_DDIV(1e10, 3.0);   /* large / 3 */
  TEST_DDIV(1e-10, 3.0);  /* small / 3 */
  TEST_DDIV(1.0, 1e10);   /* 1 / large */
  TEST_DDIV(-10.0, 3.0);  /* negative dividend */
  TEST_DDIV(10.0, -3.0);  /* negative divisor */
  TEST_DDIV(-10.0, -3.0); /* both negative */

  /* Edge cases */
  TEST_DDIV(1.0, 1.0);   /* 1.0 */
  TEST_DDIV(2.0, 1.0);   /* 2.0 */
  TEST_DDIV(0.5, 1.0);   /* 0.5 */
  TEST_DDIV(1.0, 0.5);   /* 2.0 */
  TEST_DDIV(1e308, 2.0); /* large number */

  /* Powers of 2 */
  TEST_DDIV(8.0, 2.0);
  TEST_DDIV(16.0, 4.0);
  TEST_DDIV(32.0, 8.0);
  TEST_DDIV(1.0, 2.0);
  TEST_DDIV(1.0, 4.0);
  TEST_DDIV(1.0, 8.0);

  /* More division by 3 tests */
  TEST_DDIV(3.0, 3.0);
  TEST_DDIV(12.0, 3.0);
  TEST_DDIV(15.0, 3.0);
  TEST_DDIV(99.0, 3.0);
  TEST_DDIV(1000.0, 3.0);

  printf("\n--- Single precision (fdiv) ---\n");

  /* ===== SINGLE PRECISION TESTS ===== */
  /* This is the key failing test case from the benchmark */
  TEST_FDIV(10.0f, 3.0f);   /* 3.333... - THE BUG CASE */
  TEST_FDIV(1.0f, 3.0f);    /* 0.333... */
  TEST_FDIV(2.0f, 3.0f);    /* 0.666... */
  TEST_FDIV(1.5f, 2.0f);    /* 0.75 */
  TEST_FDIV(6.0f, 3.0f);    /* 2.0 */
  TEST_FDIV(6.0f, 2.0f);    /* 3.0 */
  TEST_FDIV(9.0f, 3.0f);    /* 3.0 */
  TEST_FDIV(4.0f, 2.0f);    /* 2.0 */
  TEST_FDIV(5.0f, 2.0f);    /* 2.5 */
  TEST_FDIV(7.0f, 2.0f);    /* 3.5 */
  TEST_FDIV(1.0f, 7.0f);    /* 0.142857... */
  TEST_FDIV(22.0f, 7.0f);   /* ~3.14... */
  TEST_FDIV(1.0f, 10.0f);   /* 0.1 */
  TEST_FDIV(100.0f, 3.0f);  /* 33.333... */
  TEST_FDIV(-10.0f, 3.0f);  /* negative dividend */
  TEST_FDIV(10.0f, -3.0f);  /* negative divisor */
  TEST_FDIV(-10.0f, -3.0f); /* both negative */

  /* Edge cases */
  TEST_FDIV(1.0f, 1.0f); /* 1.0 */
  TEST_FDIV(2.0f, 1.0f); /* 2.0 */
  TEST_FDIV(0.5f, 1.0f); /* 0.5 */
  TEST_FDIV(1.0f, 0.5f); /* 2.0 */

  /* Powers of 2 */
  TEST_FDIV(8.0f, 2.0f);
  TEST_FDIV(16.0f, 4.0f);
  TEST_FDIV(32.0f, 8.0f);
  TEST_FDIV(1.0f, 2.0f);
  TEST_FDIV(1.0f, 4.0f);
  TEST_FDIV(1.0f, 8.0f);

  printf("\n=== Results: %d/%d tests passed ===\n", test_count - fail_count, test_count);

  if (fail_count == 0)
  {
    printf("ALL TESTS PASSED!\n");
    return 0;
  }
  else
  {
    printf("FAILURES: %d\n", fail_count);
    return 1;
  }
}
