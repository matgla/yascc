/*
 * Host check of fp_conformance.c's flush-to-zero rule (is_ftz_result).
 *
 * x86's FTZ and DAZ modes flush subnormal results and operands as the RP2350
 * DCP does, so the PC gives real results to hold the rule against: it must
 * accept every deviation of add, sub, mul and the compares on the conformance
 * vectors, and nothing next to one.
 */
#define FP_CONFORMANCE_FTZ_DOUBLE
#include "fp_conformance.c"

#include <xmmintrin.h>

static uint64_t compute(const fp_vec64 *v)
{
  volatile double a = d_from_bits(v->a), b = d_from_bits(v->b);
  switch (v->op)
  {
  case FPOP_ADD: return d_to_bits(a + b);
  case FPOP_SUB: return d_to_bits(a - b);
  case FPOP_MUL: return d_to_bits(a * b);
  default:
    return (a < b ? FPC_LT : 0) | (a <= b ? FPC_LE : 0) | (a > b ? FPC_GT : 0) | (a >= b ? FPC_GE : 0) |
           (a == b ? FPC_EQ : 0) | (a != b ? FPC_NE : 0);
  }
}

int main(void)
{
  int i, seen[FP_OP_COUNT] = {0}, bad = 0;

  _mm_setcsr(_mm_getcsr() | 0x8040); /* FTZ | DAZ */
  for (i = 0; i < FP_VECTORS_D_COUNT; i++)
  {
    const fp_vec64 *v = &fp_vectors_d[i];
    uint64_t got;
    int nan;
    if (v->op != FPOP_ADD && v->op != FPOP_SUB && v->op != FPOP_MUL && v->op != FPOP_CMPALL)
      continue;
    got = compute(v);
    nan = v->op != FPOP_CMPALL && d_is_nan_bits(got);
    if ((v->flags & FPF_NAN_RESULT) ? nan : got == v->r)
      continue;
    seen[v->op]++;
    if (!is_ftz_result(v, got) || (!nan && (is_ftz_result(v, got ^ 1) || is_ftz_result(v, got ^ D_SIGN))) ||
        is_ftz_result(v, 0x3ff8000000000000ull))
    {
      bad++;
      fail_d(i, v, got);
    }
  }
  if (!seen[FPOP_ADD] || !seen[FPOP_SUB] || !seen[FPOP_MUL] || !seen[FPOP_CMPALL])
    bad++;
  printf("add %d sub %d mul %d cmp %d, bad %d\n", seen[FPOP_ADD], seen[FPOP_SUB], seen[FPOP_MUL], seen[FPOP_CMPALL], bad);
  return bad != 0;
}
