/* Guards o2-div-const (docs/tasks): a division by a constant, for every kind of multiplier and the values where a multiplier that is
 * off by one shows first.  -DMUTANT=k: see test_o2_mutants.py. */
#include <stdio.h>
#ifndef MUTANT
#define MUTANT 0
#endif
#define M(k) (MUTANT == (k))
#define NI __attribute__((noinline))

static volatile int vd;
/* The reference divides by a value the compiler cannot see. */
static int sdiv_ref(int x, int d) { vd = d; return x / vd; }
static unsigned udiv_ref(unsigned x, unsigned d) { vd = (int)d; return x / (unsigned)vd; }

/* 1: rounds down instead of to zero (the +1 for negative x is missing); 2: the remainder takes the divisor's sign;
 * 3: the multiplier needs 33 bits and its top bit is lost; 4: a power of two is a plain shift; 5: the sign of d is lost */
static int sfix(int q, int x, int d)
{
  if (M(1) && x < 0 && x % d) return q - 1;
  if (M(4) && d > 0 && (d & (d - 1)) == 0) return x >> __builtin_ctz((unsigned)d);
  if (M(5) && d < 0) return -q;
  return q;
}
static int smfix(int r, int d) { return M(2) && r < 0 ? r + (d < 0 ? -d : d) : r; }
static unsigned ufix(unsigned q, unsigned x, unsigned d)
{
  return M(3) && d == 7 ? (unsigned)(((unsigned long long)x * 0x24924925u) >> 32) >> 2 : q;
}

#define SDIV(d, n) \
  NI int sd_##n(int x) { return sfix(x / (d), x, (d)); } \
  NI int sm_##n(int x) { return smfix(x % (d), (d)); }
#define UDIV(d) \
  NI unsigned ud_##d(unsigned x) { return ufix(x / d##u, x, d##u); } \
  NI unsigned um_##d(unsigned x) { return x % d##u; }

#define SLIST(F) F(1, 1) F(2, 2) F(3, 3) F(4, 4) F(5, 5) F(6, 6) F(7, 7) F(8, 8) F(9, 9) F(10, 10) F(11, 11) F(12, 12) F(25, 25) \
  F(60, 60) F(100, 100) F(125, 125) F(256, 256) F(625, 625) F(1000, 1000) F(65536, 65536) F(1000000, 1000000) \
  F(1073741824, p30) F(2147483647, max) F(-1, m1) F(-2, m2) F(-3, m3) F(-7, m7) F(-8, m8) F(-10, m10) F(-2147483647 - 1, min)
#define ULIST(F) F(1) F(2) F(3) F(5) F(6) F(7) F(9) F(10) F(11) F(12) F(13) F(14) F(25) F(28) F(60) F(100) F(125) F(641) F(1000) F(10000) \
  F(65535) F(65536) F(65537) F(1000000) F(2147483648) F(2147483649) F(4294967295)
SLIST(SDIV)
ULIST(UDIV)

static const struct { int d; int (*q)(int), (*r)(int); } st[] = {
#define E(d, n) {d, sd_##n, sm_##n},
  SLIST(E)
#undef E
};
static const struct { unsigned d; unsigned (*q)(unsigned), (*r)(unsigned); } ut[] = {
#define E(d) {d##u, ud_##d, um_##d},
  ULIST(E)
#undef E
};

/* narrow operands, and both results of one division */
NI int both(int x) { return x / 10 * 100 + x % 10; }
NI int from_char(unsigned char c) { return c / 10 * 16 + c % 10; }
NI int from_short(short s) { return s / 7; }
NI unsigned long long wide(unsigned long long x) { return x / 10; }

static int bad;
static void s1(unsigned i, int x)
{
  int d = st[i].d;
  if (d == -1 && x == -2147483647 - 1) return;
  int q = sdiv_ref(x, d), r = (int)((unsigned)x - (unsigned)q * (unsigned)d);
  int gq = st[i].q(x), gr = st[i].r(x);
  if ((gq != q || gr != r) && bad++ < 5) printf("%d / %d: %d rest %d, want %d rest %d\n", x, d, gq, gr, q, r);
}
static void u1(unsigned i, unsigned x)
{
  unsigned d = ut[i].d, q = udiv_ref(x, d), r = x - q * d, gq = ut[i].q(x), gr = ut[i].r(x);
  if ((gq != q || gr != r) && bad++ < 5) printf("%u / %u: %u rest %u, want %u rest %u\n", x, d, gq, gr, q, r);
}

int main(void)
{
  unsigned n = 0;
  for (unsigned i = 0; i < sizeof st / sizeof *st; i++) {
    unsigned d = st[i].d < 0 ? 0u - (unsigned)st[i].d : (unsigned)st[i].d;
    /* around 0, the ends, and multiples of d near 0, the middle and the ends */
    for (int k = -3; k <= 3; k++) {
      unsigned e = (unsigned)k;
      s1(i, (int)e); s1(i, (int)(0x7ffffffcu + (e & 3))); s1(i, (int)(0x80000000u + (e & 3)));
      s1(i, (int)(d + e)); s1(i, (int)(0u - d + e)); s1(i, (int)(0x7fffffffu / d * d - 1 + (e & 1)));
      s1(i, (int)(0u - 0x7fffffffu / d * d + (e & 1))); s1(i, (int)(0x3fffffffu / d * d + e)); n += 8;
    }
    unsigned x = 12345 + i;
    for (int k = 0; k < 40; k++) { x = x * 1664525u + 1013904223u; s1(i, (int)x); s1(i, (int)x >> (k & 31)); n += 2; }
  }
  for (unsigned i = 0; i < sizeof ut / sizeof *ut; i++) {
    unsigned d = ut[i].d;
    for (int k = -3; k <= 3; k++) {
      unsigned e = (unsigned)k;
      u1(i, e); u1(i, d + e); u1(i, 0xffffffffu / d * d + e); u1(i, 0x80000000u + e); u1(i, 0x80000000u / d * d + e); n += 5;
    }
    unsigned x = 54321 + i;
    for (int k = 0; k < 40; k++) { x = x * 1664525u + 1013904223u; u1(i, x); u1(i, x >> (k & 31)); n += 2; }
  }
  printf("checked %u, wrong %d\n", n, bad);
  for (volatile int i = -25; i < 30; i += 9) printf("%d %d %d %llu\n", both(i), from_char((unsigned char)i), from_short((short)(i * 1000)),
                                                    wide((unsigned long long)(long long)i));
  return 0;
}
