/* ssa:iv_strength_reduction read a loaded base before its address existed.
 *
 * In `s.ctx->ssa->phis[b]` the base of the walk is a load through a pointer the
 * loop body itself loads.  The loop writes no memory, so the base was taken for
 * invariant and its load went to the preheader -- where the pointer it goes
 * through has no value yet.  The compiler built with itself died this way in
 * ssa_opt_vrp at any level above -O0.
 *
 * in_arm, in_arm_param: the same base, read only under a condition.  While the
 * condition is false the pointer is not valid, so its load must not move in
 * front of the loop. */
#include <stdio.h>

typedef struct Phi { int n; struct Phi *next; } Phi;
typedef struct { int pad; Phi **phis; } Ssa;
typedef struct { int pad; int nb; } Cfg;
typedef struct { Ssa *ssa; Cfg *cfg; } Ctx;
typedef struct { Ctx *ctx; } State;
typedef struct { int pad; int *v; } Arr;

__attribute__((noinline)) static void touch(State *s) { __asm__ volatile("" : : "r"(s) : "memory"); }

__attribute__((noinline)) static int count(Ctx *c)
{
  State s;
  s.ctx = c;
  touch(&s);
  Cfg *cfg = s.ctx->cfg;
  int total = 0;
  for (int b = 0; b < cfg->nb; b++)
    for (Phi *p = s.ctx->ssa->phis[b]; p; p = p->next)
      total += p->n;
  return total;
}

__attribute__((noinline)) static int in_arm(Arr **pa, int n, int on)
{
  int total = 0;
  for (int i = 0; i < n; i++)
    if (on)
      total += (*pa)->v[i];
  return total;
}

__attribute__((noinline)) static int in_arm_param(Arr *a, int n, int on)
{
  int total = 0;
  for (int i = 0; i < n; i++)
    if (on)
      total += a->v[i];
  return total;
}

/* Top tested, with the pointer invalid when there is nothing to do. */
__attribute__((noinline)) static int zero_trip(Arr *a, int n)
{
  int total = 0;
  for (int i = 0; i < n; i++)
    total += a->v[i];
  return total;
}

/* Left before the load. */
__attribute__((noinline)) static int early_exit(Arr *a, int n, int stop)
{
  int total = 0;
  for (int i = 0; i < n; i++) {
    if (i == stop)
      break;
    total += a->v[i];
  }
  return total;
}

int main(void)
{
  Phi a = {1, 0}, b = {20, &a}, d = {300, 0};
  Phi *phis[4] = {&b, 0, &d, &a};
  Ssa ssa = {0, phis};
  Cfg cfg = {0, 4};
  Ctx ctx = {&ssa, &cfg};
  printf("count=%d\n", count(&ctx));

  int v[3] = {5, 60, 700};
  Arr arr = {0, v};
  Arr *good = &arr, *bad = (Arr *)0xf0000000u;
  printf("on=%d\n", in_arm(&good, 3, 1));
  printf("off=%d\n", in_arm(&bad, 3, 0));
  printf("param on=%d off=%d\n", in_arm_param(good, 3, 1), in_arm_param(bad, 3, 0));
  printf("zero_trip %d %d\n", zero_trip(good, 3), zero_trip(bad, 0));
  printf("early_exit %d %d\n", early_exit(good, 3, 2), early_exit(bad, 3, 0));
  return 0;
}
