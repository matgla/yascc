/* A wide _BitInt is 8-aligned, so it starts at an even register and at an
 * 8-aligned stack slot.  The caller placed it in the next free register while
 * va_arg rounded up: the callee read the wrong words. */
#include <stdarg.h>
#include <stdio.h>

struct S { _BitInt(128) b; };

__attribute__((noinline)) int v128(int n, ...)
{
  va_list ap;
  va_start(ap, n);
  _BitInt(128) q = va_arg(ap, _BitInt(128));
  int b = va_arg(ap, int);
  va_end(ap);
  return n * 100 + (int)q * 10 + b;
}

__attribute__((noinline)) int v100(int n, ...)
{
  va_list ap;
  va_start(ap, n);
  unsigned _BitInt(100) q = va_arg(ap, unsigned _BitInt(100));
  int b = va_arg(ap, int);
  va_end(ap);
  return n * 100 + (int)q * 10 + b;
}

__attribute__((noinline)) int vstruct(int n, ...)
{
  va_list ap;
  va_start(ap, n);
  struct S q = va_arg(ap, struct S);
  int b = va_arg(ap, int);
  va_end(ap);
  return n * 100 + (int)q.b * 10 + b;
}

/* On the stack, after an odd number of words. */
__attribute__((noinline)) int vstack(int n, ...)
{
  va_list ap;
  va_start(ap, n);
  int s = 0;
  for (int i = 0; i < 4; i++)
    s += va_arg(ap, int);
  _BitInt(128) q = va_arg(ap, _BitInt(128));
  int b = va_arg(ap, int);
  va_end(ap);
  return s * 100 + (int)q * 10 + b;
}

__attribute__((noinline)) int fixed(int n, _BitInt(128) q, int b)
{
  return n * 100 + (int)q * 10 + b;
}

int main(void)
{
  struct S x = {2};
  printf("%d\n", v128(1, (_BitInt(128))2, 3));
  printf("%d\n", v100(1, (unsigned _BitInt(100))2, 3));
  printf("%d\n", vstruct(1, x, 3));
  printf("%d\n", vstack(0, 1, 1, 1, 1, (_BitInt(128))2, 3));
  printf("%d\n", fixed(1, 2, 3));
  return 0;
}
