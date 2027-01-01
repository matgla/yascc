/* ssa:dce dropped `*im = 0` although one path returns without writing *im again.
 *
 * The return at the end of a void function is a jump past the last instruction.
 * That is no block, so a conditional jump there left its block with a single
 * successor and the dead-store pass did not see that the function ends on it:
 * every path it did see overwrote the store. */
#include <stdio.h>
#include <string.h>

typedef struct { int pad[3]; int flags; unsigned long long v; } Val;

__attribute__((noinline)) void split(const Val *sv, int size, double *re, double *im)
{
  int shift = size * 8;
  unsigned long long mask = (shift >= 64) ? ~0ULL : ((1ULL << shift) - 1);
  unsigned long long re_u = sv->v & mask;
  unsigned long long im_u = (shift >= 64) ? 0 : ((sv->v >> shift) & mask);
  int uns = (sv->flags & 16) != 0;
  *im = 0.0;
  if (uns)
    *re = (double)re_u;
  else if (shift < 64) {
    unsigned long long sign = 1ULL << (shift - 1);
    *re = (double)(long long)((re_u ^ sign) - sign);
  } else
    *re = (double)(long long)re_u;
  if (shift < 64 && uns)
    *im = (double)im_u;
  else if (shift < 64) {
    unsigned long long sign = 1ULL << (shift - 1);
    *im = (double)(long long)((im_u ^ sign) - sign);
  }
}

int main(void)
{
  static const int size[3] = {1, 4, 8};
  for (int i = 0; i < 3; i++)
    for (int f = 0; f <= 16; f += 16) {
      Val v = {{0}, f, 0xfffffffefffffffdULL};
      double re = 99, im = 99;
      split(&v, size[i], &re, &im);
      unsigned long long r, m;
      memcpy(&r, &re, 8);
      memcpy(&m, &im, 8);
      printf("%d %d: %08x%08x %08x%08x\n", size[i], f, (unsigned)(r >> 32), (unsigned)r, (unsigned)(m >> 32),
             (unsigned)m);
    }
  return 0;
}
