/*
 *  test_opt_div_const.c - the multipliers of opt/late/scalar/div_const.c
 *
 *  A multiplier that is off by one shows first at the multiples of d next to
 *  the ends of the range, so those and their neighbours are compared with a
 *  real division.  The code made from them: tests/ir_tests/o2_div_const.c.
 */

#include "ir_build.h"
#include "opt/late/div_const.h"

#include "ut.h"

static uint32_t by_magic_u(uint32_t x, DivMagic m)
{
  x >>= m.pre;
  uint32_t h = (uint32_t)((uint64_t)x * m.mul >> 32);
  if (m.add)
    h = ((x - h) >> 1) + h;
  return h >> m.shift;
}

static int32_t by_magic_s(int32_t x, DivMagic m)
{
  int32_t h = (int32_t)((int64_t)x * (int32_t)m.mul >> 32);
  if (m.add)
    h = (int32_t)((uint32_t)h + (uint32_t)x);
  return (h >> m.shift) + (x < 0);
}

static int wrong_for(uint32_t d)
{
  const DivMagic u = tcc_ir_div_magic_u(d);
  const uint32_t top = UINT32_MAX / d * d, xs[] = {0, d - 1, d, d + 1, top - 1, top, top + 1, UINT32_MAX, 0x7fffffffu, 0x80000000u};
  int wrong = 0;
  for (int i = 0; i < 10; i++)
    wrong += by_magic_u(xs[i], u) != xs[i] / d;
  if (d >> 31)
    return wrong;
  const DivMagic s = tcc_ir_div_magic_s(d);
  const int32_t n = (int32_t)d, t = INT32_MAX / n * n, ys[] = {0, 1, n - 1, n, t - 1, t, INT32_MAX};
  for (int i = 0; i < 7; i++)
    wrong += (by_magic_s(ys[i], s) != ys[i] / n) + (by_magic_s(-ys[i], s) != -ys[i] / n);
  return wrong + (by_magic_s(INT32_MIN, s) != INT32_MIN / n);
}

UT_TEST(test_div_const_multipliers)
{
  int wrong = 0;
  for (uint32_t k = 3; k < 20000; k++)
  {
    if (k & (k - 1))
      wrong += wrong_for(k) + wrong_for(0u - k);
    wrong += wrong_for(0x7fffffffu - k);
  }
  UT_ASSERT_EQ(wrong, 0);
  return 0;
}

UT_TEST(test_div_const_shapes)
{
  DivMagic m = tcc_ir_div_magic_u(10);
  UT_ASSERT(m.mul == 0xcccccccdu && m.shift == 3 && !m.pre && !m.add);
  m = tcc_ir_div_magic_u(7); /* 33 bits */
  UT_ASSERT(m.mul == 0x24924925u && m.shift == 2 && !m.pre && m.add);
  m = tcc_ir_div_magic_u(14); /* 33 bits but for the shift in front */
  UT_ASSERT(m.pre == 1 && !m.add);
  m = tcc_ir_div_magic_s(7);
  UT_ASSERT(m.mul == 0x92492493u && m.shift == 2 && m.add);
  return 0;
}
