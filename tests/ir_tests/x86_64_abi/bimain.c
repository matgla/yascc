#include <stdio.h>
#include "bi.h"
static void show(const char *n, unsigned _BitInt(128) v)
{
  printf("%s %016llx%016llx\n", n, (unsigned long long)(v >> 64), (unsigned long long)v);
}
int main(void)
{
  const b128 k = ((b128)0x123456789abcdefLL << 64) + 0x7edcba9876543210LL;
  struct sb s = {k};
  struct big g = {5, (u100)k};
  show("neg65", (unsigned _BitInt(128))(b128)neg65((b65)1 << 63));
  show("neg65m", (unsigned _BitInt(128))(b128)neg65((b65)7));
  show("mix", mix(3, (u100)k, 2.5, k, (u100)k >> 3));
  show("stack", (unsigned _BitInt(128))on_stack(1, 2, 3, 4, 5, k, 6));
  show("wrap", (unsigned _BitInt(128))wrap(s, (b65)-9).v);
  show("bump", bump(g).v);
  printf("va %llx\n", va_sum(4, 1, k, 2, -k, 3, k >> 5, 4, (b128)-1));
  return 0;
}
