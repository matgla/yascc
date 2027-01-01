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
 * Comprehensive host-side tests for all soft-float aeabi functions
 * Compile with: gcc -O2 -DHOST_TEST -I../../../include test_aeabi_all.c -o test_aeabi_all -lm && ./test_aeabi_all
 *
 * THIS FILE MUST NOT BE INCLUDED IN REGULAR BUILDS - IT IS A STANDALONE TEST ONLY
 */

#ifndef HOST_TEST
#error "test_aeabi_all.c must be compiled with -DHOST_TEST flag only (standalone test file)"
#endif

#include "test_sources.h"

#include <float.h>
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

#define TEST_D_OP(name, op, a_val, b_val)                                                                              \
  do                                                                                                                   \
  {                                                                                                                    \
    dbl_u a, b, got, exp;                                                                                              \
    a.d = a_val;                                                                                                       \
    b.d = b_val;                                                                                                       \
    got.d = __aeabi_##name(a.d, b.d);                                                                                  \
    exp.d = a.d op b.d;                                                                                                \
    test_count++;                                                                                                      \
    if (got.u != exp.u && !(isnan(got.d) && isnan(exp.d)))                                                             \
    {                                                                                                                  \
      printf("FAIL d" #name "(%g, %g): got=0x%016llX (%g) exp=0x%016llX (%g)\n", a.d, b.d, (unsigned long long)got.u,  \
             got.d, (unsigned long long)exp.u, exp.d);                                                                 \
      fail_count++;                                                                                                    \
    }                                                                                                                  \
  } while (0)

#define TEST_F_OP(name, op, a_val, b_val)                                                                              \
  do                                                                                                                   \
  {                                                                                                                    \
    flt_u a, b, got, exp;                                                                                              \
    a.f = a_val;                                                                                                       \
    b.f = b_val;                                                                                                       \
    got.f = __aeabi_##name(a.f, b.f);                                                                                  \
    exp.f = a.f op b.f;                                                                                                \
    test_count++;                                                                                                      \
    if (got.u != exp.u && !(isnan(got.f) && isnan(exp.f)))                                                             \
    {                                                                                                                  \
      printf("FAIL f" #name "(%g, %g): got=0x%08X (%g) exp=0x%08X (%g)\n", (double)a.f, (double)b.f, got.u,            \
             (double)got.f, exp.u, (double)exp.f);                                                                     \
      fail_count++;                                                                                                    \
    }                                                                                                                  \
  } while (0)

#define TEST_D_CMP(name, op, a_val, b_val)                                                                             \
  do                                                                                                                   \
  {                                                                                                                    \
    double a = a_val, b = b_val;                                                                                       \
    int got = __aeabi_##name(a, b);                                                                                    \
    int exp = (a op b) ? 1 : 0;                                                                                        \
    test_count++;                                                                                                      \
    if (got != exp)                                                                                                    \
    {                                                                                                                  \
      printf("FAIL d" #name "(%g, %g): got=%d exp=%d\n", a, b, got, exp);                                              \
      fail_count++;                                                                                                    \
    }                                                                                                                  \
  } while (0)

#define TEST_F_CMP(name, op, a_val, b_val)                                                                             \
  do                                                                                                                   \
  {                                                                                                                    \
    float a = a_val, b = b_val;                                                                                        \
    int got = __aeabi_##name(a, b);                                                                                    \
    int exp = (a op b) ? 1 : 0;                                                                                        \
    test_count++;                                                                                                      \
    if (got != exp)                                                                                                    \
    {                                                                                                                  \
      printf("FAIL f" #name "(%g, %g): got=%d exp=%d\n", (double)a, (double)b, got, exp);                              \
      fail_count++;                                                                                                    \
    }                                                                                                                  \
  } while (0)

#define TEST_D2I(a_val)                                                                                                \
  do                                                                                                                   \
  {                                                                                                                    \
    double a = a_val;                                                                                                  \
    int got = __aeabi_d2iz(a);                                                                                         \
    int exp = (int)a;                                                                                                  \
    test_count++;                                                                                                      \
    if (got != exp)                                                                                                    \
    {                                                                                                                  \
      printf("FAIL d2iz(%g): got=%d exp=%d\n", a, got, exp);                                                           \
      fail_count++;                                                                                                    \
    }                                                                                                                  \
  } while (0)

#define TEST_D2UI(a_val)                                                                                               \
  do                                                                                                                   \
  {                                                                                                                    \
    double a = a_val;                                                                                                  \
    unsigned int got = __aeabi_d2uiz(a);                                                                               \
    unsigned int exp = (unsigned int)a;                                                                                \
    test_count++;                                                                                                      \
    if (got != exp)                                                                                                    \
    {                                                                                                                  \
      printf("FAIL d2uiz(%g): got=%u exp=%u\n", a, got, exp);                                                          \
      fail_count++;                                                                                                    \
    }                                                                                                                  \
  } while (0)

#define TEST_I2D(a_val)                                                                                                \
  do                                                                                                                   \
  {                                                                                                                    \
    int a = a_val;                                                                                                     \
    dbl_u got, exp;                                                                                                    \
    got.d = __aeabi_i2d(a);                                                                                            \
    exp.d = (double)a;                                                                                                 \
    test_count++;                                                                                                      \
    if (got.u != exp.u)                                                                                                \
    {                                                                                                                  \
      printf("FAIL i2d(%d): got=0x%016llX (%g) exp=0x%016llX (%g)\n", a, (unsigned long long)got.u, got.d,             \
             (unsigned long long)exp.u, exp.d);                                                                        \
      fail_count++;                                                                                                    \
    }                                                                                                                  \
  } while (0)

#define TEST_UI2D(a_val)                                                                                               \
  do                                                                                                                   \
  {                                                                                                                    \
    unsigned int a = a_val;                                                                                            \
    dbl_u got, exp;                                                                                                    \
    got.d = __aeabi_ui2d(a);                                                                                           \
    exp.d = (double)a;                                                                                                 \
    test_count++;                                                                                                      \
    if (got.u != exp.u)                                                                                                \
    {                                                                                                                  \
      printf("FAIL ui2d(%u): got=0x%016llX (%g) exp=0x%016llX (%g)\n", a, (unsigned long long)got.u, got.d,            \
             (unsigned long long)exp.u, exp.d);                                                                        \
      fail_count++;                                                                                                    \
    }                                                                                                                  \
  } while (0)

#define TEST_F2I(a_val)                                                                                                \
  do                                                                                                                   \
  {                                                                                                                    \
    float a = a_val;                                                                                                   \
    int got = __aeabi_f2iz(a);                                                                                         \
    int exp = (int)a;                                                                                                  \
    test_count++;                                                                                                      \
    if (got != exp)                                                                                                    \
    {                                                                                                                  \
      printf("FAIL f2iz(%g): got=%d exp=%d\n", (double)a, got, exp);                                                   \
      fail_count++;                                                                                                    \
    }                                                                                                                  \
  } while (0)

#define TEST_F2UI(a_val)                                                                                               \
  do                                                                                                                   \
  {                                                                                                                    \
    float a = a_val;                                                                                                   \
    unsigned int got = __aeabi_f2uiz(a);                                                                               \
    unsigned int exp = (unsigned int)a;                                                                                \
    test_count++;                                                                                                      \
    if (got != exp)                                                                                                    \
    {                                                                                                                  \
      printf("FAIL f2uiz(%g): got=%u exp=%u\n", (double)a, got, exp);                                                  \
      fail_count++;                                                                                                    \
    }                                                                                                                  \
  } while (0)

#define TEST_I2F(a_val)                                                                                                \
  do                                                                                                                   \
  {                                                                                                                    \
    int a = a_val;                                                                                                     \
    flt_u got, exp;                                                                                                    \
    got.f = __aeabi_i2f(a);                                                                                            \
    exp.f = (float)a;                                                                                                  \
    test_count++;                                                                                                      \
    if (got.u != exp.u)                                                                                                \
    {                                                                                                                  \
      printf("FAIL i2f(%d): got=0x%08X (%g) exp=0x%08X (%g)\n", a, got.u, (double)got.f, exp.u, (double)exp.f);        \
      fail_count++;                                                                                                    \
    }                                                                                                                  \
  } while (0)

#define TEST_UI2F(a_val)                                                                                               \
  do                                                                                                                   \
  {                                                                                                                    \
    unsigned int a = a_val;                                                                                            \
    flt_u got, exp;                                                                                                    \
    got.f = __aeabi_ui2f(a);                                                                                           \
    exp.f = (float)a;                                                                                                  \
    test_count++;                                                                                                      \
    if (got.u != exp.u)                                                                                                \
    {                                                                                                                  \
      printf("FAIL ui2f(%u): got=0x%08X (%g) exp=0x%08X (%g)\n", a, got.u, (double)got.f, exp.u, (double)exp.f);       \
      fail_count++;                                                                                                    \
    }                                                                                                                  \
  } while (0)

#define TEST_F2D(a_val)                                                                                                \
  do                                                                                                                   \
  {                                                                                                                    \
    float a = a_val;                                                                                                   \
    dbl_u got, exp;                                                                                                    \
    got.d = __aeabi_f2d_bits(((flt_u){.f = a}).u);                                                                                            \
    exp.d = (double)a;                                                                                                 \
    test_count++;                                                                                                      \
    if (got.u != exp.u)                                                                                                \
    {                                                                                                                  \
      printf("FAIL f2d(%g): got=0x%016llX (%g) exp=0x%016llX (%g)\n", (double)a, (unsigned long long)got.u, got.d,     \
             (unsigned long long)exp.u, exp.d);                                                                        \
      fail_count++;                                                                                                    \
    }                                                                                                                  \
  } while (0)

#define TEST_D2F(a_val)                                                                                                \
  do                                                                                                                   \
  {                                                                                                                    \
    double a = a_val;                                                                                                  \
    flt_u got, exp;                                                                                                    \
    got.f = __aeabi_d2f(a);                                                                                            \
    exp.f = (float)a;                                                                                                  \
    test_count++;                                                                                                      \
    if (got.u != exp.u)                                                                                                \
    {                                                                                                                  \
      printf("FAIL d2f(%g): got=0x%08X (%g) exp=0x%08X (%g)\n", a, got.u, (double)got.f, exp.u, (double)exp.f);        \
      fail_count++;                                                                                                    \
    }                                                                                                                  \
  } while (0)

static void test_double_arithmetic(void)
{
  printf("--- Double Arithmetic ---\n");

  /* Addition */
  TEST_D_OP(dadd, +, 1.5, 2.0);
  TEST_D_OP(dadd, +, -1.5, 2.0);
  TEST_D_OP(dadd, +, 1.5, -2.0);
  TEST_D_OP(dadd, +, -1.5, -2.0);
  TEST_D_OP(dadd, +, 1e10, 1e-10);
  TEST_D_OP(dadd, +, 0.0, 5.0);
  TEST_D_OP(dadd, +, 5.0, 0.0);
  TEST_D_OP(dadd, +, 1.0, 1.0);
  TEST_D_OP(dadd, +, 1e308, 1e308);

  /* Subtraction */
  TEST_D_OP(dsub, -, 5.0, 3.0);
  TEST_D_OP(dsub, -, 3.0, 5.0);
  TEST_D_OP(dsub, -, -5.0, 3.0);
  TEST_D_OP(dsub, -, 5.0, -3.0);
  TEST_D_OP(dsub, -, 1.0, 1.0);
  TEST_D_OP(dsub, -, 1e10, 1e10);

  /* Multiplication */
  TEST_D_OP(dmul, *, 1.5, 2.0);
  TEST_D_OP(dmul, *, 2.0, 3.0);
  TEST_D_OP(dmul, *, 3.0, 3.0);
  TEST_D_OP(dmul, *, 1.5, 1.5);
  TEST_D_OP(dmul, *, -2.0, 3.0);
  TEST_D_OP(dmul, *, -2.0, -3.0);
  TEST_D_OP(dmul, *, 1.0, 0.0);
  TEST_D_OP(dmul, *, 1e100, 1e100);
  TEST_D_OP(dmul, *, 1e-100, 1e-100);
  TEST_D_OP(dmul, *, 1.125, 1.125);
  TEST_D_OP(dmul, *, 10.0, 10.0);

  /* Division */
  TEST_D_OP(ddiv, /, 6.0, 2.0);
  TEST_D_OP(ddiv, /, 6.0, 3.0);
  TEST_D_OP(ddiv, /, 9.0, 3.0);
  TEST_D_OP(ddiv, /, 10.0, 3.0);
  TEST_D_OP(ddiv, /, 1.0, 3.0);
  TEST_D_OP(ddiv, /, -10.0, 3.0);
  TEST_D_OP(ddiv, /, 10.0, -3.0);
  TEST_D_OP(ddiv, /, -10.0, -3.0);
  TEST_D_OP(ddiv, /, 1.0, 7.0);
  TEST_D_OP(ddiv, /, 22.0, 7.0);
  TEST_D_OP(ddiv, /, 1e308, 2.0);
}

static void test_double_comparisons(void)
{
  printf("--- Double Comparisons ---\n");

  TEST_D_CMP(dcmpeq, ==, 1.0, 1.0);
  TEST_D_CMP(dcmpeq, ==, 1.0, 2.0);
  TEST_D_CMP(dcmpeq, ==, 0.0, -0.0);

  TEST_D_CMP(dcmplt, <, 1.0, 2.0);
  TEST_D_CMP(dcmplt, <, 2.0, 1.0);
  TEST_D_CMP(dcmplt, <, -1.0, 1.0);
  TEST_D_CMP(dcmplt, <, 1.0, 1.0);

  TEST_D_CMP(dcmple, <=, 1.0, 2.0);
  TEST_D_CMP(dcmple, <=, 1.0, 1.0);
  TEST_D_CMP(dcmple, <=, 2.0, 1.0);

  TEST_D_CMP(dcmpgt, >, 2.0, 1.0);
  TEST_D_CMP(dcmpgt, >, 1.0, 2.0);
  TEST_D_CMP(dcmpgt, >, 1.0, 1.0);

  TEST_D_CMP(dcmpge, >=, 2.0, 1.0);
  TEST_D_CMP(dcmpge, >=, 1.0, 1.0);
  TEST_D_CMP(dcmpge, >=, 1.0, 2.0);
}

static void test_double_conversions(void)
{
  printf("--- Double Conversions ---\n");

  TEST_I2D(0);
  TEST_I2D(1);
  TEST_I2D(-1);
  TEST_I2D(100);
  TEST_I2D(-100);
  TEST_I2D(2147483647);
  TEST_I2D(-2147483647);

  TEST_UI2D(0);
  TEST_UI2D(1);
  TEST_UI2D(100);
  TEST_UI2D(4294967295U);

  TEST_D2I(0.0);
  TEST_D2I(1.0);
  TEST_D2I(-1.0);
  TEST_D2I(1.5);
  TEST_D2I(-1.5);
  TEST_D2I(100.9);
  TEST_D2I(-100.9);
  TEST_D2I(2147483647.0);

  TEST_D2UI(0.0);
  TEST_D2UI(1.0);
  TEST_D2UI(100.5);
  TEST_D2UI(4294967295.0);
}

static void test_float_arithmetic(void)
{
  printf("--- Float Arithmetic ---\n");

  /* Addition */
  TEST_F_OP(fadd, +, 1.5f, 2.0f);
  TEST_F_OP(fadd, +, -1.5f, 2.0f);
  TEST_F_OP(fadd, +, 1.5f, -2.0f);
  TEST_F_OP(fadd, +, 0.0f, 5.0f);
  TEST_F_OP(fadd, +, 1e10f, 1e-10f);

  /* Subtraction */
  TEST_F_OP(fsub, -, 5.0f, 3.0f);
  TEST_F_OP(fsub, -, 3.0f, 5.0f);
  TEST_F_OP(fsub, -, 1.0f, 1.0f);

  /* Multiplication */
  TEST_F_OP(fmul, *, 1.5f, 2.0f);
  TEST_F_OP(fmul, *, 2.0f, 3.0f);
  TEST_F_OP(fmul, *, 3.0f, 3.0f);
  TEST_F_OP(fmul, *, -2.0f, 3.0f);
  TEST_F_OP(fmul, *, 1.0f, 0.0f);
  TEST_F_OP(fmul, *, 1e20f, 1e10f);

  /* Division */
  TEST_F_OP(fdiv, /, 6.0f, 2.0f);
  TEST_F_OP(fdiv, /, 6.0f, 3.0f);
  TEST_F_OP(fdiv, /, 10.0f, 3.0f);
  TEST_F_OP(fdiv, /, 1.0f, 3.0f);
  TEST_F_OP(fdiv, /, -10.0f, 3.0f);
}

/* Signed zeros, subnormals and the range's ends against each other. */
static void test_float_edges(void)
{
  static const uint32_t v[] = {0,           0x80000000u, 1,           0x80000001u, 0x00400000u, 0x007FFFFFu,
                               0x00800000u, 0x3F000000u, 0x3F800000u, 0x40490FDBu, 0x7F7FFFFFu, 0xFF7FFFFFu};
  const int n = sizeof(v) / sizeof(*v);
  for (int i = 0; i < n; i++)
    for (int j = 0; j < n; j++)
    {
      const float x = ((flt_u){.u = v[i]}).f, y = ((flt_u){.u = v[j]}).f;
      TEST_F_OP(fadd, +, x, y);
      TEST_F_OP(fsub, -, x, y);
      TEST_F_OP(fmul, *, x, y);
      TEST_F_OP(fdiv, /, x, y);
    }
}

static void test_float_comparisons(void)
{
  printf("--- Float Comparisons ---\n");

  TEST_F_CMP(fcmpeq, ==, 1.0f, 1.0f);
  TEST_F_CMP(fcmpeq, ==, 1.0f, 2.0f);
  TEST_F_CMP(fcmpeq, ==, 0.0f, -0.0f);

  TEST_F_CMP(fcmplt, <, 1.0f, 2.0f);
  TEST_F_CMP(fcmplt, <, 2.0f, 1.0f);
  TEST_F_CMP(fcmplt, <, -1.0f, 1.0f);

  TEST_F_CMP(fcmple, <=, 1.0f, 2.0f);
  TEST_F_CMP(fcmple, <=, 1.0f, 1.0f);
  TEST_F_CMP(fcmple, <=, 2.0f, 1.0f);

  TEST_F_CMP(fcmpgt, >, 2.0f, 1.0f);
  TEST_F_CMP(fcmpgt, >, 1.0f, 2.0f);

  TEST_F_CMP(fcmpge, >=, 2.0f, 1.0f);
  TEST_F_CMP(fcmpge, >=, 1.0f, 1.0f);
}

static void test_float_conversions(void)
{
  printf("--- Float Conversions ---\n");

  TEST_I2F(0);
  TEST_I2F(1);
  TEST_I2F(-1);
  TEST_I2F(100);
  TEST_I2F(-100);
  TEST_I2F(16777215); /* Max exact int in float */

  TEST_UI2F(0);
  TEST_UI2F(1);
  TEST_UI2F(100);
  TEST_UI2F(16777215);

  TEST_F2I(0.0f);
  TEST_F2I(1.0f);
  TEST_F2I(-1.0f);
  TEST_F2I(1.5f);
  TEST_F2I(-1.5f);
  TEST_F2I(100.9f);

  TEST_F2UI(0.0f);
  TEST_F2UI(1.0f);
  TEST_F2UI(100.5f);
}

static void test_float_double_conversions(void)
{
  printf("--- Float <-> Double Conversions ---\n");

  TEST_F2D(0.0f);
  TEST_F2D(1.0f);
  TEST_F2D(-1.0f);
  TEST_F2D(1.5f);
  TEST_F2D(1e30f);
  TEST_F2D(1e-30f);

  TEST_D2F(0.0);
  TEST_D2F(1.0);
  TEST_D2F(-1.0);
  TEST_D2F(1.5);
  TEST_D2F(1e30);
  TEST_D2F(1e-30);
}

int main(void)
{
  printf("=== Comprehensive AEABI Soft-Float Host Tests ===\n\n");

  test_double_arithmetic();
  test_double_comparisons();
  test_double_conversions();
  test_float_arithmetic();
  test_float_edges();
  test_float_comparisons();
  test_float_conversions();
  test_float_double_conversions();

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
