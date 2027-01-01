/* Guards o2-fill-loop, o2-rotate-multi-carried, o2-rotate-with-call, o2-abort-tail-last, o2-unused-frame and o2-slice-half-load
 * (docs/tasks).  -DMUTANT=k: see test_o2_mutants.py. */
#include <setjmp.h>
#include <stdio.h>
#ifndef MUTANT
#define MUTANT 0
#endif
#define M(k) (MUTANT == (k))
#define NI __attribute__((noinline))

static unsigned hash(const void *p, unsigned n)
{
  const unsigned char *c = p;
  unsigned h = 2166136261u;
  while (n--) h = (h ^ *c++) * 16777619u;
  return h;
}

/* --- fill loops --- 1: n <= 0 still writes; 2: a value memset cannot make; 3: the bound lies in the filled memory;
 * 4: one element too many; 5: a volatile cell is not written each turn */
static int buf[40];
static void clear(void) { for (volatile int i = 0; i < 40; i++) buf[i] = 0x5a5a5a00 + i; }
NI void zero(int *p, int n) { if (M(1) && n <= 0) n = 1; if (M(4) && n > 3) n++; for (int i = 0; i < n; i++) p[i] = 0; }
NI void zero_u(int *p, unsigned n) { for (unsigned i = 0; i < n; i++) p[i] = 0; }
NI void fill_m1(int *p, int n) { for (int i = 0; i < n; i++) p[i] = -1; }
NI void fill_one(int *p, int n) { for (int i = 0; i < n; i++) p[i] = M(2) ? 0x01010101 : 1; }
NI void fill_var(int *p, int n, int x) { for (int i = 0; i < n; i++) p[i] = x; }
NI void fill_short(short *p, int n) { for (int i = 0; i < n; i++) p[i] = M(2) ? 0x0303 : 0x0102; }
NI void fill_bytes(char *p, int n, int x) { for (int i = 0; i < n; i++) p[i] = (char)x; }
NI void fill_ll(long long *p, int n) { for (int i = 0; i < n; i++) p[i] = 0; }
NI void fill_stride(int *p, int n) { for (int i = 0; i < n; i++) p[i * 2] = 0; }
NI void fill_down(int *p, int n) { for (int i = n - 1; i >= 0; i--) p[i] = 0; }
NI void fill_from(int *p, int a, int b) { for (int i = a; i < b; i++) p[i] = 0; }
NI int fill_bound(int *p, int *n) { int i, m = *n; for (i = 0; i < (M(3) ? m : *n); i++) p[i] = 0; return i; }
NI int fill_and_sum(int *p, int n) { unsigned s = 0; for (int i = 0; i < n; i++) { s += (unsigned)p[i]; p[i] = 0; } return (int)s; }
static volatile int cell;
static int writes;
NI void fill_volatile(int n) { for (int i = 0; i < n; i++) { cell = 0; writes++; } if (M(5)) writes = 1; }

/* --- rotation --- 6: a loop that must not run runs once; 7: the last turn is lost; 8: one carried value takes the other's update */
NI void sum_xor(const int *p, int n, int *a, int *b)
{
  int s = 0, t = 1;
  if (M(7) && n > 2) n--;
  for (int i = 0; i < n; i++) { s += p[i]; t ^= p[i]; }
  if (M(8) && n > 1) t = s;
  *a = s; *b = t;
}
NI void min_max(const int *p, int n, int *lo, int *hi, int *at)
{
  int l = 2147483647, h = -2147483647 - 1, k = -1;
  for (int i = 0; i < n; i++) { if (p[i] < l) { l = p[i]; k = i; } if (p[i] > h) h = p[i]; }
  *lo = l; *hi = h; *at = k;
}
NI int fib(int n) { int a = 0, b = 1; for (int i = 0; i < n; i++) { int c = a + b; a = b; b = c; } return a; }
NI int swap_carried(int n) { int a = 1, b = 2; while (n-- > 0) { int c = a; a = b; b = c; } return a * 10 + b; }

static int log_[64], nlog;
NI int ask(int x) { if (nlog < 64) log_[nlog++] = x; return x == 7; }
NI int any(const int *a, unsigned n)
{
  if (M(6) && n == 0) ask(-1);
  for (unsigned i = 0; i < n; ++i) if (ask(a[i])) return 1;
  return 0;
}
static int glob_n;
NI int shrink(int x) { glob_n--; return x; } /* the call changes the loop's bound */
NI int bound_changes(const int *a) { int s = 0; for (int i = 0; i < glob_n; i++) s += shrink(a[i]); return s; }
typedef struct { const char *ptr; unsigned len; } W;
NI int same(const char *a, const char *b, unsigned n) { nlog++; while (n--) if (*a++ != *b++) return 1; return 0; }
NI int find(const W *a, unsigned n, const char *w, unsigned len)
{
  for (unsigned i = 0; i < n; ++i) if (a[i].len == len && same(a[i].ptr, w, len) == 0) return (int)i;
  return -1;
}

/* --- one half of a pair --- 9: the other half is read; 10: a volatile pair is read as half */
NI int len_at(const W *a, unsigned n, unsigned len) { for (unsigned i = 0; i < n; ++i) if (a[i].len == len) return (int)i; return -1; }
NI unsigned hi(const unsigned long long *p) { return M(9) ? (unsigned)*p : (unsigned)(*p >> 32); }
NI unsigned lo(const unsigned long long *p) { return (unsigned)*p; }
NI unsigned hi_sum(const unsigned long long *p, int n) { unsigned s = 0; for (int i = 0; i < n; i++) s += (unsigned)(p[i] >> 32) * (unsigned)(i + 1); return s; }
NI unsigned mid(const unsigned long long *p) { return M(9) ? (unsigned)(*p >> 32) : (unsigned)(*p >> 16); }
NI unsigned stored_between(unsigned long long *p) { unsigned long long x = *p; *p = 1; return M(10) ? (unsigned)(*p >> 32) : (unsigned)(x >> 32); }

/* --- noreturn tails --- 11: a check that branches to the shared call falls through; 12: a check's condition is turned twice */
static jmp_buf env;
static int checks;
__attribute__((noreturn, noinline)) void die(void) { longjmp(env, 1); }
NI int ask2(int k, int bad) { checks = k; return k == bad; }
NI void guarded(int bad)
{
  if (ask2(1, bad)) die();
  if (ask2(2, bad)) die();
  if (ask2(3, bad) && !M(11)) die();
  if (M(12) ? ask2(4, bad) : !ask2(4, bad)) { if (ask2(5, bad)) die(); }
  else die();
  ask2(6, bad);
}
NI int guarded_values(int a, int b) { if (a > 10) die(); if (b < 0) die(); if (a == b) die(); return a * 100 + b; }
NI int guarded_loop(const int *p, int n) { int s = 0; for (int i = 0; i < n; i++) { if (p[i] == 7) die(); s += p[i]; } if (s < 0) die(); return s; }
static int run(int bad) { if (setjmp(env)) return -checks; guarded(bad); return checks; }
static int run_values(int a, int b) { if (setjmp(env)) return -1; return guarded_values(a, b); }
static int run_loop(const int *p, int n) { if (setjmp(env)) return -1; return guarded_loop(p, n); }

/* --- frames --- 13: a value that lives in the frame is lost; 14: sign64 forgets v == 0 */
NI int sign64(long long v, long long w) { if ((M(14) || v != 0) && (v < 0) != (w < 0)) return 1; return 0; }
static int sorted[128];
NI int bsearch_(int t)
{
  int l = 0, r = 127, s = 0;
  while (l <= r) {
    int m = l + ((r - l) / 2);
    s++;
    if (sorted[m] == t) return m * 100 + s;
    if (sorted[m] < t) l = m + 1; else r = m - 1;
  }
  return -s;
}
NI int pressure(const unsigned *p, int x) /* more live values than registers: the frame is needed */
{
  unsigned a = p[0], b = p[1], c = p[2], d = p[3], e = p[4], f = p[5], g = p[6], i = p[7], j = p[8], k = p[9], l = p[10], m = p[11], n = p[12], o = p[13];
  unsigned s = a * b + c * d + e * f + g * i + j * k + l * m + n * o + x;
  if (M(13)) n = 0;
  return (int)s ^ (int)(a + b * 2 + c * 3 + d * 4 + e * 5 + f * 6 + g * 7 + i * 8 + j * 9 + k * 10 + l * 11 + m * 12 + n * 13 + o * 14);
}
NI int stack_args(int a, int b, int c, int d, int e, int f) { return a + b * 2 + c * 3 + d * 4 + e * 5 + f * 6; } /* read above the frame */
NI long long stack_args64(long long a, long long b, long long c) { return (c < 0) != (a < 0) ? b - c : a + c; }
NI int takes_address(int x) { volatile int v[2] = {x, x + 1}; return v[x & 1]; }

int main(void)
{
#define FILL(name, call) do { clear(); call; printf("%s: %08x %08x %08x\n", name, hash(buf, sizeof buf), buf[0], buf[5]); } while (0)
  FILL("zero 5", zero(buf, 5)); FILL("zero 0", zero(buf, 0)); FILL("zero -3", zero(buf, -3)); FILL("zero 1", zero(buf, 1)); FILL("zero 40", zero(buf, 39));
  FILL("zero u", zero_u(buf, 6)); FILL("zero u0", zero_u(buf, 0)); FILL("m1", fill_m1(buf, 6)); FILL("one", fill_one(buf, 6)); FILL("var", fill_var(buf, 6, 0x1234567));
  FILL("short", fill_short((short *)buf + 1, 9)); FILL("bytes", fill_bytes((char *)buf + 3, 18, 0x1c3)); FILL("bytes 0", fill_bytes((char *)buf, 0, 1));
  FILL("ll", fill_ll((long long *)buf, 3)); FILL("stride", fill_stride(buf, 7)); FILL("down", fill_down(buf + 1, 6)); FILL("from", fill_from(buf, 4, 9));
  FILL("from none", fill_from(buf, 9, 4));
  clear(); buf[3] = 8; int got = fill_bound(buf, &buf[3]); printf("bound: %d %08x\n", got, hash(buf, sizeof buf));
  clear(); got = fill_and_sum(buf, 6); printf("sum: %d %08x\n", got, hash(buf, sizeof buf));
  fill_volatile(5); printf("volatile: %d %d\n", cell, writes);

  static const int d[] = {5, -3, 12, 0, 7, 7, -20, 9};
  for (volatile int n = -1; n <= 8; n++) {
    int a, b, l, h, k;
    sum_xor(d, n, &a, &b); min_max(d, n, &l, &h, &k);
    printf("carried %d: %d %d %d %d %d %d %d\n", n, a, b, l, h, k, fib(n), swap_carried(n));
  }
  for (volatile unsigned n = 0; n <= 6; n += 2) { nlog = 0; int r = any(d, n); printf("any %u: %d asked %d %08x\n", n, r, nlog, hash(log_, (unsigned)nlog * 4)); }
  for (volatile int n = 0; n <= 8; n += 4) { glob_n = n; got = bound_changes(d); printf("bound changes %d: %d %d\n", n, got, glob_n); }
  static const W w[] = {{"ab", 2}, {"abc", 3}, {"xyz", 3}, {"", 0}, {"abcd", 4}, {"xy", 2}};
  nlog = 0;
  printf("find: %d %d %d %d %d", find(w, 6, "xyz", 3), find(w, 6, "xy", 2), find(w, 6, "", 0), find(w, 6, "zz", 2), find(w, 0, "ab", 2));
  printf(" calls %d\n", nlog);
  printf("len: %d %d %d %d\n", len_at(w, 6, 3), len_at(w, 6, 4), len_at(w, 6, 9), len_at(w, 0, 2));
  unsigned long long u[] = {0x1122334455667788ull, 0x99aabbccddeeff00ull, 0x0123456789abcdefull};
  printf("half: %08x %08x %08x %08x\n", hi(u), lo(u + 1), hi_sum(u, 3), mid(u + 2));
  got = (int)stored_between(u); printf("stored: %08x %016llx\n", (unsigned)got, u[0]);

  printf("guards:"); for (volatile int b = 0; b <= 6; b++) printf(" %d", run(b));
  printf("\nvalues: %d %d %d %d\n", run_values(3, 4), run_values(11, 4), run_values(3, -1), run_values(4, 4));
  printf("loop: %d %d %d\n", run_loop(d, 4), run_loop(d, 6), run_loop(d + 6, 1));

  static const long long s[] = {0, 1, -1, 0x80000000LL, 0x100000000LL, -0x100000000LL, -0x7fffffffffffffffLL - 1};
  printf("sign:"); for (int i = 0; i < 7; i++) { int m = 0; for (int j = 0; j < 7; j++) m = m << 1 | sign64(s[i], s[j]); printf(" %02x", m); }
  printf("\nbsearch:"); for (int i = 0; i < 128; i++) sorted[i] = i * 3 - 50;
  for (volatile int t = -53; t < 340; t += 31) printf(" %d", bsearch_(t));
  printf("\nframe: %08x %08x %d %lld %lld %d %d\n", (unsigned)pressure((unsigned *)buf + 10, 5), (unsigned)pressure((unsigned *)sorted, -5), stack_args(1, 2, 3, 4, 5, 6),
         stack_args64(1, 2, -3), stack_args64(-1, 2, -3), takes_address(4), takes_address(5));
  return 0;
}
