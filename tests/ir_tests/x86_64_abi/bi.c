#include <stdarg.h>
#include "bi.h"
b65 neg65(b65 a) { return -a; }
u100 mix(int i, u100 a, double d, b128 b, u100 c) { return a + (u100)b * (u100)i + c + (u100)(int)d; }
b128 on_stack(long a, long b, long c, long d, long e, b128 x, long f) { return x + a + b + c + d + e * f; }
struct sb wrap(struct sb a, b65 b)
{
  a.v += b;
  return a;
}
struct big bump(struct big a)
{
  a.v += a.c;
  return a;
}
long long va_sum(int n, ...)
{
  va_list ap;
  unsigned _BitInt(128) s = 0;
  va_start(ap, n);
  while (n--)
  {
    s += va_arg(ap, int);
    s += (unsigned _BitInt(128))va_arg(ap, b128);
  }
  va_end(ap);
  return (long long)(s ^ (s >> 64));
}
