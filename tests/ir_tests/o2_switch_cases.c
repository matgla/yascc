/* Guards the switch tasks of docs/plans/o2_size_and_speed_levers.md (docs/tasks/o2-switch-*.md): what a switch computes must not
 * depend on how it is lowered.  Built with -DMUTANT=k the program makes one mistake such a change could make; test_o2_mutants.py
 * checks that the output shows each of them. */
#include <stdio.h>
#ifndef MUTANT
#define MUTANT 0
#endif
#define M(k) (MUTANT == (k))
#define NI __attribute__((noinline))

static volatile int sink;
static unsigned h;
static void mix(int v) { h = (h ^ (unsigned)v) * 16777619u; }

/* --- o2-switch-operand-reg: values that live across the dispatch, with every caller-saved register in use ---
 * 1: a value kept in the dispatch's scratch register */
NI int live_across(int x, int a, int b, int c)
{
  int d = a * 3, e = b ^ c, g = a - c, r = 0;
  int idx = x;
  if (M(1) && (unsigned)x < 6) g = x * 4;
  switch (x) {
  case 0: r = a + b; break;
  case 1: r = b - c; break;
  case 2: r = c * d; break;
  case 3: r = d ^ e; break;
  case 4: r = e + idx; break;
  case 5: r = idx * 7; break;
  default: r = (idx ^ 1) & 0xffff;
  }
  return r + a + b * 2 + c * 3 + d * 5 + e * 7 + g * 11;
}
/* The two below make the compiler itself go wrong: with the allocator's switch rule (ra_has_switch_in_range) taken out, s of
 * carried() and d of straight() sit in r12, which the dispatch writes. */
NI int carried(const unsigned char *p, int n, int a, int b)
{
  int s = 1, t = 2, u = 3, v = 4, w = 5;
  for (int i = 0; i < n; i++) {
    switch (p[i]) {
    case 0: s += t; break;
    case 1: t ^= u; break;
    case 2: u += v * 3; break;
    case 3: v -= w; break;
    case 4: w += s; break;
    case 5: s ^= a; break;
    case 6: t += b; break;
    default: u++;
    }
    s += i;
  }
  return s + t * 3 + u * 5 + v * 7 + w * 11;
}
NI int straight(int x, int a, int b, int c)
{
  int d = a ^ b, e = b ^ c, r;
  switch (x) {
  case 0: r = a; break;
  case 1: r = b + 1; break;
  case 2: r = c + 2; break;
  case 3: r = d + 3; break;
  case 4: r = e + 4; break;
  default: r = 9;
  }
  return r + a * 3 + b * 5 + c * 7 + d * 11 + e * 13;
}
/* the same around a switch that becomes a load from a table */
NI int straight_load(int x, int a, int b, int c)
{
  int d = a ^ b, e = b ^ c, r = 1;
  switch (x) {
  case 0: r = 50; break;
  case 1: r = 41; break;
  case 2: r = 32; break;
  case 3: r = 23; break;
  case 4: r = 14; break;
  }
  return r + a * 3 + b * 5 + c * 7 + d * 11 + e * 13;
}
/* the operand is used again in the cases and after them.  2: the operand is the scaled index afterwards */
static volatile int own; /* not sink: printf's arguments are evaluated in any order */
NI int operand_reused(int x)
{
  int y = M(2) && (unsigned)x < 5 ? x * 4 : x;
  switch (x) {
  case 0: own = y; break;
  case 1: own = y + 1; break;
  case 2: own = y * 2; break;
  case 3: own = y - 3; break;
  case 4: own = ~y; break;
  }
  return y + own;
}

/* --- o2-switch-return-data ---
 * 3: the default's value is lost; 4: the range check lets one more through; 5: a negative operand passes a signed check */
NI int ret_const(int x)
{
  if (M(3) && (unsigned)x > 5) return 0;
  if (M(4) && x == 6) return 99;
  if (M(5) && x < 0) return 3;
  switch (x) {
  case 0: return 3;
  case 1: return 9;
  case 2: return 4;
  case 3: return 17;
  case 4: return 21;
  case 5: return 2;
  }
  return -77;
}
/* default in the middle, a hole, and a case that is not a constant */
NI int ret_mixed(int x, int a)
{
  switch (x) {
  case 10: return 100;
  case 11: return 111;
  default: return M(3) ? 0 : 5;
  case 13: return 133;
  case 14: return a * 2;
  case 15: return 155;
  case 16: return 166;
  }
}
/* the smallest case is negative */
NI int ret_neg_base(int x)
{
  switch (x) {
  case -3: return 30;
  case -2: return 20;
  case -1: return 10;
  case 0: return 1;
  case 1: return 11;
  }
  return 7;
}

/* --- o2-switch-data-width: the values decide the width and the extension ---
 * 6: signed bytes read unsigned; 7: unsigned bytes read signed; 8: halfwords cut to a byte; 9: words cut to a halfword */
NI int w_s8(int x)
{
  int r = 1;
  switch (x) {
  case 0: r = -128; break;
  case 1: r = 127; break;
  case 2: r = -1; break;
  case 3: r = 0; break;
  case 4: r = 5; break;
  }
  return M(6) ? (unsigned char)r : r;
}
NI int w_u8(int x)
{
  int r = 1;
  switch (x) {
  case 0: r = 255; break;
  case 1: r = 128; break;
  case 2: r = 127; break;
  case 3: r = 0; break;
  case 4: r = 200; break;
  }
  return M(7) ? (signed char)r : r;
}
NI int w_16(int x)
{
  int r = 1;
  switch (x) {
  case 0: r = -32768; break;
  case 1: r = 32767; break;
  case 2: r = 256; break;
  case 3: r = -129; break;
  case 4: r = 300; break;
  }
  return M(8) ? (signed char)r : r;
}
NI int w_u16(int x)
{
  int r = 1;
  switch (x) {
  case 0: r = 65535; break;
  case 1: r = 32768; break;
  case 2: r = 256; break;
  case 3: r = 0; break;
  case 4: r = 300; break;
  }
  return M(9) ? (short)r : r;
}
NI int w_32(int x)
{
  int r = 1;
  switch (x) {
  case 0: r = 65536; break;
  case 1: r = -32769; break;
  case 2: r = 0x7fffffff; break;
  case 3: r = (int)0x80000000u; break;
  case 4: r = 2; break;
  }
  return M(9) ? (short)r : r;
}
NI long long w_64(int x)
{
  long long r = -1;
  switch (x) {
  case 0: r = 0x100000001LL; break;
  case 1: r = -2; break;
  case 2: r = 3; break;
  case 3: r = 0xffffffffLL; break;
  case 4: r = 1LL << 62; break;
  }
  return M(9) ? (int)r : r;
}

/* --- o2-switch-tbb: cases further away than a byte entry reaches (510 bytes), with literals in between ---
 * 10: the distance wraps; 11: the entry after the end of an odd-sized table */
#define BODY(n) \
  case n: \
    sink = 0x12340000 + n * 65537; mix(sink); sink = (int)((unsigned)sink * 31u + 0x7654321u + n); mix(sink); \
    sink ^= 0x00ff00ff - n; mix(sink); break;
NI void far_cases(int x)
{
  if (M(10) && x >= 16 && x < 24) x -= 16;
  if (M(11) && x == 24) x = 23;
  switch (x) {
    BODY(0) BODY(1) BODY(2) BODY(3) BODY(4) BODY(5) BODY(6) BODY(7) BODY(8) BODY(9) BODY(10) BODY(11) BODY(12)
    BODY(13) BODY(14) BODY(15) BODY(16) BODY(17) BODY(18) BODY(19) BODY(20) BODY(21) BODY(22) BODY(23) BODY(24)
  }
}
/* distances around the limit of a byte entry: one case grows past 510 bytes in the middle */
#define S4(n) sink = n; mix(sink + n); sink = n + 1; mix(sink); sink = n + 2; mix(sink); sink = n + 3; mix(sink);
NI int near_limit(int x)
{
  int r = 0;
  switch (x) {
  case 0: S4(1) S4(2) S4(3) S4(4) r = 1; break;
  case 1: r = 2; break;
  case 2: S4(5) S4(6) S4(7) S4(8) r = 3; /* falls through */
  case 3: r += 4; break;
  case 4: S4(9) S4(10) r = 5; break;
  case 5: r = 6; break;
  default: r = 7;
  }
  return r;
}

/* --- o2-switch-admission: case ranges, holes ---
 * 12: a range ends one early; 13: a hole runs its neighbour; 14: a huge range is cut off */
NI int ranges(int x)
{
  if (M(12) && x == 19) x = -1;
  switch (x) {
  case 0 ... 9: mix(1); return 1;
  case 10 ... 19: mix(2); return 2;
  case 20: mix(3); return 3;
  case 21 ... 29: mix(4); return 4;
  case 35 ... 39: mix(5); return 5;
  case 40 ... 59: mix(6); return 6;
  }
  return M(13) && x >= 30 && x < 35 ? 5 : 0;
}
NI int huge_range(int x)
{
  if (M(14) && x > 65535) return 0;
  switch (x) {
  case -2147483647 - 1 ... -1: return 1;
  case 0: return 2;
  case 1: return 3;
  case 2: return 4;
  case 3 ... 2147483647: return 5;
  }
  return 0;
}
#define H(n) case n: mix(n + 1); break;
NI int holes(int x)
{
  if (M(13) && (x & 1) && (unsigned)x < 59) x--;
  switch (x) {
    H(0) H(2) H(4) H(6) H(8) H(10) H(12) H(14) H(16) H(18) H(20) H(22) H(24) H(26) H(28) H(30) H(32) H(34) H(36) H(38) H(40)
    H(42) H(44) H(46) H(48) H(50) H(52) H(54) H(56) H(58) H(59) H(60)
  default: return -x;
  }
  return x;
}
NI unsigned top_of_range(unsigned x)
{
  switch (x) {
  case 0xfffffffbu: return 1;
  case 0xfffffffcu: return 2;
  case 0xfffffffdu: return 3;
  case 0xfffffffeu: return 4;
  case 0xffffffffu: return 5;
  }
  return 9;
}

/* --- o2-switch-int64 ---
 * 15: the high word is not looked at; 16: a negative case matches its zero-extended low word */
NI int s64(long long x)
{
  if (M(15)) x = (int)x;
  if (M(16) && (x >> 32) == 0) x = (int)x;
  switch (x) {
  case -2: mix(1); return 1;
  case -1: mix(2); return 2;
  case 0: mix(3); return 3;
  case 1: mix(4); return 4;
  case 2: mix(5); return 5;
  case 3: mix(6); return 6;
  }
  return 0;
}
NI int u64(unsigned long long x)
{
  if (M(15)) x = (unsigned)x;
  switch (x) {
  case 0: return 3;
  case 1: return 4;
  case 2: return 5;
  case 3: return 6;
  case 4: return 7;
  }
  return 0;
}
/* cases that do not fit 32 bits must keep the compares */
NI int s64_wide(long long x)
{
  if (M(15)) x = (int)x;
  switch (x) {
  case 0x100000000LL: return 1;
  case 0x100000001LL: return 2;
  case 0x100000002LL: return 3;
  case 0x100000003LL: return 4;
  case 0x100000004LL: return 5;
  }
  return 0;
}

/* --- o2-switch-return-dup --- 17: a duplicated return is lost and the next case runs */
NI int ret_expr(int x, int a, int b)
{
  int r = b;
  switch (x) {
  case 0: r = a + b; if (!M(17)) return r; /* falls through */
  case 1: return a - b;
  case 2: return a * b;
  case 3: return a ^ b;
  case 4: sink = a; return a | b;
  case 5: return a & b;
  }
  return r;
}

/* a switch in a loop: continue, break out, a case reached twice */
NI int in_loop(const signed char *p, int n)
{
  int s = 0;
  for (int i = 0; i < n; i++) {
    switch (p[i]) {
    case 0: s += 1; continue;
    case 1: s *= 2; break;
    case 2: s ^= 5;
    case 3: s += i; break;
    case 4: if (s > 40) goto out; s += 9; break;
    default: s -= 1; break;
    }
    s += 100;
  }
out:
  return s;
}

int main(void)
{
  static const signed char prog[] = {0, 1, 2, 3, -1, 4, 0, 5, 3, 1, 127, -128, 4, 2};
  static const long long big[] = {-3, -2, -1, 0, 1, 3, 4, 0xfffffffeLL, 0xffffffffLL, 0x100000000LL, 0x100000001LL, 0x100000004LL,
                                  0x100000005LL, -0x100000000LL, 1LL << 63, (1LL << 62) + 1};
  for (volatile int i = -2; i < 8; i++)
    printf("%d: %d %d %d %d %d\n", i, live_across(i, 11, 23, 37), operand_reused(i), ret_const(i), ret_neg_base(i - 2),
           ret_expr(i, 1000, 77));
  static const unsigned char ops[] = {0, 1, 2, 3, 4, 5, 6, 7, 6, 5, 4, 3, 2, 1, 0, 200};
  printf("across: %d %d %d\n", carried(ops, 16, 9, 4), carried(ops, 1, 9, 4), carried(ops, 0, 9, 4));
  for (volatile int i = -1; i < 6; i++) printf("straight %d: %d %d\n", i, straight(i, 3, 70, 900), straight_load(i, 3, 70, 900));
  printf("min/max: %d %d %d\n", ret_const(-2147483647 - 1), ret_const(2147483647), live_across(-2147483647 - 1, 1, 2, 3));
  for (volatile int i = 9; i < 18; i++) printf("mixed %d: %d\n", i, ret_mixed(i, i));
  for (volatile int i = -1; i < 6; i++)
    printf("w %d: %d %d %d %d %d %lld\n", i, w_s8(i), w_u8(i), w_16(i), w_u16(i), w_32(i), w_64(i));
  for (volatile int i = -1; i < 26; i++) { h = 2166136261u; far_cases(i); printf("far %d: %08x\n", i, h); }
  for (volatile int i = -1; i < 7; i++) { h = 2166136261u; int r = near_limit(i); printf("near %d: %d %08x\n", i, r, h); }
  for (volatile int i = -1; i < 62; i++) { h = 2166136261u; int r = ranges(i), q = holes(i); printf("rng %d: %d %d %08x\n", i, r, q, h); }
  for (volatile int i = -2; i < 5; i++) printf("huge %d: %d %u\n", i, huge_range(i), top_of_range((unsigned)i - 3));
  printf("huge: %d %d %d\n", huge_range(-2147483647 - 1), huge_range(2147483647), huge_range(70000));
  for (volatile unsigned i = 0; i < sizeof big / sizeof *big; i++)
    printf("s64 %u: %d %d %d\n", i, s64(big[i]), u64((unsigned long long)big[i]), s64_wide(big[i]));
  printf("loop: %d %d %d\n", in_loop(prog, sizeof prog), in_loop(prog, 5), in_loop(prog, 0));
  return 0;
}
