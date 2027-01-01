/* Guards o2-sat-clamp, o2-nested-select, o2-range-test and o2-thread-inlined-bool (docs/tasks).  -DMUTANT=k: see test_o2_mutants.py. */
#include <stdio.h>
#ifndef MUTANT
#define MUTANT 0
#endif
#define M(k) (MUTANT == (k))
#define NI __attribute__((noinline))

static unsigned h;
static void mix(int v) { h = (h ^ (unsigned)v) * 16777619u; }
static const int v[] = {-2147483647 - 1, -2147483647, -65537, -65536, -32769, -32768, -257, -256, -255, -130, -129, -128, -127, -126, -2, -1,
                        0, 1, 2, 30, 31, 32, 47, 48, 49, 57, 58, 64, 65, 90, 91, 94, 95, 96, 97, 122, 123, 126, 127, 128, 129, 253, 254,
                        255, 256, 257, 32767, 32768, 65534, 65535, 65536, 2147483645, 2147483646, 2147483647};
#define N ((int)(sizeof v / sizeof *v))
/* One line per function: the results themselves as a hash, and how many differ from the input. */
#define RUN(name, call) do { int same = 0; h = 2166136261u; for (int i = 0; i < N; i++) { int x = v[i], r = (int)(call); mix(r); same += r == x; } \
  printf("%s: %08x %d\n", name, h, same); } while (0)

/* --- clamp --- 1: a bound that only looks like a power of two; 2: an unsigned operand saturates as signed;
 * 3: the lower bound is not the negative of the upper one; 4: the clamp's order is swapped where lo > hi */
NI int u8(int a) { if (a > 255) a = 255; if (a < 0) a = 0; return a; }
NI int u8_other_order(int a) { if (a < 0) a = 0; if (a > 255) a = 255; return a; }
NI int u8_cond(int a) { return a < 0 ? 0 : a > 255 ? 255 : a; }
NI int u1b(int a) { return a < 0 ? 0 : a > 1 ? 1 : a; }
NI int s8(int a) { if (a > 127) a = 127; if (a < -128) a = -128; return a; }
NI int s16(int a) { return a < -32768 ? -32768 : a > 32767 ? 32767 : a; }
NI int u16(int a) { return a < 0 ? 0 : a > 65535 ? 65535 : a; }
NI int s1b(int a) { return a < -1 ? -1 : a > 0 ? 0 : a; }
NI int near_u8(int a) { int t = M(1) ? 255 : 254; if (a > t) a = t; if (a < 0) a = 0; return a; }
NI int near_low(int a) { if (a > 255) a = 255; if (a < 1) a = M(1) ? 0 : 1; return a; }
NI int near_s8(int a) { int t = M(3) ? -128 : -127; if (a > 127) a = 127; if (a < t) a = t; return a; }
NI int near_s8_up(int a) { int t = M(3) ? 127 : 128; if (a > t) a = t; if (a < -128) a = -128; return a; }
NI int strict(int a) { if (a >= 255) a = 255; if (a <= 0) a = 0; return a; }
NI unsigned unsig(unsigned a) { if (M(2) && (int)a < 0) return 0; if (a > 255) a = 255; return a; }
NI int crossed(int a) { if (M(4)) return a < 255 ? 255 : 0; if (a > 0) a = 0; if (a < 255) a = 255; return a; }
NI int replaced(int a) { if (a > 255) a = 7; if (a < 0) a = 0; return a; }
NI int keeps(int a) { int b = a; if (a > 255) a = 255; if (a < 0) a = 0; return a * 3 + b; }

/* --- select --- 5: the outer condition picks the wrong inner one; 6: a tie takes the other side; 7: an arm runs although not chosen */
static int calls;
NI int side(int x) { calls++; return x * 2; }
NI int max3(int a, int b, int c) { if (M(5)) return a > b ? (b > c ? b : c) : (a > c ? a : c); return a > b ? (a > c ? a : c) : (b > c ? b : c); }
NI int min3(int a, int b, int c) { return a < b ? (a < c ? a : c) : (b < c ? b : c); }
NI int med(int a, int b, int c) { return a < b ? (b < c ? b : a < c ? c : a) : (a < c ? a : b < c ? c : b); }
NI unsigned umax3(unsigned a, unsigned b, unsigned c) { return a > b ? (a > c ? a : c) : (b > c ? b : c); }
NI int which(int a, int b, int c) { if (M(6)) return a >= b ? (a >= c ? 1 : 3) : (b >= c ? 2 : 3); return a > b ? (a > c ? 1 : 3) : (b > c ? 2 : 3); }
NI int arm_calls(int a, int b, int c) { if (M(7)) side(0); return a > b ? (a > c ? side(a) : c) : (b > c ? b : side(c)); }
NI int arm_load(int a, int b, const int *p) { return a > b ? (p ? *p : -1) : (b > 5 ? b : 0); }

/* --- range test --- 8: lo > hi is taken for a wrapped range; 9: the last value is left out; 10: signed read as unsigned;
 * 11: the value is read once */
NI int lower(int c) { return c >= 'a' && (M(9) ? c < 'z' : c <= 'z'); }
NI int not_lower(int c) { return c < 'a' || c > 'z'; }
NI int lower_rev(int c) { return c <= 'z' && c >= 'a'; }
NI int open_range(int c) { return c > 47 && c < 58; }
NI int empty(int c) { return M(8) ? (unsigned)(c - 'z') <= (unsigned)('a' - 'z') : c >= 'z' && c <= 'a'; }
NI int across0(int c) { return M(10) ? (unsigned)c <= 5u : c >= -5 && c <= 5; }
NI int to_max(int c) { return c >= 65536 && c <= 2147483647; }
NI int from_min(int c) { return c >= -2147483647 - 1 && c <= -256; }
NI int whole(int c) { return c >= -2147483647 - 1 && c <= 2147483647; }
NI int uns(unsigned c) { return c >= 0x7ffffff0u && c <= 0x80000010u; }
NI int mixed_sign(int c) { return c >= 10 && (unsigned)c <= 300u; }
NI int alpha(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
NI int two_values(int a, int b) { return a >= 0 && b <= 90; }
NI int ll_range(long long c) { return c >= 97 && c <= 122; }
NI int sc(signed char c) { return c >= -100 && c <= 100; }
NI int br(int c) { if (c >= '0' && c <= '9') return side(c); return -1; }
static int reads;
static int next_val(void) { return reads++ & 1 ? 200 : 100; }
NI int twice(void) { reads = 0; int r = next_val() >= 50 && next_val() <= 150; if (M(11)) { reads = 1; r = 1; } return r * 10 + reads; }

/* --- a predicate inlined into a condition --- 12: the last term's answer is turned round; 13: one path goes to the wrong side;
 * 14: the 0/1 is not there where it is also used as a value */
static inline _Bool ident(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (M(12) ? c != '_' : c == '_'); }
static inline _Bool digit(char c) { return c >= '0' && (M(13) ? c < '9' : c <= '9'); }
NI int scan(const char *p, int n) { int i = 0; while (i < n && ident(p[i])) i++; return i; }
NI int scan2(const char *p, int n) { int i = 0; while (i < n && (ident(p[i]) || digit(p[i]))) i++; return i; }
NI int scan_not(const char *p, int n) { int i = 0; while (i < n && !ident(p[i])) i++; return i; }
NI int count(const char *p, int n) { int r = 0; for (int i = 0; i < n; i++) if (ident(p[i]) && !digit(p[i])) r++; return r; }
NI int used_twice(char c) { _Bool b = ident(c); if (b) side(1); return M(14) ? 1 : b; }
NI int kept(const char *p, int n) { int last = -1, s = 0; for (int i = 0; i < n; i++) { _Bool b = digit(p[i]); if (b) s += i; last = b; } return s * 10 + last; }

int main(void)
{
  RUN("u8", u8(x)); RUN("u8 other order", u8_other_order(x)); RUN("u8 cond", u8_cond(x)); RUN("u1", u1b(x)); RUN("s8", s8(x));
  RUN("s16", s16(x)); RUN("u16", u16(x)); RUN("s1", s1b(x)); RUN("near u8", near_u8(x)); RUN("near low", near_low(x));
  RUN("near s8", near_s8(x)); RUN("near s8 up", near_s8_up(x)); RUN("strict", strict(x)); RUN("unsigned", unsig((unsigned)x));
  RUN("crossed", crossed(x)); RUN("replaced", replaced(x)); RUN("keeps", keeps(x / 4));

  static const int t[] = {-2147483647 - 1, -1, 0, 1, 7, 2147483647};
  h = 2166136261u;
  for (int i = 0; i < 6; i++) for (int j = 0; j < 6; j++) for (int k = 0; k < 6; k++) {
    int a = t[i], b = t[j], c = t[k];
    mix(max3(a, b, c)); mix(min3(a, b, c)); mix(med(a, b, c)); mix((int)umax3((unsigned)a, (unsigned)b, (unsigned)c)); mix(which(a, b, c));
  }
  printf("select: %08x %d %d %d\n", h, max3(3, 9, 5), which(4, 4, 4), which(4, 4, 1));
  int q = 42;
  calls = 0;
  printf("arms: %d %d %d %d", arm_calls(5, 1, 9), arm_calls(5, 1, 2), arm_calls(1, 5, 2), arm_calls(1, 5, 9));
  printf(" calls %d\n", calls);
  printf("loads: %d %d %d %d\n", arm_load(2, 1, &q), arm_load(2, 1, 0), arm_load(1, 9, 0), arm_load(1, 2, 0));

  RUN("lower", lower(x)); RUN("not lower", not_lower(x)); RUN("lower rev", lower_rev(x)); RUN("open", open_range(x)); RUN("empty", empty(x));
  RUN("across 0", across0(x)); RUN("to max", to_max(x)); RUN("from min", from_min(x)); RUN("whole", whole(x)); RUN("unsigned r", uns((unsigned)x));
  RUN("mixed sign", mixed_sign(x)); RUN("alpha", alpha(x)); RUN("two values", two_values(x, v[N - 1 - i])); RUN("ll", ll_range(x));
  RUN("ll high", ll_range(x + 0x100000000LL)); RUN("schar", sc((signed char)x)); RUN("branch", br(x));
  printf("twice: %d\n", twice());

  static const char text[] = "foo_Bar9 x2{Zz}[`@A_";
  for (int i = 0; i < 20; i += 3) printf("scan %d: %d %d %d %d %d\n", i, scan(text + i, 20 - i), scan2(text + i, 20 - i), scan_not(text + i, 20 - i),
                                        count(text + i, 20 - i), kept(text + i, 20 - i));
  printf("scan none: %d %d %d\n", scan(text, 0), scan2(text, -1), scan(text, 2));
  int yes = 0, no = 0;
  calls = 0;
  for (int c = 0; c < 256; c++) if (used_twice((char)c)) yes++; else no++;
  printf("bool: %d %d %d\n", yes, no, calls);
  return 0;
}
