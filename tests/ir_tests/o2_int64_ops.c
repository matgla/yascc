/* Guards o2-cmp64-scratch, o2-neg64 and o2-mul64-moves (docs/tasks).  -DMUTANT=k: see test_o2_mutants.py. */
#include <stdio.h>
#ifndef MUTANT
#define MUTANT 0
#endif
#define M(k) (MUTANT == (k))
#define NI __attribute__((noinline))
typedef long long ll;
typedef unsigned long long ull;

/* --- cmp64 --- 1: the low words' borrow is ignored; 2: low words compared signed; 3: the scratch is an operand that is still read */
NI int lt(ll a, ll b)
{
  if (M(1)) return (int)(a >> 32) < (int)(b >> 32);
  if (M(2) && (a >> 32) == (b >> 32)) return (int)a < (int)b;
  return a < b;
}
NI int le(ll a, ll b) { return a <= b; }
NI int ltu(ull a, ull b) { return M(2) ? (ll)a < (ll)b : a < b; }
NI int geu(ull a, ull b) { return a >= b; }
NI int lt0(ll a) { return a < 0; }
NI int lt_const(ll a) { return a < 0x123456789LL; }
NI ll pick_min(ll a, ll b)
{
  ll keep = M(3) ? (a & 0xffffffff00000000LL) | (unsigned)(a < b) : a;
  return a < b ? keep : b;
}
NI ll all_live(ll a, ll b) /* all four argument registers are read after the compare */
{
  int c = a < b;
  ll a2 = M(3) ? a - (c ? 1 : 0) : a;
  return a2 * 3 + b * 5 + c;
}
NI int branch(ll a, ll b, int x, int y) { if (a < b) return x - y; return (int)((unsigned)y * 2 + (unsigned)a); }
NI int count_below(const ll *p, int n, ll lim)
{
  int c = 0;
  for (int i = 0; i < n; i++) if (p[i] < lim) c++;
  return c;
}

/* --- neg64 --- 4: no borrow from the low word; 5: a borrow also when the low word is 0 */
NI ll neg(ll a)
{
  if (M(4)) return (ll)(((ull)(-(unsigned)(a >> 32)) << 32) | (unsigned)-(unsigned)a);
  if (M(5)) return (ll)(((ull)(~(unsigned)(a >> 32)) << 32) | (unsigned)-(unsigned)a);
  return (ll)-(ull)a;
}
NI ll neg_keep(ll a, int x) { return (ll)((ull)neg(a) + (ull)a * 2 + (ull)x); }
NI ll neg_inline_keep(ll a, ll b) { ll n = (ll)-(ull)a; return n ^ (a >> 1) ^ b; }
NI ll swapped(int pad, ll a) { return (ll)(-(ull)a + (ull)pad); }
NI ll neg_mem(const ll *p) { return (ll)-(ull)*p; }
NI ll abs64(ll a) { return a < 0 ? (ll)-(ull)a : a; }

/* --- mul64 --- 6: one cross term is missing; 7: the other; 8: the low product is cut to 32 bits */
NI ll mul(ll a, ll b)
{
  ull r = (ull)a * (ull)b;
  if (M(6)) r -= (ull)((unsigned)((ull)a >> 32) * (unsigned)b) << 32;
  if (M(7)) r -= (ull)((unsigned)((ull)b >> 32) * (unsigned)a) << 32;
  if (M(8)) r -= (((ull)(unsigned)a * (unsigned)b) >> 32) << 32;
  return (ll)r;
}
NI ll square(ll a) { return (ll)((ull)a * (ull)a); }                       /* the operands are the same registers */
NI ll mul_swapped(ll a, ll b) { return (ll)((ull)b * (ull)a); }
NI ll mul_keep(ll a, ll b) { return (ll)((ull)a * (ull)b + (ull)a + (ull)b * 3); } /* both operands live afterwards */
NI ll mul_chain(ll a, ll b, ll c) { return (ll)((ull)a * (ull)b * (ull)c); }
NI ll mul_stack(int p, ll a, ll b, ll c) { return (ll)((ull)b * (ull)c + (ull)a + (ull)p); }
NI ll mac(const ll *p, const ll *q, int n) { ull s = 1; for (int i = 0; i < n; i++) s += (ull)p[i] * (ull)q[i]; return (ll)s; }
NI ll widen(int a, int b) { return (ll)a * b; }
NI ll mul_hi_zero(unsigned a, ll b) { return (ll)((ull)a * (ull)b); }

static const ll v[] = {0, 1, -1, 2, 0x7fffffffLL, 0x80000000LL, 0xffffffffLL, 0x100000000LL, 0x100000001LL, -0x100000000LL,
                       -0x80000000LL, 0x123456789abcdefLL, -0x123456789abcdefLL, 0x7fffffffffffffffLL, -0x7fffffffffffffffLL - 1,
                       0x123456789LL, 0x1ffffffffLL};
#define N ((int)(sizeof v / sizeof *v))

int main(void)
{
  ull h = 14695981039346656037ull;
  for (int i = 0; i < N; i++) {
    unsigned m = 0;
    h = 14695981039346656037ull;
#define MIX(x) (h = (h ^ (ull)(x)) * 1099511628211ull)
    for (int j = 0; j < N; j++) {
      m = m << 1 | (unsigned)lt(v[i], v[j]);
      MIX(le(v[i], v[j]) * 2 + ltu((ull)v[i], (ull)v[j]) * 4 + geu((ull)v[i], (ull)v[j]) * 8);
      MIX(pick_min(v[i], v[j])); MIX((ull)v[j] >> 3); MIX(branch(v[i], v[j], 7, 9));
    }
    printf("cmp %d: %05x %d %d %016llx\n", i, m, lt0(v[i]), lt_const(v[i]), h);
  }
  for (int i = 0; i < N; i++) printf("below %d: %d\n", i, count_below(v, N, v[i]));
  printf("live: %016llx %016llx\n", (ull)all_live(5, 9), (ull)all_live(0x100000005LL, 9));
  for (int i = 0; i < N; i++)
    printf("neg %d: %016llx %016llx %016llx %016llx %016llx %016llx\n", i, (ull)neg(v[i]), (ull)neg_keep(v[i], i),
           (ull)neg_inline_keep(v[i], v[(i + 3) % N]), (ull)swapped(i, v[i]), (ull)neg_mem(&v[i]), (ull)abs64(v[i]));
  for (int i = 0; i < N; i++) {
    ull a = 0, b = 0;
    for (int j = 0; j < N; j++) {
      a = a * 31 + (ull)mul(v[i], v[j]);
      b = b * 31 + (ull)mul_swapped(v[i], v[j]) + (ull)mul_keep(v[i], v[j]) * 7 + (ull)mul_chain(v[i], v[j], v[(i + j) % N])
          + (ull)mul_stack(j, v[j], v[i], v[(j + 1) % N]) + (ull)widen((int)v[i], (int)v[j]) + (ull)mul_hi_zero((unsigned)v[i], v[j]);
    }
    printf("mul %d: %016llx %016llx %016llx %016llx\n", i, (ull)mul(v[i], v[11]), (ull)square(v[i]), a, b);
  }
  printf("mac: %016llx %016llx\n", (ull)mac(v, v + 1, N - 1), (ull)mac(v, v, 0));
  return 0;
}
